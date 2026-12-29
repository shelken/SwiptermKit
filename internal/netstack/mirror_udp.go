package netstack

import (
	"bufio"
	"context"
	"encoding/binary"
	"errors"
	"io"
	"net"
	"net/netip"
	"os"
	"sync"
	"sync/atomic"
	"time"

	"github.com/sagernet/sing/common/buf"

	"golang.org/x/sys/unix"
)

const (
	udpPayloadSize     = 65535
	udpFrameHeaderSize = 2
	udpBridgeSessions  = 1024
	udpBridgeBacklog   = 64
	udpOOBBufferSize   = 128
)

type udpOutbound struct {
	socket *spliceSocket
	port   uint16
}

type udpMirror struct {
	socket   *spliceSocket
	source   netip.AddrPort
	attached bool
}

func (u *udpMirror) rebind(binding mirrorBinding) bool {
	return !binding.bridge && binding.target == u.source
}

func (u *udpMirror) Close() error {
	return u.socket.Close()
}

type udpSessionKey struct {
	peer  netip.AddrPort
	local netip.Addr
}

type udpBridge struct {
	mirror    *PortMirror
	conn      *net.UDPConn
	guestPort uint16
	inet6     bool
	binding   atomic.Pointer[mirrorBinding]
	access    sync.Mutex
	closed    bool
	sessions  map[udpSessionKey]*udpBridgeSession
}

type udpBridgeSession struct {
	owner  *udpBridge
	key    udpSessionKey
	peer   netip.AddrPort
	local  netip.Addr
	active atomic.Int64
	queue  chan *buf.Buffer
	ctx    context.Context
	cancel context.CancelFunc
}

type packetStream interface {
	io.Closer
	SetReadDeadline(deadline time.Time) error
	readPacket() ([]byte, error)
	writePacket(payload []byte) error
}

type framedStream struct {
	net.Conn
	reader *bufio.Reader
	unread int
}

func newFramedStream(conn net.Conn) *framedStream {
	return &framedStream{Conn: conn, reader: bufio.NewReaderSize(conn, udpFrameHeaderSize+udpPayloadSize)}
}

func (s *framedStream) readPacket() ([]byte, error) {
	s.reader.Discard(s.unread)
	s.unread = 0
	frame, err := s.reader.Peek(udpFrameHeaderSize)
	if err != nil {
		return nil, err
	}
	frame, err = s.reader.Peek(udpFrameHeaderSize + int(binary.BigEndian.Uint16(frame)))
	if err != nil {
		return nil, err
	}
	s.unread = len(frame)
	return frame[udpFrameHeaderSize:], nil
}

func (s *framedStream) writePacket(payload []byte) error {
	header := binary.BigEndian.AppendUint16(nil, uint16(len(payload)))
	buffers := net.Buffers{header, payload}
	_, err := buffers.WriteTo(s.Conn)
	return err
}

func enableUDPPktInfo(conn *net.UDPConn, inet6 bool, dualStack bool) {
	raw, err := conn.SyscallConn()
	if err != nil {
		return
	}
	_ = raw.Control(func(fd uintptr) {
		if !inet6 || dualStack {
			_ = unix.SetsockoptInt(int(fd), unix.IPPROTO_IP, unix.IP_PKTINFO, 1)
		}
		if inet6 {
			_ = unix.SetsockoptInt(int(fd), unix.IPPROTO_IPV6, unix.IPV6_RECVPKTINFO, 1)
		}
	})
}

func parseUDPLocalAddr(oob []byte) netip.Addr {
	if len(oob) == 0 {
		return netip.Addr{}
	}
	messages, err := unix.ParseSocketControlMessage(oob)
	if err != nil {
		return netip.Addr{}
	}
	for _, msg := range messages {
		// On Darwin IP_PKTINFO puts the received destination IP in ipi_addr (bytes 8..12) while ipi_spec_dst is 0.
		if msg.Header.Level == unix.IPPROTO_IP && msg.Header.Type == unix.IP_PKTINFO && len(msg.Data) >= 12 {
			return netip.AddrFrom4([4]byte(msg.Data[8:12]))
		}
		if msg.Header.Level == unix.IPPROTO_IPV6 && msg.Header.Type == unix.IPV6_PKTINFO && len(msg.Data) >= 20 {
			addr := netip.AddrFrom16([16]byte(msg.Data[0:16])).Unmap()
			if addr.IsLinkLocalUnicast() {
				if ifindex := int(binary.NativeEndian.Uint32(msg.Data[16:20])); ifindex > 0 {
					if iface, err := net.InterfaceByIndex(ifindex); err == nil {
						addr = addr.WithZone(iface.Name)
					}
				}
			}
			return addr
		}
	}
	return netip.Addr{}
}

