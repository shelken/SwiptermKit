package device

import (
	"context"
	"errors"
	"maps"
	"net"
	"slices"
	"time"

	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/lockdown"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/usbmuxd"
)

func (m *Manager) SetUSBMuxDialer(dial func(context.Context) (net.Conn, error)) {
	m.access.Lock()
	if m.usbmuxCancel != nil {
		m.usbmuxCancel()
		m.usbmuxCancel = nil
	}
	m.usbmuxClient = nil
	if dial == nil || m.closed {
		m.detachAllUSBLocked()
		m.access.Unlock()
		return
	}
	ctx, cancel := context.WithCancel(m.ctx)
	client := usbmuxd.NewClient(usbmuxd.Options{Dial: dial, ClientName: clientName})
	m.usbmuxCancel = cancel
	m.usbmuxClient = client
	m.access.Unlock()
	go m.usbmuxLoop(ctx, client)
}

func (m *Manager) detachAllUSBLocked() {
	var events []wireEvent
	var toClose []*coredevice.Device
	for _, entry := range slices.Collect(maps.Values(m.devices)) {
		if entry.usbDeviceID == 0 {
			continue
		}
		entry.usbDeviceID = 0
		entry.usbPasswordProtected = nil
		if entry.device != nil && entry.activeTransport == TransportUSB {
			toClose = append(toClose, entry.device)
		}
		if entry.remoteRecord == nil && !entry.isSelf && len(entry.manualAddrs) == 0 && entry.device == nil {
			events = append(events, m.removeEntryLocked(entry, errConnectionFailed.because(nil))...)
			continue
		}
		m.recomputeStateLocked(entry)
		rec := m.snapshotRecordLocked(entry)
		events = append(events, wireEvent{Event: "device_updated", Device: &rec})
	}
	m.broadcastLocked(events...)
	for _, dev := range toClose {
		go dev.Close()
	}
}

func (m *Manager) usbmuxLoop(ctx context.Context, client *usbmuxd.Client) {
	backoff := 500 * time.Millisecond
	for ctx.Err() == nil {
		seen := make(map[uint64]string)
		err := client.Listen(ctx, func(ev usbmuxd.Event) bool {
			backoff = 500 * time.Millisecond
			if ev.Device.Connection != "" && ev.Device.Connection != "USB" {
				return false
			}
			switch ev.Type {
			case usbmuxd.EventAttached:
				seen[ev.Device.ID] = ev.Device.UDID
				m.handleUSBAttached(ctx, client, ev.Device)
			case usbmuxd.EventPaired:
				m.handleUSBPaired(ctx, client, ev.Device)
			case usbmuxd.EventDetached:
				delete(seen, ev.Device.ID)
				m.handleUSBDetached(ev.Device)
			}
			return false
		})
		if ctx.Err() != nil {
			return
		}
		if len(seen) > 0 {
			m.access.Lock()
			m.detachAllUSBLocked()
			m.access.Unlock()
		}
		m.logger.Debug("usbmuxd listen ended: ", err)
		timer := time.NewTimer(backoff)
		select {
		case <-ctx.Done():
			timer.Stop()
			return
		case <-timer.C:
		}
		backoff = min(backoff*2, 3*time.Second)
	}
}

func (m *Manager) handleUSBAttached(ctx context.Context, client *usbmuxd.Client, dev usbmuxd.Device) {
	m.access.Lock()
	_, existed := m.devices[dev.UDID]
	entry := m.getOrCreateLocked(dev.UDID)
	entry.usbDeviceID = dev.ID
	m.recomputeStateLocked(entry)
	rec := m.snapshotRecordLocked(entry)
	evName := "device_updated"
	if !existed {
		evName = "device_found"
	}
	m.broadcastLocked(wireEvent{Event: evName, Device: &rec})
	m.access.Unlock()

	go m.probeUSBDevice(ctx, client, dev)
}

