package netstack

import (
	"context"
	"net"
	"net/netip"
	"sync"
	"time"

	"github.com/sagernet/sing/common/bufio"
	E "github.com/sagernet/sing/common/exceptions"
	N "github.com/sagernet/sing/common/network"

	"golang.org/x/sys/unix"
)

const udpRelayCooldown = 5 * time.Second

// DeviceListener is a port of a program that runs on the device's own kernel, which knows it as DevicePort.
type DeviceListener struct {
	UDP        bool
	V6Only     bool
	Address    netip.AddrPort
	DevicePort uint16
	PID        uint32
	Name       string
	Session    bool
}

type DeviceBinding struct {
	UDP       bool
	GuestPort uint16
	HostPort  uint16
}

type DeviceHandoff interface {
	HandoffTCP(devicePort uint16, fd int) error
	AddUDPRoute(devicePort uint16, guestPort uint16, relay netip.AddrPort, peer netip.AddrPort, local netip.Addr, avoidCollision bool) uint32
	RemoveUDPRoute(handle uint32, release bool)
}

type udpCooldownKey struct {
	addr       netip.Addr
	port       uint16
	devicePort uint16
}

type deviceBackend struct {
	ctx            context.Context
	handoffAccess  sync.RWMutex
	handoff        DeviceHandoff
	cooldownAccess sync.Mutex
	cooldown       map[udpCooldownKey]time.Time
}

type datagramStream struct {
	*net.UDPConn
	buffer    []byte
	closeOnce sync.Once
	onClose   func()
}

func (s *datagramStream) readPacket() ([]byte, error) {
	n, err := s.Read(s.buffer)
	return s.buffer[:n], err
}

func (s *datagramStream) writePacket(payload []byte) error {
	_, err := s.Write(payload)
	return err
}

func (s *datagramStream) Close() error {
	err := s.UDPConn.Close()
	if s.onClose != nil {
		s.closeOnce.Do(s.onClose)
	}
	return err
}

func NewDevicePortMirror() *PortMirror {
	backend := &deviceBackend{
		cooldown: make(map[udpCooldownKey]time.Time),
	}
	m := newPortMirror(context.Background(), backend)
	backend.ctx = m.ctx
	return m
}

func (m *PortMirror) SetHandoff(handoff DeviceHandoff) {
	if backend, ok := m.backend.(*deviceBackend); ok {
		backend.handoffAccess.Lock()
		backend.handoff = handoff
		backend.handoffAccess.Unlock()
	}
}

func (d *deviceBackend) currentHandoff() DeviceHandoff {
	d.handoffAccess.RLock()
	handoff := d.handoff
	d.handoffAccess.RUnlock()
	return handoff
}

func (m *PortMirror) SetListeners(listeners []DeviceListener) {
	m.access.Lock()
	defer m.access.Unlock()
	if m.closed {
		return
	}
	ports := make(map[mirrorKey]struct{})
	for listener := range m.guest {
		ports[mirrorKey{udp: listener.udp, port: listener.address.Port()}] = struct{}{}
	}
	clear(m.guest)
	for _, listener := range listeners {
		m.guest[guestListener{udp: listener.UDP, address: listener.Address}] = guestOwner{
			pid:        listener.PID,
			name:       listener.Name,
			session:    listener.Session,
			devicePort: listener.DevicePort,
			v6only:     listener.V6Only,
		}
		ports[mirrorKey{udp: listener.UDP, port: listener.Address.Port()}] = struct{}{}
	}
	for port := range ports {
		m.reconcileLocked(port.udp, port.port)
	}
	m.notifyLocked()
}

func (m *PortMirror) DeviceBindings() []DeviceBinding {
	m.access.Lock()
	defer m.access.Unlock()
	bindings := make([]DeviceBinding, 0, len(m.hosts))
	for key, host := range m.hosts {
		if key.inet6 && m.hosts[mirrorKey{udp: key.udp, port: key.port}] != nil {
			continue
		}
		var port uint16
		switch socket := host.(type) {
		case *tcpMirror:
			port = socket.listener.Addr().(*net.TCPAddr).AddrPort().Port()
		case *udpBridge:
			port = socket.conn.LocalAddr().(*net.UDPAddr).AddrPort().Port()
		default:
			continue
		}
		bindings = append(bindings, DeviceBinding{UDP: key.udp, GuestPort: key.port, HostPort: port})
	}
	return bindings
}