func buildUDPReplyOOB(local netip.Addr, peer netip.Addr) []byte {
	if !local.IsValid() || local.IsUnspecified() {
		return nil
	}
	unmappedLocal := local.Unmap()
	unmappedPeer := peer.Unmap()
	if unmappedLocal.Is4() && unmappedPeer.Is4() {
		var pkt [12]byte
		ip4 := unmappedLocal.As4()
		copy(pkt[4:8], ip4[:])
		copy(pkt[8:12], ip4[:])
		cmsgLen := unix.CmsgLen(len(pkt))
		buf := make([]byte, unix.CmsgSpace(len(pkt)))
		binary.NativeEndian.PutUint32(buf[0:4], uint32(cmsgLen))
		binary.NativeEndian.PutUint32(buf[4:8], uint32(unix.IPPROTO_IP))
		binary.NativeEndian.PutUint32(buf[8:12], uint32(unix.IP_PKTINFO))
		copy(buf[unix.CmsgLen(0):], pkt[:])
		return buf
	}
	if unmappedLocal.Is6() && unmappedPeer.Is6() {
		var pkt [20]byte
		ip6 := unmappedLocal.As16()
		copy(pkt[0:16], ip6[:])
		if unmappedLocal.Zone() != "" {
			if iface, err := net.InterfaceByName(unmappedLocal.Zone()); err == nil {
				binary.NativeEndian.PutUint32(pkt[16:20], uint32(iface.Index))
			}
		}
		cmsgLen := unix.CmsgLen(len(pkt))
		buf := make([]byte, unix.CmsgSpace(len(pkt)))
		binary.NativeEndian.PutUint32(buf[0:4], uint32(cmsgLen))
		binary.NativeEndian.PutUint32(buf[4:8], uint32(unix.IPPROTO_IPV6))
		binary.NativeEndian.PutUint32(buf[8:12], uint32(unix.IPV6_PKTINFO))
		copy(buf[unix.CmsgLen(0):], pkt[:])
		return buf
	}
	return nil
}

func (m *PortMirror) listenUDP(key mirrorKey, binding mirrorBinding) (mirrorHost, error) {
	network := "udp4"
	if key.inet6 {
		if binding.dualStack {
			network = "udp"
		} else {
			network = "udp6"
		}
	}
	conn, err := net.ListenUDP(network, net.UDPAddrFromAddrPort(netip.AddrPortFrom(binding.bind, key.port)))
	if err != nil {
		return nil, err
	}
	err = conn.SetWriteBuffer(udpSendBuffer)
	if err != nil {
		conn.Close()
		return nil, err
	}
	if !binding.bridge {
		outbound, loaded := m.outbound[binding.target]
		if loaded {
			outbound.socket.Close()
		} else {
			m.backend.openSession(binding.target)
		}
		return &udpMirror{socket: &spliceSocket{conn: conn}, source: binding.target}, nil
	}
	enableUDPPktInfo(conn, key.inet6, binding.dualStack)
	entry := &udpBridge{
		mirror:    m,
		conn:      conn,
		guestPort: key.port,
		inet6:     key.inet6,
		sessions:  make(map[udpSessionKey]*udpBridgeSession),
	}
	entry.binding.Store(&binding)
	generation := m.generation
	m.workers.Go(func() {
		entry.loopRead(generation)
	})
	return entry, nil
}

func (u *udpBridge) rebind(binding mirrorBinding) bool {
	current := u.binding.Load()
	if !binding.bridge || current.bind != binding.bind || current.dualStack != binding.dualStack {
		return false
	}
	if *current != binding {
		u.binding.Store(&binding)
		u.mirror.workers.Go(func() {
			u.reset(false)
		})
	}
	return true
}

func (u *udpBridge) Close() error {
	return u.conn.Close()
}

