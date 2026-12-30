package device

import (
	"cmp"
	"context"
	"errors"
	"net"
	"net/netip"
	"slices"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice/lockdown"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/usbmuxd"
)

type pairingSession struct {
	ctx    context.Context
	cancel context.CancelFunc
	pinCh  chan string
	done   chan struct{}
	record DeviceRecord
	err    error
}

func (m *Manager) Pair(ctx context.Context, udid string, requireNonInteractive bool) (DeviceRecord, error) {
	m.access.Lock()
	entry := m.availableDeviceLocked(udid)
	if entry == nil {
		m.access.Unlock()
		return DeviceRecord{}, errDeviceNotFound.because(nil)
	}
	if entry.authState == AuthAuthenticated {
		m.access.Unlock()
		return DeviceRecord{}, errAlreadyPaired.because(nil)
	}
	if requireNonInteractive {
		m.access.Unlock()
		return DeviceRecord{}, errInteractivePairingRequired.because(nil)
	}
	if session := m.activePairings[udid]; session != nil {
		m.access.Unlock()
		select {
		case <-session.done:
		case <-ctx.Done():
			session.cancel()
			<-session.done
		}
		return session.record, session.err
	}

	usbID := entry.usbDeviceID
	usbmux := m.usbmuxClient
	manualAddrs := slices.Clone(entry.manualAddrs)
	pairCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	session := &pairingSession{ctx: pairCtx, cancel: cancel, pinCh: make(chan string, 1), done: make(chan struct{})}
	m.activePairings[udid] = session
	entry.authState = AuthManualPairingInProgress
	m.broadcastLocked(m.updatedEventLocked(entry))
	m.access.Unlock()

	var record *pairing.Record
	var err error
	switch {
	case usbID != 0 && usbmux != nil:
		err = m.pairUSB(pairCtx, udid, usbID, usbmux)
	case len(manualAddrs) > 0:
		record, err = m.pairWireless(udid, manualAddrs, session)
	default:
		err = errPairingFailed.because(nil)
	}

	m.access.Lock()
	defer m.access.Unlock()
	defer close(session.done)
	delete(m.activePairings, udid)
	switch {
	case pairCtx.Err() != nil:
		session.err = errPairingCancelled.because(nil)
	case err != nil:
		session.err = describePairingError(err)
	case record != nil:
		if err := m.store.save(record.DeviceUDID, record); err != nil {
			session.err = errPairingFailed.because(err)
			break
		}
		session.record, _ = m.installPairedRecordLocked(udid, record.DeviceUDID, record)
		return session.record, nil
	case m.devices[udid] != entry || entry.usbDeviceID != usbID:
		session.err = errDeviceNotFound.because(nil)
	default:
		entry.lockdownPaired = true
	}
	if m.devices[udid] == entry {
		if entry.authState == AuthManualPairingInProgress {
			entry.authState = AuthUnauthenticated
			if entry.lockdownPaired || entry.remoteRecord != nil || entry.isSelf {
				entry.authState = AuthAuthenticated
			}
			m.broadcastLocked(m.updatedEventLocked(entry))
			m.readMetadataLocked(entry)
		}
		session.record = m.snapshotRecordLocked(entry)
	}
	return session.record, session.err
}

func describePairingError(err error) error {
	var rejected *pairing.RejectedError
	switch {
	case errors.As(err, &rejected):
		return errDeviceRejectedPairing.because(err)
	case strings.Contains(err.Error(), "UserDeniedPairing"):
		return errUserRejectedPairing.because(err)
	default:
		return errPairingFailed.because(err)
	}
}

func (m *Manager) pairUSB(ctx context.Context, udid string, usbID uint64, client *usbmuxd.Client) error {
	if _, err := client.ReadPairRecord(ctx, udid); err == nil {
		return nil
	}
	buid, err := client.ReadBUID(ctx)
	if err != nil {
		return err
	}
	opts := lockdown.Options{
		ClientName: clientName,
		USBMux:     true,
		Logger:     m.logger,
		Dial: func(ctx context.Context, port uint16) (net.Conn, error) {
			return client.Dial(ctx, usbID, port)
		},
	}
	lc := lockdown.NewClient(opts)
	p, err := lc.NewPairing(ctx, buid, udid, m.hostName)
	if err != nil {
		return err
	}
	m.access.Lock()
	m.broadcastLocked(wireEvent{Event: "awaiting_user_consent", UDID: udid})
	m.access.Unlock()

	recordData, err := lc.Pair(ctx, p)
	if err != nil {
		return err
	}
	return client.SavePairRecord(ctx, usbID, udid, recordData)
}