func (d *deviceBackend) resolve(udp bool, _ uint16, listeners map[netip.Addr]guestOwner) (inet4 mirrorBinding, inet6 mirrorBinding) {
	var inet6V6Only bool
	for address, owner := range listeners {
		target := address
		if address.IsUnspecified() {
			target = netip.IPv6Loopback()
			if address.Is4() {
				target = netip.AddrFrom4([4]byte{127, 0, 0, 1})
			}
		}
		binding := mirrorBinding{bind: address, target: netip.AddrPortFrom(target, owner.devicePort), bridge: true}
		if address.Is4() {
			if isWider(address, inet4.bind) {
				inet4 = binding
			}
		} else {
			if isWider(address, inet6.bind) {
				inet6 = binding
				inet6V6Only = owner.v6only
			}
		}
	}
	if inet6.bind == netip.IPv6Unspecified() && !inet6V6Only {
		if !inet4.bind.IsValid() {
			inet6.dualStack = true
		} else if udp && inet4.bind != netip.IPv4Unspecified() {
			inet6.dualStack = true
			inet4 = mirrorBinding{}
		} else if !udp && inet4.bind != netip.IPv4Unspecified() {
			inet6.dualStack = true
		}
	}
	return
}

func isWider(address netip.Addr, current netip.Addr) bool {
	switch {
	case !current.IsValid():
		return true
	case address.IsUnspecified() || current.IsUnspecified():
		return address.IsUnspecified()
	case address.IsLoopback() != current.IsLoopback():
		return current.IsLoopback()
	default:
		return address.Less(current)
	}
}

func (d *deviceBackend) connect(conn *net.TCPConn, binding *mirrorBinding) {
	if handoff := d.currentHandoff(); handoff != nil {
		raw, err := conn.SyscallConn()
		if err != nil {
			conn.Close()
			return
		}
		fd := -1
		var dupErr error
		err = raw.Control(func(descriptor uintptr) {
			fd, dupErr = unix.FcntlInt(descriptor, unix.F_DUPFD_CLOEXEC, 0)
		})
		conn.Close()
		if E.Errors(err, dupErr) != nil {
			return
		}
		if handoff.HandoffTCP(binding.target.Port(), fd) != nil {
			unix.Close(fd)
		}
		return
	}
	dialer := net.Dialer{Timeout: tcpConnectTimeout}
	remote, err := dialer.DialContext(d.ctx, N.NetworkTCP, binding.target.String())
	if err != nil {
		conn.Close()
		return
	}
	bufio.CopyConn(d.ctx, conn, remote)
}

func isPointToPointAddress(addr netip.Addr) bool {
	if !addr.IsValid() || addr.IsLoopback() || addr.IsUnspecified() {
		return false
	}
	interfaces, err := net.Interfaces()
	if err != nil {
		return false
	}
	unmapped := addr.Unmap()
	for _, iface := range interfaces {
		if iface.Flags&net.FlagPointToPoint == 0 {
			continue
		}
		addrs, err := iface.Addrs()
		if err != nil {
			continue
		}
		for _, a := range addrs {
			ipNet, ok := a.(*net.IPNet)
			if !ok {
				continue
			}
			parsed, ok := netip.AddrFromSlice(ipNet.IP)
			if ok && parsed.Unmap().Compare(unmapped.WithZone("")) == 0 {
				return true
			}
		}
	}
	return false
}

