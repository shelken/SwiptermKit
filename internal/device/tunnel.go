package device

import (
	"cmp"
	"context"
	"fmt"
	"net/netip"
	"slices"
	"strings"

	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/lockdown"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/usbmuxd"

	"github.com/google/uuid"
)

type connectAttempt struct {
	cancel context.CancelFunc
	done   chan struct{}
	err    error
}

type connectTarget struct {
	udid         string
	generation   uint64
	dialSelf     selfDialer
	usbDeviceID  uint64
	usbmux       *usbmuxd.Client
	remoteRecord *pairing.Record
	networkAddrs []netip.AddrPort
}

type connection struct {
	device     *coredevice.Device
	transport  string
	usbOptions *lockdown.Options
}

type usageAssertion struct {
	flags *int64
}

// remotepairingd brings a tunnel up for a usage assertion and cancels it with
// "No active usage assertions" as soon as the last one is released (macOS
// 26C60, 0x10003df80..0x10003f1c0). A tunnel that fails invalidates its
// assertions and is not brought up again.
func (m *Manager) addHolderLocked(entry *deviceEntry) string {
	id := uuid.NewString()
	entry.holders[id] = nil
	m.holders[id] = entry
	return id
}

func (m *Manager) availableDeviceLocked(udid string) *deviceEntry {
	entry := m.devices[udid]
	if entry != nil {
		m.reapLocked(entry)
		entry = m.devices[udid]
	}
	if m.closed || entry == nil || entry.connectionState == ConnectionUnavailable {
		return nil
	}
	return entry
}

// lockTunnel returns with m.access held unless it fails, which releases the holder.
func (m *Manager) lockTunnel(ctx context.Context, id string) (*deviceEntry, error) {
	m.access.Lock()
	for {
		entry := m.holders[id]
		if entry == nil {
			m.access.Unlock()
			return nil, errTunnel.because(nil)
		}
		if err := m.reapLocked(entry); err != nil {
			m.access.Unlock()
			return nil, err
		}
		if entry.device != nil {
			return entry, nil
		}
		attempt := entry.connecting
		if attempt == nil {
			attempt = m.startConnectLocked(entry)
		}
		m.access.Unlock()
		var err error
		select {
		case <-attempt.done:
			err = attempt.err
		case <-ctx.Done():
			err = ctx.Err()
		}
		if err != nil {
			m.release(id)
			return nil, err
		}
		m.access.Lock()
	}
}

func (m *Manager) release(id string) {
	m.access.Lock()
	defer m.access.Unlock()
	entry, ok := m.holders[id]
	if !ok {
		return
	}
	delete(m.holders, id)
	delete(entry.holders, id)
	if len(entry.holders) == 0 {
		m.dropTunnelLocked(entry)
	}
	previous := entry.connectionState
	m.recomputeStateLocked(entry)
	if entry.connectionState != previous {
		m.broadcastLocked(m.updatedEventLocked(entry))
	}
}

func (m *Manager) startConnectLocked(entry *deviceEntry) *connectAttempt {
	ctx, cancel := context.WithCancel(m.ctx)
	attempt := &connectAttempt{cancel: cancel, done: make(chan struct{})}
	entry.connecting = attempt
	target := connectTarget{
		udid:         entry.udid,
		generation:   entry.generation,
		usbDeviceID:  entry.usbDeviceID,
		usbmux:       m.usbmuxClient,
		remoteRecord: entry.remoteRecord,
		networkAddrs: slices.Clone(entry.networkAddrs),
	}
	if entry.isSelf {
		target.dialSelf = m.selfDialer
	}
	go m.runConnect(ctx, entry, attempt, target, entry.quiesced)
	return attempt
}

func (m *Manager) runConnect(ctx context.Context, entry *deviceEntry, attempt *connectAttempt, target connectTarget, quiesced <-chan struct{}) {
	defer close(attempt.done)
	defer attempt.cancel()
	if quiesced != nil {
		<-quiesced
	}
	conn, err := m.connectTransport(ctx, target)
	var values lockdownValues
	if err == nil {
		values = m.queryLockdownValues(ctx, conn.device)
	}
	updatedRecord, finalUDID := m.finishConnect(entry, attempt, target, conn, values, err)
	if updatedRecord == nil {
		return
	}
	if err := m.store.save(finalUDID, updatedRecord); err != nil {
		m.logger.Warn("save pairing record for ", finalUDID, ": ", err)
	} else if finalUDID != target.udid {
		_ = m.store.remove(target.udid)
	}
}