func (m *Manager) pairWireless(udid string, addrs []netip.AddrPort, session *pairingSession) (*pairing.Record, error) {
	ctx := session.ctx
	lastIncorrect := false
	for {
		var dialer net.Dialer
		var conn net.Conn
		var dialErr error
		for _, addr := range addrs {
			conn, dialErr = dialer.DialContext(ctx, "tcp", addr.String())
			if dialErr == nil {
				break
			}
		}
		if dialErr != nil {
			return nil, E.Cause(dialErr, "connect to manual pairing")
		}
		record, err := pairing.Setup(ctx, conn, pairing.SetupOptions{
			HostName: m.hostName,
			Logger:   m.logger,
			OnAwaitingConsent: func() {
				m.access.Lock()
				m.broadcastLocked(wireEvent{Event: "awaiting_user_consent", UDID: udid})
				m.access.Unlock()
			},
			RequestPIN: func(pinCtx context.Context) (string, error) {
				incorrect := lastIncorrect
				throttle := 0
				m.access.Lock()
				m.broadcastLocked(wireEvent{
					Event:                "pairing_challenge",
					UDID:                 udid,
					LastAttemptIncorrect: &incorrect,
					ThrottleSeconds:      &throttle,
				})
				m.access.Unlock()
				select {
				case pin := <-session.pinCh:
					return strings.TrimSpace(pin), nil
				case <-pinCtx.Done():
					return "", pinCtx.Err()
				}
			},
		})
		if err != nil {
			if errors.Is(err, pairing.ErrAuthentication) && ctx.Err() == nil {
				lastIncorrect = true
				continue
			}
			return nil, err
		}
		record.DeviceUDID = cmp.Or(record.DeviceUDID, udid)
		return record, nil
	}
}

func (m *Manager) installPairedRecordLocked(previousUDID, realUDID string, record *pairing.Record) (DeviceRecord, Summary) {
	var events []wireEvent
	if previousUDID != "" && previousUDID != realUDID {
		if oldEntry, ok := m.devices[previousUDID]; ok {
			events = append(events, m.removeEntryLocked(oldEntry, errConnectionFailed.because(nil))...)
		}
	}
	_, existed := m.devices[realUDID]
	entry := m.getOrCreateLocked(realUDID)
	entry.remoteRecord = record
	entry.authState = AuthAuthenticated
	entry.name = cmp.Or(record.DeviceName, entry.name, realUDID)
	entry.model = cmp.Or(record.DeviceModel, entry.model)
	m.recomputeStateLocked(entry)
	rec := m.snapshotRecordLocked(entry)
	evName := "device_updated"
	if !existed {
		evName = "device_found"
	}
	events = append(events, wireEvent{Event: evName, Device: &rec})
	events = append(events, m.reconcileBonjourLocked()...)
	m.readMetadataLocked(entry)
	m.broadcastLocked(events...)
	return m.snapshotRecordLocked(entry), m.snapshotSummaryLocked(entry)
}

func (m *Manager) ImportPairingRecord(data []byte) (Summary, error) {
	record, err := pairing.ParseRecord(data)
	if err != nil {
		return Summary{}, err
	}
	if len(record.AltIRK) != 16 {
		return Summary{}, errPairingRecordMissingInfo.because(E.New("AltIRK"))
	}
	udid := strings.TrimSpace(cmp.Or(record.DeviceUDID, record.DeviceIdentifier, record.Identifier))
	if udid == "" {
		return Summary{}, errPairingRecordMissingInfo.because(E.New("DeviceUDID"))
	}
	if record.DeviceUDID == "" {
		record.DeviceUDID = udid
	}
	if err := m.store.save(udid, record); err != nil {
		return Summary{}, err
	}
	m.access.Lock()
	_, summary := m.installPairedRecordLocked("", udid, record)
	m.access.Unlock()
	return summary, nil
}

func (m *Manager) ExportPairingRecord(udid string) ([]byte, error) {
	m.access.Lock()
	entry := m.lookupLocked("", udid)
	if entry == nil {
		entry = m.lookupLocked(udid, "")
	}
	if entry == nil {
		m.access.Unlock()
		return nil, errDeviceNotFound.because(nil)
	}
	if entry.remoteRecord == nil {
		m.access.Unlock()
		return nil, errPairingRecordNotFound.because(nil)
	}
	copied := *entry.remoteRecord
	copied.DeviceUDID = cmp.Or(copied.DeviceUDID, entry.udid)
	copied.DeviceName = cmp.Or(copied.DeviceName, entry.name)
	copied.DeviceModel = cmp.Or(copied.DeviceModel, entry.model)
	m.access.Unlock()
	return copied.Marshal()
}

func (m *Manager) AttemptPIN(udid, pin string) error {
	m.access.Lock()
	defer m.access.Unlock()
	session := m.activePairings[udid]
	if session == nil || session.ctx.Err() != nil {
		return errNotBeingPaired.because(nil)
	}
	select {
	case <-session.pinCh:
	default:
	}
	select {
	case session.pinCh <- pin:
	default:
	}
	return nil
}

func (m *Manager) CancelPair(udid string) (DeviceRecord, error) {
	m.access.Lock()
	session := m.activePairings[udid]
	if session == nil || session.ctx.Err() != nil {
		m.access.Unlock()
		return DeviceRecord{}, errNotBeingPaired.because(nil)
	}
	session.cancel()
	m.access.Unlock()
	<-session.done
	if session.record.UDID == "" {
		return DeviceRecord{}, errDeviceNotFound.because(nil)
	}
	return session.record, nil
}