func (m *Manager) probeUSBDevice(ctx context.Context, client *usbmuxd.Client, dev usbmuxd.Device) {
	probeCtx, cancel := context.WithTimeout(ctx, 5*time.Second)
	defer cancel()

	_, pairErr := client.ReadPairRecord(probeCtx, dev.UDID)
	paired := pairErr == nil

	lc := lockdown.NewClient(lockdown.Options{
		ClientName: clientName,
		USBMux:     true,
		Logger:     m.logger,
		Dial: func(ctx context.Context, port uint16) (net.Conn, error) {
			return client.Dial(ctx, dev.ID, port)
		},
	})
	global := map[string]any{"UniqueDeviceID": dev.UDID}
	for _, key := range []string{"UniqueChipID", "DeviceName", "ProductType", "ProductVersion", "PasswordProtected"} {
		if val, err := lc.GetValue(probeCtx, key); err == nil && val != nil {
			global[key] = val
		}
	}

	m.access.Lock()
	entry, ok := m.devices[dev.UDID]
	if !ok || entry.usbDeviceID != dev.ID || m.usbmuxClient != client || ctx.Err() != nil {
		m.access.Unlock()
		return
	}
	entry.lockdownPaired = paired
	if paired || entry.remoteRecord != nil {
		if entry.authState != AuthManualPairingInProgress {
			entry.authState = AuthAuthenticated
		}
	}
	if name, _ := global["DeviceName"].(string); name != "" {
		entry.name = name
	}
	if model, _ := global["ProductType"].(string); model != "" {
		entry.model = model
	}
	if osVersion, _ := global["ProductVersion"].(string); osVersion != "" {
		entry.osVersion = osVersion
	}
	if ecid := uniqueChipID(global["UniqueChipID"]); ecid != 0 {
		entry.ecid = ecid
	}
	if locked, ok := global["PasswordProtected"].(bool); ok {
		entry.usbPasswordProtected = &locked
	}
	if entry.propertiesBPlist == "" {
		entry.lockdownBPlist = encodeBPlist(lockdownValues{"NULL": global})
	}
	m.recomputeStateLocked(entry)
	rec := m.snapshotRecordLocked(entry)
	m.broadcastLocked(wireEvent{Event: "device_updated", Device: &rec})
	m.readMetadataLocked(entry)
	m.access.Unlock()
}

func (m *Manager) handleUSBPaired(ctx context.Context, client *usbmuxd.Client, dev usbmuxd.Device) {
	go m.probeUSBDevice(ctx, client, dev)
}

func (m *Manager) handleUSBDetached(dev usbmuxd.Device) {
	m.access.Lock()
	entry, ok := m.devices[dev.UDID]
	if !ok || entry.usbDeviceID != dev.ID {
		m.access.Unlock()
		return
	}
	entry.usbDeviceID = 0
	entry.usbPasswordProtected = nil
	var toClose *coredevice.Device
	if entry.device != nil && entry.activeTransport == TransportUSB {
		toClose = entry.device
	}
	if entry.remoteRecord == nil && !entry.isSelf && len(entry.manualAddrs) == 0 && entry.device == nil {
		m.broadcastLocked(m.removeEntryLocked(entry, errConnectionFailed.because(nil))...)
		m.access.Unlock()
		return
	}
	m.recomputeStateLocked(entry)
	rec := m.snapshotRecordLocked(entry)
	m.broadcastLocked(wireEvent{Event: "device_updated", Device: &rec})
	m.access.Unlock()

	if toClose != nil {
		_ = toClose.Close()
	}
}

func (m *Manager) connectUSB(ctx context.Context, target connectTarget) (connection, error) {
	readCtx, readCancel := context.WithTimeout(ctx, connectTimeout)
	data, err := target.usbmux.ReadPairRecord(readCtx, target.udid)
	readCancel()
	if err != nil {
		return connection{}, errPairingRecordNotFound.because(err)
	}
	record, err := lockdown.ParsePairRecord(data)
	if err != nil {
		return connection{}, err
	}
	record.UDID = target.udid
	opts := lockdown.Options{
		ClientName: clientName,
		USBMux:     true,
		Record:     record,
		Logger:     m.logger,
		Dial: func(ctx context.Context, port uint16) (net.Conn, error) {
			return target.usbmux.Dial(ctx, target.usbDeviceID, port)
		},
	}
	dialCtx, cancel := context.WithTimeout(ctx, connectTimeout)
	transport, err := coredevice.DialLockdown(dialCtx, opts)
	var dev *coredevice.Device
	if err == nil {
		dev, err = coredevice.Connect(dialCtx, transport)
	}
	cancel()
	if err == nil {
		return connection{device: dev, transport: TransportUSB, usbOptions: &opts}, nil
	}
	if !errors.Is(err, lockdown.ErrInvalidService) {
		return connection{}, err
	}
	// iOS 17.0-17.3.x lacks CoreDeviceProxy over USB; upgrade to wireless RemotePairing tunnel.
	rpRecord, err := m.ensureUSBRPRecord(ctx, target.udid, target.generation, opts)
	if err != nil {
		return connection{}, err
	}
	_ = lockdown.NewClient(opts).SetValue(ctx, "com.apple.mobile.wireless_lockdown", "EnableWifiConnections", true)
	addrs, err := m.waitForNetworkAddresses(ctx, target.udid, remotePairingTimeout)
	if err != nil {
		return connection{}, err
	}
	dev, err = m.connectNetwork(ctx, target.udid, target.generation, rpRecord, addrs)
	return connection{device: dev, transport: TransportNetwork}, err
}