func (m *Manager) finishConnect(
	entry *deviceEntry,
	attempt *connectAttempt,
	target connectTarget,
	conn connection,
	values lockdownValues,
	err error,
) (updatedRecord *pairing.Record, finalUDID string) {
	m.access.Lock()
	defer m.access.Unlock()
	if entry.connecting != attempt {
		attempt.err = cmp.Or(err, errTunnel.because(nil))
		if conn.device != nil {
			_ = conn.device.Close()
		}
		return nil, ""
	}
	entry.connecting = nil
	if err != nil {
		m.logger.Debug("connect to ", target.udid, ": ", err)
		attempt.err = errTunnel.because(err)
		m.broadcastLocked(m.loseTunnelLocked(entry, attempt.err)...)
		return nil, ""
	}
	var events []wireEvent
	migrated := false
	if realUDID := conn.device.Info().UDID; realUDID != "" && realUDID != entry.udid {
		entry, events = m.migrateEntryLocked(entry, realUDID)
		migrated = entry.remoteRecord != nil
		if entry.device != nil {
			_ = conn.device.Close()
			m.broadcastLocked(append(events, m.updatedEventLocked(entry))...)
			return nil, ""
		}
	}
	updatedRecord = m.applyConnectedDeviceLocked(entry, conn.device, conn.transport, values)
	if migrated {
		updatedRecord = entry.remoteRecord
	}
	m.broadcastLocked(append(events, m.updatedEventLocked(entry))...)
	if conn.usbOptions != nil && !entry.remotePairingChecked && !coredevice.IsGuest(entry.udid) {
		entry.remotePairingChecked = true
		go m.rememberRemotePairing(m.addHolderLocked(entry), entry, entry.generation, *conn.usbOptions, conn.device)
	}
	go m.watchDevice(entry, conn.device, entry.resetGen)
	return updatedRecord, entry.udid
}

func (m *Manager) migrateEntryLocked(old *deviceEntry, realUDID string) (*deviceEntry, []wireEvent) {
	entry := m.getOrCreateLocked(realUDID)
	for id, assertion := range old.holders {
		entry.holders[id] = assertion
		m.holders[id] = entry
	}
	clear(old.holders)
	if old.remoteRecord != nil && entry.remoteRecord == nil {
		copied := *old.remoteRecord
		copied.DeviceUDID = realUDID
		entry.remoteRecord = &copied
	}
	if len(entry.networkAddrs) == 0 {
		entry.networkAddrs = old.networkAddrs
		entry.networkAdvertActive = old.networkAdvertActive
	}
	entry.usbDeviceID = cmp.Or(entry.usbDeviceID, old.usbDeviceID)
	entry.usbPasswordProtected = cmp.Or(entry.usbPasswordProtected, old.usbPasswordProtected)
	entry.ecid = cmp.Or(entry.ecid, old.ecid)
	entry.lockdownPaired = entry.lockdownPaired || old.lockdownPaired
	return entry, m.removeEntryLocked(old, nil)
}

func (m *Manager) dropTunnelLocked(entry *deviceEntry) {
	if attempt := entry.connecting; attempt != nil {
		entry.connecting = nil
		entry.quiesced = attempt.done
		attempt.cancel()
	}
	if dev := entry.device; dev != nil {
		entry.device = nil
		entry.quiesced = closeDevice(dev)
	}
	entry.activeTransport = ""
	entry.tunnelIP = ""
	entry.services = nil
}

func closeDevice(dev *coredevice.Device) <-chan struct{} {
	closed := make(chan struct{})
	go func() {
		defer close(closed)
		_ = dev.Close()
	}()
	return closed
}

func (m *Manager) invalidateHoldersLocked(entry *deviceEntry, err error) []wireEvent {
	var invalidated []string
	for id, assertion := range entry.holders {
		delete(m.holders, id)
		if assertion != nil {
			invalidated = append(invalidated, id)
		}
	}
	clear(entry.holders)
	m.dropTunnelLocked(entry)
	if len(invalidated) == 0 {
		return nil
	}
	slices.Sort(invalidated)
	described, underlying := describeError(err)
	return []wireEvent{{
		Event:        "assertions_invalidated",
		UDID:         entry.udid,
		AssertionIDs: invalidated,
		ErrorCode:    described.code,
		Code:         described.code,
		Message:      described.message,
		Underlying:   underlying,
	}}
}

func (m *Manager) loseTunnelLocked(entry *deviceEntry, err error) []wireEvent {
	if !entry.isSelf && entry.usbDeviceID == 0 && entry.remoteRecord == nil && len(entry.manualAddrs) == 0 {
		return m.removeEntryLocked(entry, err)
	}
	events := m.invalidateHoldersLocked(entry, err)
	m.recomputeStateLocked(entry)
	return append(events, m.updatedEventLocked(entry))
}