func (m *Manager) Unpair(ctx context.Context, udid string) (DeviceRecord, error) {
	_, _ = m.CancelPair(udid)

	m.access.Lock()
	usbmux := m.usbmuxClient
	entry, ok := m.devices[udid]
	if !ok {
		m.access.Unlock()
		return DeviceRecord{}, errDeviceNotFound.because(nil)
	}
	if entry.isSelf && entry.remoteRecord == nil && !entry.lockdownPaired {
		m.access.Unlock()
		return DeviceRecord{}, errPairingRecordNotFound.because(nil)
	}
	entry.generation++
	entry.ddiCurrent = false
	entry.ddiManager = nil
	var events []wireEvent
	if !entry.isSelf {
		events = m.invalidateHoldersLocked(entry, errPairingRecordNotFound.because(nil))
		entry.propertiesBPlist = ""
		entry.lockdownBPlist = ""
		entry.remotePairingChecked = false
	}
	entry.remoteRecord = nil
	entry.lockdownPaired = false
	entry.networkAddrs = nil
	if !entry.isSelf {
		entry.authState = AuthUnauthenticated
	}
	entry.networkAdvertActive = len(entry.manualAddrs) > 0
	m.recomputeStateLocked(entry)
	rec := m.snapshotRecordLocked(entry)
	if !entry.isSelf && entry.usbDeviceID == 0 && len(entry.manualAddrs) == 0 {
		events = append(events, m.removeEntryLocked(entry, nil)...)
	} else {
		events = append(events, wireEvent{Event: "device_updated", Device: &rec})
	}
	m.broadcastLocked(events...)
	m.access.Unlock()

	removeErr := m.store.remove(udid)
	if usbmux != nil {
		delCtx, cancel := context.WithTimeout(ctx, 3*time.Second)
		_ = usbmux.DeletePairRecord(delCtx, udid)
		cancel()
	}
	if removeErr != nil {
		return rec, errPairingRecordRemovalFailed.because(removeErr)
	}
	return rec, nil
}

func (m *Manager) RunBeaconing(ctx context.Context, ready func() error, emit func(BeaconEvent)) error {
	var (
		beaconCtx context.Context
		cancel    context.CancelFunc
		done      chan struct{}
	)
	for {
		m.beaconAccess.Lock()
		if m.beaconDone != nil {
			prevDone := m.beaconDone
			if m.beaconCancel != nil {
				m.beaconCancel()
			}
			m.beaconAccess.Unlock()
			select {
			case <-prevDone:
				continue
			case <-ctx.Done():
				return ctx.Err()
			}
		}
		if err := ctx.Err(); err != nil {
			m.beaconAccess.Unlock()
			return err
		}
		beaconCtx, cancel = context.WithCancel(ctx)
		done = make(chan struct{})
		m.beaconCancel = cancel
		m.beaconDone = done
		m.beaconAccess.Unlock()
		break
	}
	defer func() {
		cancel()
		m.beaconAccess.Lock()
		if m.beaconDone == done {
			m.beaconCancel = nil
			m.beaconDone = nil
		}
		m.beaconAccess.Unlock()
		close(done)
	}()

	responder, err := pairing.NewResponder(pairing.ResponderOptions{
		HostName: m.hostName,
		Logger:   m.logger,
		OnPINWithDevice: func(pin, deviceName string) {
			emit(BeaconEvent{
				Event:         "show_pin",
				PIN:           pin,
				SendingDevice: deviceName,
			})
		},
	})
	if err != nil {
		return err
	}
	defer responder.Close()

	m.access.Lock()
	advertiser := m.advertiser
	m.access.Unlock()
	if advertiser != nil {
		if err := advertiser.StartAdvertising(responder.ServiceName(), pairing.ServiceType, responder.Port(), responder.TXTRecord()); err != nil {
			return E.Cause(err, "advertise pairable host")
		}
		defer advertiser.StopAdvertising()
	}

	if err := beaconCtx.Err(); err != nil {
		return err
	}
	if ready != nil {
		if err := ready(); err != nil {
			return err
		}
	}
	record, err := responder.Accept(beaconCtx)
	if err != nil {
		return err
	}
	if record.DeviceUDID == "" {
		return errPairingFailed.because(E.New("the device sent no UDID"))
	}
	if err := m.store.save(record.DeviceUDID, record); err != nil {
		return err
	}
	m.access.Lock()
	deviceRecord, summary := m.installPairedRecordLocked("", record.DeviceUDID, record)
	m.access.Unlock()
	emit(BeaconEvent{Event: "success", Device: &deviceRecord, Summary: &summary})
	return nil
}

func (m *Manager) StopBeaconing() {
	m.beaconAccess.Lock()
	if m.beaconCancel != nil {
		m.beaconCancel()
	}
	m.beaconAccess.Unlock()
}
