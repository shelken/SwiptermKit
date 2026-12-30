package device

import (
	"context"
	"net"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice"
)

type selfDialer func(ctx context.Context) (connection, error)

func (m *Manager) EnableDirectRemoted() {
	m.setSelfDialer(TransportRemoted, func(ctx context.Context) (connection, error) {
		dialCtx, cancel := context.WithTimeout(ctx, connectTimeout)
		defer cancel()
		transport, err := coredevice.DialRemoted(dialCtx, coredevice.RemotedOptions{
			ClientName: clientName,
			Logger:     m.logger,
		})
		if err != nil {
			return connection{}, err
		}
		dev, err := coredevice.Connect(dialCtx, transport)
		return connection{device: dev, transport: TransportRemoted}, err
	})
}

func (m *Manager) SetSelfDeviceDialer(dial func(ctx context.Context) (net.Conn, error)) {
	if dial == nil {
		m.setSelfDialer("", nil)
		return
	}
	m.setSelfDialer(TransportProxy, func(ctx context.Context) (connection, error) {
		conn, err := dial(ctx)
		if err != nil {
			return connection{}, err
		}
		dialCtx, cancel := context.WithTimeout(ctx, connectTimeout)
		defer cancel()
		dev, err := coredevice.ConnectProxy(dialCtx, conn, coredevice.TransportOptions{
			ClientName: clientName,
			Logger:     m.logger,
		})
		if err != nil {
			_ = conn.Close()
			return connection{}, err
		}
		return connection{device: dev, transport: TransportProxy}, nil
	})
}

type selfDiscovery struct {
	cancel context.CancelFunc
	done   chan struct{}
	err    error
}

func (m *Manager) setSelfDialer(transport string, dial selfDialer) {
	m.access.Lock()
	defer m.access.Unlock()
	if m.closed {
		return
	}
	if m.selfDiscovery != nil {
		m.selfDiscovery.cancel()
		m.selfDiscovery = nil
	}
	m.selfDialer = dial
	m.selfTransport = transport
	if dial != nil {
		m.discoverSelfLocked()
		return
	}
	if entry := m.selfEntryLocked(); entry != nil {
		entry.isSelf = false
		m.broadcastLocked(m.loseTunnelLocked(entry, errConnectionFailed.because(nil))...)
	}
}

func (m *Manager) selfEntryLocked() *deviceEntry {
	for _, entry := range m.devices {
		if entry.isSelf {
			return entry
		}
	}
	return nil
}

// IdentifySelfDevice returns once this device is listed, joining an identification that is under way.
func (m *Manager) IdentifySelfDevice(ctx context.Context) error {
	m.access.Lock()
	if m.selfEntryLocked() != nil {
		m.access.Unlock()
		return nil
	}
	discovery := m.discoverSelfLocked()
	m.access.Unlock()
	if discovery == nil {
		return errConnectionFailed.because(nil)
	}
	select {
	case <-discovery.done:
		return discovery.err
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (m *Manager) discoverSelfLocked() *selfDiscovery {
	if m.closed || m.selfDialer == nil || m.selfEntryLocked() != nil {
		return nil
	}
	if m.selfDiscovery != nil {
		return m.selfDiscovery
	}
	ctx, cancel := context.WithCancel(m.ctx)
	discovery := &selfDiscovery{cancel: cancel, done: make(chan struct{})}
	m.selfDiscovery = discovery
	dial := m.selfDialer
	go func() {
		defer cancel()
		discovery.err = m.discoverSelf(ctx, discovery, dial)
		if discovery.err != nil {
			m.logger.Warn("identify this device: ", discovery.err)
		}
		close(discovery.done)
	}()
	return discovery
}

func (m *Manager) discoverSelf(ctx context.Context, discovery *selfDiscovery, dial selfDialer) error {
	conn, err := dial(ctx)
	var values lockdownValues
	if err == nil {
		values = m.queryLockdownValues(ctx, conn.device)
	}
	m.access.Lock()
	defer m.access.Unlock()
	var closed <-chan struct{}
	if conn.device != nil {
		closed = closeDevice(conn.device)
	}
	if m.selfDiscovery != discovery {
		return context.Canceled
	}
	m.selfDiscovery = nil
	if err != nil {
		return errConnectionFailed.because(err)
	}
	udid := conn.device.Info().UDID
	if udid == "" {
		return errConnectionFailed.because(E.New("this device reported no UDID"))
	}
	_, existed := m.devices[udid]
	entry := m.getOrCreateLocked(udid)
	entry.isSelf = true
	entry.authState = AuthAuthenticated
	entry.quiesced = closed
	m.cacheMetadataLocked(entry, conn.device, values)
	event := m.updatedEventLocked(entry)
	if !existed {
		event.Event = "device_found"
	}
	m.broadcastLocked(event)
	return nil
}