func (u *udpBridge) reset(closed bool) {
	u.access.Lock()
	sessions := u.sessions
	u.sessions = make(map[udpSessionKey]*udpBridgeSession)
	u.closed = closed
	u.access.Unlock()
	for _, session := range sessions {
		session.cancel()
	}
}

func (u *udpBridge) loopRead(generation uint64) {
	defer u.reset(true)
	buffer := make([]byte, udpPayloadSize)
	oob := make([]byte, udpOOBBufferSize)
	for {
		n, oobn, _, peer, err := u.conn.ReadMsgUDPAddrPort(buffer, oob)
		if err != nil {
			if !errors.Is(err, net.ErrClosed) {
				time.Sleep(50 * time.Millisecond)
				u.mirror.recover(generation)
			}
			return
		}
		local := parseUDPLocalAddr(oob[:oobn])
		session := u.session(peer, local)
		if session != nil {
			session.deliver(buffer[:n])
		}
	}
}

func (u *udpBridge) session(peer netip.AddrPort, local netip.Addr) *udpBridgeSession {
	key := udpSessionKey{
		peer:  netip.AddrPortFrom(peer.Addr().Unmap(), peer.Port()),
		local: local.Unmap(),
	}
	u.access.Lock()
	defer u.access.Unlock()
	session := u.sessions[key]
	if session != nil || u.closed {
		return session
	}
	if len(u.sessions) >= udpBridgeSessions {
		var idle *udpBridgeSession
		for _, candidate := range u.sessions {
			if idle == nil || candidate.active.Load() < idle.active.Load() {
				idle = candidate
			}
		}
		delete(u.sessions, idle.key)
		idle.cancel()
	}
	ctx, cancel := context.WithCancel(u.mirror.ctx)
	session = &udpBridgeSession{
		owner:  u,
		key:    key,
		peer:   peer,
		local:  local,
		queue:  make(chan *buf.Buffer, udpBridgeBacklog),
		ctx:    ctx,
		cancel: cancel,
	}
	session.active.Store(time.Now().UnixNano())
	target := u.binding.Load().target
	u.mirror.workers.Go(func() {
		session.loopBridge(target)
	})
	u.sessions[key] = session
	return session
}

func (u *udpBridge) release(session *udpBridgeSession) {
	u.access.Lock()
	if u.sessions[session.key] == session {
		delete(u.sessions, session.key)
	}
	u.access.Unlock()
	session.cancel()
}

func (s *udpBridgeSession) deliver(payload []byte) {
	s.active.Store(time.Now().UnixNano())
	packet := buf.NewSize(len(payload))
	packet.Write(payload)
	select {
	case s.queue <- packet:
	default:
		packet.Release()
	}
}

func (s *udpBridgeSession) extend(stream packetStream) bool {
	expiry := time.Unix(0, s.active.Load()).Add(udpTimeout)
	if !time.Now().Before(expiry) {
		return false
	}
	return stream.SetReadDeadline(expiry) == nil
}

func (s *udpBridgeSession) loopBridge(target netip.AddrPort) {
	defer s.owner.release(s)
	stream, err := s.owner.mirror.backend.openBridge(target, s.owner.guestPort, s.key.peer, s.local)
	if err != nil {
		return
	}
	context.AfterFunc(s.ctx, func() {
		stream.Close()
	})
	s.owner.mirror.workers.Go(func() {
		for {
			select {
			case packet := <-s.queue:
				err := stream.writePacket(packet.Bytes())
				packet.Release()
				if err != nil {
					s.cancel()
					return
				}
			case <-s.ctx.Done():
				return
			}
		}
	})
	s.extend(stream)
	replyOOB := buildUDPReplyOOB(s.local, s.peer.Addr())
	for {
		payload, err := stream.readPacket()
		if err != nil {
			if errors.Is(err, os.ErrDeadlineExceeded) && s.extend(stream) {
				continue
			}
			return
		}
		s.active.Store(time.Now().UnixNano())
		if len(replyOOB) > 0 {
			if _, _, err := s.owner.conn.WriteMsgUDPAddrPort(payload, replyOOB, s.peer); err == nil {
				continue
			}
		}
		s.owner.conn.WriteToUDPAddrPort(payload, s.peer)
	}
}