func (d *deviceBackend) openUDPRelay(handoff DeviceHandoff, dialIP netip.Addr, devicePort uint16, guestPort uint16, peer netip.AddrPort, localAddr netip.Addr) (*net.UDPConn, netip.AddrPort, uint32, error) {
	network := "udp4"
	if dialIP.Is6() {
		network = "udp6"
	}
	remote := net.UDPAddrFromAddrPort(netip.AddrPortFrom(dialIP, devicePort))
	local := &net.UDPAddr{IP: dialIP.AsSlice(), Zone: dialIP.Zone()}

	var held []*net.UDPConn
	defer func() {
		for _, h := range held {
			h.Close()
		}
	}()

	now := time.Now()
	for attempt := range 32 {
		conn, err := net.DialUDP(network, local, remote)
		if err != nil {
			return nil, netip.AddrPort{}, 0, err
		}
		relay := conn.LocalAddr().(*net.UDPAddr).AddrPort()
		relay = netip.AddrPortFrom(relay.Addr().Unmap(), relay.Port())

		key := udpCooldownKey{addr: relay.Addr(), port: relay.Port(), devicePort: devicePort}
		d.cooldownAccess.Lock()
		expiry, busy := d.cooldown[key]
		if busy && !now.Before(expiry) {
			delete(d.cooldown, key)
			busy = false
		}
		d.cooldownAccess.Unlock()
		if busy {
			held = append(held, conn)
			continue
		}
		avoidCollision := attempt < 31
		handle := handoff.AddUDPRoute(devicePort, guestPort, relay, peer, localAddr, avoidCollision)
		if handle == 0 && avoidCollision {
			held = append(held, conn)
			continue
		}
		return conn, relay, handle, nil
	}
	return nil, netip.AddrPort{}, 0, E.New("allocate udp relay port")
}

func (d *deviceBackend) openBridge(target netip.AddrPort, guestPort uint16, peer netip.AddrPort, local netip.Addr) (packetStream, error) {
	handoff := d.currentHandoff()
	if handoff == nil {
		conn, err := net.DialUDP(N.NetworkUDP, nil, net.UDPAddrFromAddrPort(target))
		if err != nil {
			return nil, err
		}
		err = conn.SetWriteBuffer(udpSendBuffer)
		if err != nil {
			conn.Close()
			return nil, err
		}
		return &datagramStream{UDPConn: conn, buffer: make([]byte, udpPayloadSize)}, nil
	}

	dialIP := target.Addr().Unmap()
	if local.IsValid() && !local.IsUnspecified() && !isPointToPointAddress(local) {
		dialIP = local.Unmap()
	}
	localAddr := local
	if !localAddr.IsValid() || localAddr.IsUnspecified() {
		localAddr = dialIP
	}
	conn, relay, handle, err := d.openUDPRelay(handoff, dialIP, target.Port(), guestPort, peer, localAddr)
	if err != nil && dialIP != target.Addr().Unmap() {
		dialIP = target.Addr().Unmap()
		if !local.IsValid() || local.IsUnspecified() {
			localAddr = dialIP
		}
		conn, relay, handle, err = d.openUDPRelay(handoff, dialIP, target.Port(), guestPort, peer, localAddr)
	}
	if err != nil {
		return nil, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		if handle != 0 {
			handoff.RemoveUDPRoute(handle, true)
		}
		conn.Close()
		return nil, err
	}
	key := udpCooldownKey{addr: relay.Addr(), port: relay.Port(), devicePort: target.Port()}
	stream := &datagramStream{
		UDPConn: conn,
		buffer:  make([]byte, udpPayloadSize),
		onClose: func() {
			if handle == 0 {
				return
			}
			if d.ctx.Err() != nil {
				handoff.RemoveUDPRoute(handle, true)
				return
			}
			handoff.RemoveUDPRoute(handle, false)
			expiry := time.Now().Add(udpRelayCooldown)
			d.cooldownAccess.Lock()
			d.cooldown[key] = expiry
			d.cooldownAccess.Unlock()
			var timerLock sync.Mutex
			var stopCancel func() bool
			timer := time.AfterFunc(udpRelayCooldown, func() {
				timerLock.Lock()
				stop := stopCancel
				timerLock.Unlock()
				if stop != nil {
					stop()
				}
				d.cooldownAccess.Lock()
				if cur, ok := d.cooldown[key]; ok && cur.Equal(expiry) {
					delete(d.cooldown, key)
				}
				d.cooldownAccess.Unlock()
				if d.ctx.Err() == nil {
					handoff.RemoveUDPRoute(handle, true)
				}
			})
			timerLock.Lock()
			stopCancel = context.AfterFunc(d.ctx, func() {
				timer.Stop()
			})
			timerLock.Unlock()
		},
	}
	return stream, nil
}

func (d *deviceBackend) openSession(netip.AddrPort) {
}
