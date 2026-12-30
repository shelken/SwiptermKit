package device

import (
	"cmp"
	"context"
	"errors"
	"maps"
	"net/netip"
	"slices"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/pairing"

	"golang.org/x/sys/unix"
)

func (m *Manager) UpdateBonjourService(svc BonjourService) {
	key := svc.ServiceType + "/" + svc.ServiceName
	m.access.Lock()
	if m.closed {
		m.access.Unlock()
		return
	}
	m.bonjour[key] = svc
	events := m.reconcileBonjourLocked()
	m.notifyBonjourWaitersLocked()
	m.broadcastLocked(events...)
	m.access.Unlock()
}

func (m *Manager) RemoveBonjourService(serviceType, serviceName string) {
	key := serviceType + "/" + serviceName
	m.access.Lock()
	if m.closed {
		m.access.Unlock()
		return
	}
	if _, existed := m.bonjour[key]; !existed {
		m.access.Unlock()
		return
	}
	delete(m.bonjour, key)
	events := m.reconcileBonjourLocked()
	m.notifyBonjourWaitersLocked()
	m.broadcastLocked(events...)
	m.access.Unlock()
}

func (m *Manager) notifyBonjourWaitersLocked() {
	close(m.bonjourNotify)
	m.bonjourNotify = make(chan struct{})
}

func (m *Manager) reconcileBonjourLocked() []wireEvent {
	type matchedNetwork struct {
		addrs   []netip.AddrPort
		name    string
		model   string
		version int64
	}
	matchedPaired := make(map[string]matchedNetwork)
	manualByKey := make(map[string]BonjourService)

	for key, svc := range m.bonjour {
		switch svc.ServiceType {
		case remotePairingServiceType:
			addrs := sortDialableAddresses(svc.Addresses, svc.Port)
			if len(addrs) == 0 {
				continue
			}
			for udid, entry := range m.devices {
				if entry.remoteRecord == nil {
					continue
				}
				if entry.remoteRecord.MatchesService(svc.Identifier, svc.AuthTag) {
					prev := matchedPaired[udid]
					prev.addrs = append(prev.addrs, addrs...)
					prev.name = cmp.Or(prev.name, svc.Name)
					prev.model = cmp.Or(prev.model, svc.Model)
					prev.version = cmp.Or(prev.version, svc.WireProtocolVersion)
					matchedPaired[udid] = prev
				}
			}
		case manualPairingServiceType:
			if len(sortDialableAddresses(svc.Addresses, svc.Port)) > 0 {
				manualByKey[key] = svc
			}
		}
	}

	var events []wireEvent

	for udid, entry := range m.devices {
		if entry.remoteRecord == nil {
			continue
		}
		prevAvailable := entry.connectionState
		prevAdvert := entry.networkAdvertActive
		prevAddrs := entry.networkAddrs
		prevVersion := entry.wireProtocolVersion
		if matched, ok := matchedPaired[udid]; ok {
			entry.networkAddrs = sortAddrPorts(matched.addrs)
			entry.networkAdvertActive = true
			entry.wireProtocolVersion = cmp.Or(matched.version, entry.wireProtocolVersion)
			if entry.name == "" || entry.name == entry.udid {
				entry.name = cmp.Or(matched.name, entry.name)
			}
			if entry.model == "" {
				entry.model = matched.model
			}
		} else {
			entry.networkAddrs = nil
			entry.networkAdvertActive = len(entry.manualAddrs) > 0
		}
		m.recomputeStateLocked(entry)
		if entry.connectionState != prevAvailable || entry.networkAdvertActive != prevAdvert || (len(prevAddrs) == 0) != (len(entry.networkAddrs) == 0) || entry.wireProtocolVersion != prevVersion {
			rec := m.snapshotRecordLocked(entry)
			events = append(events, wireEvent{Event: "device_updated", Device: &rec})
		}
		if !slices.Equal(prevAddrs, entry.networkAddrs) {
			m.readMetadataLocked(entry)
		}
	}

	activeManualKeys := make(map[string]struct{}, len(manualByKey))
	for key, svc := range manualByKey {
		activeManualKeys[key] = struct{}{}
		addrs := sortDialableAddresses(svc.Addresses, svc.Port)
		if existing := m.findExistingForManualLocked(key, svc); existing != nil {
			prevPairable := existing.isWirelesslyPairable
			prevState := existing.connectionState
			existing.manualServiceKey = key
			existing.manualAddrs = addrs
			existing.isWirelesslyPairable = true
			existing.networkAdvertActive = true
			existing.wireProtocolVersion = cmp.Or(svc.WireProtocolVersion, existing.wireProtocolVersion)
			if svc.Name != "" && (existing.name == "" || existing.name == existing.udid) {
				existing.name = svc.Name
			}
			if svc.Model != "" && existing.model == "" {
				existing.model = svc.Model
			}
			m.recomputeStateLocked(existing)
			if existing.isWirelesslyPairable != prevPairable || existing.connectionState != prevState {
				rec := m.snapshotRecordLocked(existing)
				events = append(events, wireEvent{Event: "device_updated", Device: &rec})
			}
			continue
		}
		tempUDID := cmp.Or(svc.Identifier, svc.ServiceName)
		entry := m.getOrCreateLocked(tempUDID)
		entry.manualServiceKey = key
		entry.manualAddrs = addrs
		entry.isWirelesslyPairable = true
		entry.networkAdvertActive = true
		entry.wireProtocolVersion = svc.WireProtocolVersion
		entry.name = cmp.Or(svc.Name, svc.Model, tempUDID)
		entry.model = svc.Model
		entry.authState = AuthUnauthenticated
		m.recomputeStateLocked(entry)
		rec := m.snapshotRecordLocked(entry)
		events = append(events, wireEvent{Event: "device_found", Device: &rec})
	}

	for _, entry := range slices.Collect(maps.Values(m.devices)) {
		if entry.manualServiceKey == "" {
			continue
		}
		if _, stillPresent := activeManualKeys[entry.manualServiceKey]; stillPresent {
			continue
		}
		entry.manualServiceKey = ""
		entry.manualAddrs = nil
		entry.isWirelesslyPairable = false
		entry.networkAdvertActive = len(entry.networkAddrs) > 0
		if entry.remoteRecord == nil && entry.usbDeviceID == 0 && !entry.isSelf && entry.device == nil {
			events = append(events, m.removeEntryLocked(entry, errConnectionFailed.because(nil))...)
			continue
		}
		m.recomputeStateLocked(entry)
		rec := m.snapshotRecordLocked(entry)
		events = append(events, wireEvent{Event: "device_updated", Device: &rec})
	}

	return events
}