func (m *Manager) watchDevice(entry *deviceEntry, dev *coredevice.Device, since uint64) {
	for {
		_, err := dev.WaitReset(m.ctx, since)
		m.access.Lock()
		if entry.device != dev {
			m.access.Unlock()
			return
		}
		if err != nil {
			m.broadcastLocked(m.loseTunnelLocked(entry, errTunnel.because(err))...)
			m.access.Unlock()
			return
		}
		if m.refreshServicesLocked(entry) {
			m.broadcastLocked(m.updatedEventLocked(entry))
		}
		since = entry.resetGen
		m.access.Unlock()
	}
}

func (m *Manager) reapLocked(entry *deviceEntry) error {
	if entry.device != nil && entry.device.Closed() {
		err := errTunnel.because(entry.device.Err())
		m.broadcastLocked(m.loseTunnelLocked(entry, err)...)
		return err
	}
	return nil
}

func (m *Manager) connectTransport(ctx context.Context, target connectTarget) (connection, error) {
	if target.dialSelf != nil {
		return target.dialSelf(ctx)
	}
	usable := target.remoteRecord != nil && len(target.networkAddrs) > 0
	if target.usbDeviceID != 0 && target.usbmux != nil {
		conn, err := m.connectUSB(ctx, target)
		if err == nil || !usable {
			return conn, err
		}
	}
	if !usable {
		return connection{}, errConnectionFailed.because(nil)
	}
	dev, err := m.connectNetwork(ctx, target.udid, target.generation, target.remoteRecord, target.networkAddrs)
	return connection{device: dev, transport: TransportNetwork}, err
}

func (m *Manager) applyConnectedDeviceLocked(entry *deviceEntry, dev *coredevice.Device, transport string, values lockdownValues) *pairing.Record {
	updatedRecord := m.cacheMetadataLocked(entry, dev, values)
	delete(m.byRSDName, entry.rsdName)
	m.nextRSDSession++
	entry.rsdName = fmt.Sprintf("coredevice-%d", m.nextRSDSession)
	entry.rsdUUID = strings.ToUpper(uuid.NewString())
	m.byRSDName[entry.rsdName] = entry
	entry.authState = AuthAuthenticated
	entry.activeTransport = transport
	entry.device = dev
	addr := dev.Address()
	if addr.IsValid() && !addr.IsUnspecified() {
		entry.tunnelIP = addr.WithZone("").String()
	}
	m.refreshServicesLocked(entry)
	m.recomputeStateLocked(entry)
	return updatedRecord
}

func (m *Manager) refreshServicesLocked(entry *deviceEntry) bool {
	gen := entry.device.ResetGen()
	if entry.services != nil && entry.resetGen == gen {
		return false
	}
	entry.resetGen = gen
	details := entry.device.ServiceDetails()
	entry.services = make(map[string]ServiceRecord, len(details))
	for name, detail := range details {
		entry.services[name] = serviceRecord(detail)
	}
	return true
}

func (m *Manager) AcquireAssertion(ctx context.Context, udid string, flags *int64) (string, DeviceRecord, error) {
	m.access.Lock()
	entry := m.availableDeviceLocked(udid)
	if entry == nil {
		m.access.Unlock()
		return "", DeviceRecord{}, errDeviceNotFound.because(nil)
	}
	if entry.authState != AuthAuthenticated {
		m.access.Unlock()
		return "", DeviceRecord{}, errPairingRequired.because(nil)
	}
	id := m.addHolderLocked(entry)
	m.access.Unlock()
	if err := m.prepareDeveloperServices(ctx, id); err != nil {
		return "", DeviceRecord{}, err
	}
	entry, err := m.lockTunnel(ctx, id)
	if err != nil {
		return "", DeviceRecord{}, err
	}
	defer m.access.Unlock()
	entry.holders[id] = &usageAssertion{flags: flags}
	refreshed := m.refreshServicesLocked(entry)
	previous := entry.connectionState
	m.recomputeStateLocked(entry)
	record := m.snapshotRecordLocked(entry)
	if refreshed || entry.connectionState != previous {
		m.broadcastLocked(wireEvent{Event: "device_updated", Device: &record})
	}
	return id, record, nil
}

func (m *Manager) ReleaseAssertion(id string) {
	m.release(strings.ToLower(id))
}

func (m *Manager) isPublishedLocked(entry *deviceEntry) bool {
	for _, assertion := range entry.holders {
		if assertion != nil {
			return entry.device != nil && !entry.device.Closed()
		}
	}
	return false
}