func (m *Manager) ensureUSBRPRecord(ctx context.Context, udid string, gen uint64, opts lockdown.Options) (*pairing.Record, error) {
	m.access.Lock()
	if entry, ok := m.devices[udid]; ok && entry.generation == gen && entry.remoteRecord != nil {
		rec := entry.remoteRecord
		m.access.Unlock()
		return rec, nil
	}
	m.access.Unlock()
	return m.setupRemotePairingOverLockdown(ctx, udid, gen, opts)
}

func (m *Manager) setupRemotePairingOverLockdown(ctx context.Context, udid string, gen uint64, opts lockdown.Options) (*pairing.Record, error) {
	setupCtx, cancel := context.WithTimeout(ctx, remotePairingTimeout)
	defer cancel()
	conn, err := lockdown.NewClient(opts).DialService(setupCtx, lockdown.RemotePairing)
	if err != nil {
		return nil, err
	}
	record, err := pairing.Setup(setupCtx, conn, pairing.SetupOptions{HostName: m.hostName, Logger: m.logger})
	if err != nil {
		return nil, err
	}
	if record.DeviceUDID == "" {
		record.DeviceUDID = udid
	}
	m.access.Lock()
	if !m.generationMatchesLocked(udid, gen) {
		m.access.Unlock()
		return nil, context.Canceled
	}
	m.access.Unlock()
	if err := m.store.save(udid, record); err != nil {
		return nil, err
	}
	m.access.Lock()
	if !m.generationMatchesLocked(udid, gen) {
		m.access.Unlock()
		_ = m.store.remove(udid)
		return nil, context.Canceled
	}
	entry := m.devices[udid]
	entry.remoteRecord = record
	entry.authState = AuthAuthenticated
	events := m.reconcileBonjourLocked()
	m.broadcastLocked(events...)
	m.access.Unlock()
	return record, nil
}

// rememberRemotePairing keeps the tunnel through holder until the device reached
// over USB can also be reached over the network.
func (m *Manager) rememberRemotePairing(holder string, entry *deviceEntry, generation uint64, opts lockdown.Options, dev *coredevice.Device) {
	defer m.release(holder)
	ctx, cancel := context.WithTimeout(m.ctx, 2*remotePairingTimeout)
	defer cancel()
	go func() {
		select {
		case <-dev.Done():
			cancel()
		case <-ctx.Done():
		}
	}()
	if err := m.verifyRemotePairing(ctx, entry, generation, opts, dev); err != nil {
		m.logger.Debug("set up remote pairing over USB: ", err)
		m.access.Lock()
		entry.remotePairingChecked = false
		m.access.Unlock()
	}
}

func (m *Manager) verifyRemotePairing(ctx context.Context, entry *deviceEntry, generation uint64, opts lockdown.Options, dev *coredevice.Device) error {
	locked, err := dev.Locked(ctx)
	if err != nil {
		return err
	}
	if locked {
		return coredevice.ErrLocked
	}
	m.access.Lock()
	existing := entry.remoteRecord
	udid := entry.udid
	m.access.Unlock()
	if existing != nil {
		conn, err := lockdown.NewClient(opts).DialService(ctx, lockdown.RemotePairing)
		if err != nil {
			return err
		}
		session, err := pairing.Verify(ctx, conn, existing, m.logger)
		if err == nil {
			return session.Close()
		}
		if !errors.Is(err, pairing.ErrVerifyFailed) {
			return err
		}
	}
	_, err = m.setupRemotePairingOverLockdown(ctx, udid, generation, opts)
	return err
}