func (m *Manager) findExistingForManualLocked(key string, svc BonjourService) *deviceEntry {
	for _, entry := range m.devices {
		if entry.manualServiceKey == key {
			return entry
		}
		if svc.Identifier != "" {
			if entry.udid == svc.Identifier {
				return entry
			}
			if entry.remoteRecord != nil && entry.remoteRecord.DeviceIdentifier == svc.Identifier {
				return entry
			}
		}
	}
	return nil
}

func (m *Manager) connectNetwork(ctx context.Context, udid string, gen uint64, record *pairing.Record, addrs []netip.AddrPort) (*coredevice.Device, error) {
	dialCtx, dialCancel := context.WithTimeout(ctx, connectTimeout)
	defer dialCancel()
	var failures []error
	for _, address := range addrs {
		attemptCtx := dialCtx
		var cancel context.CancelFunc
		if len(addrs) > 1 {
			attemptCtx, cancel = context.WithTimeout(dialCtx, perAddressDialLimit)
		}
		transport, err := coredevice.DialRemotePairing(attemptCtx, coredevice.RemotePairingOptions{
			ClientName: clientName,
			Address:    address,
			Record:     record,
			Logger:     m.logger,
		})
		if err == nil {
			var dev *coredevice.Device
			dev, err = coredevice.Connect(attemptCtx, transport)
			if err == nil {
				if cancel != nil {
					cancel()
				}
				return dev, nil
			}
		}
		if cancel != nil {
			cancel()
		}
		if dialCtx.Err() != nil {
			return nil, dialCtx.Err()
		}
		if errors.Is(err, pairing.ErrVerifyFailed) {
			m.forgetRemoteRecord(udid, gen)
			return nil, errConnectionFailed.withErrno(unix.EACCES, err)
		}
		failures = append(failures, err)
	}
	return nil, E.Errors(failures...)
}

func (m *Manager) waitForNetworkAddresses(ctx context.Context, udid string, timeout time.Duration) ([]netip.AddrPort, error) {
	deadline := time.NewTimer(timeout)
	defer deadline.Stop()
	for {
		m.access.Lock()
		var addrs []netip.AddrPort
		if entry, ok := m.devices[udid]; ok && len(entry.networkAddrs) > 0 {
			addrs = slices.Clone(entry.networkAddrs)
		}
		waitCh := m.bonjourNotify
		m.access.Unlock()
		if len(addrs) > 0 {
			return addrs, nil
		}
		select {
		case <-waitCh:
		case <-deadline.C:
			return nil, errConnectionFailed.withErrno(unix.ETIMEDOUT, context.DeadlineExceeded)
		case <-ctx.Done():
			return nil, ctx.Err()
		}
	}
}

func (m *Manager) forgetRemoteRecord(udid string, expectedGen uint64) {
	m.access.Lock()
	if !m.generationMatchesLocked(udid, expectedGen) {
		m.access.Unlock()
		return
	}
	entry := m.devices[udid]
	entry.remoteRecord = nil
	entry.networkAddrs = nil
	entry.networkAdvertActive = len(entry.manualAddrs) > 0
	if !entry.lockdownPaired && !entry.isSelf {
		entry.authState = AuthUnauthenticated
	}
	if !entry.isSelf && entry.usbDeviceID == 0 && len(entry.manualAddrs) == 0 && entry.device == nil {
		m.broadcastLocked(m.removeEntryLocked(entry, errConnectionFailed.because(nil))...)
	} else {
		m.recomputeStateLocked(entry)
		rec := m.snapshotRecordLocked(entry)
		m.broadcastLocked(wireEvent{Event: "device_updated", Device: &rec})
	}
	m.access.Unlock()
	_ = m.store.remove(udid)
}
