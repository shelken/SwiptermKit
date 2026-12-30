package device

import (
	"cmp"
	"context"
	"errors"
	"fmt"
	"maps"
	"net"
	"net/netip"
	"os"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/sagernet/sing/common"
	"github.com/sagernet/sing/common/bufio"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/sagernet/sing/common/logger"
	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/imagemounter"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/usbmuxd"

	"github.com/google/uuid"
	"golang.org/x/sys/unix"
)

const (
	clientName               = "Swipterm"
	remotePairingServiceType = "_remotepairing._tcp"
	manualPairingServiceType = "_remotepairing-manual-pairing._tcp"

	connectTimeout       = 20 * time.Second
	dialServiceTimeout   = 10 * time.Second
	perAddressDialLimit  = 8 * time.Second
	heartbeatTimeout     = 5 * time.Second
	remotePairingTimeout = 10 * time.Second
	lockdownQueryTimeout = 2 * time.Second
	ddiMountTimeout      = 90 * time.Second
)

type EventHandler interface {
	DevicesChanged()
	AwaitingUserConsent(udid string)
	PairingChallenge(udid string, lastAttemptIncorrect bool, throttleSeconds int)
}

type BonjourAdvertiser interface {
	StartAdvertising(name string, serviceType string, port uint16, txtRecord []byte) error
	StopAdvertising()
}

type BeaconEvent struct {
	Event         string
	PIN           string
	SendingDevice string
	Device        *DeviceRecord
	Summary       *Summary
	Message       string
}

type Options struct {
	StorageDirectory string
	HostName         string
	Logger           logger.ContextLogger
}

type deviceEntry struct {
	udid        string
	monotonicID uint64
	stateSeq    uint64
	rsdName     string
	rsdUUID     string
	generation  uint64

	name      string
	model     string
	osVersion string
	ecid      uint64

	isSelf bool

	usbDeviceID          uint64
	usbPasswordProtected *bool
	lockdownPaired       bool
	remotePairingChecked bool

	wireProtocolVersion  int64
	remoteRecord         *pairing.Record
	networkAddrs         []netip.AddrPort
	manualAddrs          []netip.AddrPort
	manualServiceKey     string
	isWirelesslyPairable bool
	networkAdvertActive  bool

	authState       string
	connectionState string
	rsdState        int
	activeTransport string

	device   *coredevice.Device
	tunnelIP string
	services map[string]ServiceRecord
	resetGen uint64

	propertiesBPlist string
	lockdownBPlist   string
	readingMetadata  bool

	holders    map[string]*usageAssertion
	connecting *connectAttempt
	quiesced   <-chan struct{}

	ddiDir          string
	ddiManifestMod  time.Time
	ddiManifestSize int64
	ddiCurrent      bool
	ddiManager      *imagemounter.Manager
	ddiPrepared     chan struct{}
}

type watcher struct {
	events []wireEvent
	wake   chan struct{}
}

type Manager struct {
	ctx      context.Context
	cancel   context.CancelFunc
	hostName string
	store    *recordStore
	logger   logger.ContextLogger

	access          sync.Mutex
	nextMonotonicID uint64
	nextRSDSession  uint64
	stateSeq        uint64
	devices         map[string]*deviceEntry
	byRSDName       map[string]*deviceEntry
	bonjour         map[string]BonjourService
	bonjourNotify   chan struct{}
	watchers        map[*watcher]struct{}
	holders         map[string]*deviceEntry
	activePairings  map[string]*pairingSession

	handler    EventHandler
	advertiser BonjourAdvertiser

	diskImageDir      string
	diskImageProvider func(ctx context.Context, productType string) (string, error)
	listeners         map[*net.UnixListener]struct{}

	selfDialer    selfDialer
	selfTransport string
	selfDiscovery *selfDiscovery
	usbmuxCancel  context.CancelFunc
	usbmuxClient  *usbmuxd.Client
	beaconAccess  sync.Mutex
	beaconCancel  context.CancelFunc
	beaconDone    chan struct{}

	notifyCh chan func()
	closed   bool
}

func NewManager(options Options) (*Manager, error) {
	hostName := cmp.Or(strings.TrimSpace(options.HostName), "Swipterm")
	log := cmp.Or(options.Logger, logger.NOP())
	store := newRecordStore(options.StorageDirectory)
	records, err := store.loadAll()
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	m := &Manager{
		ctx:            ctx,
		cancel:         cancel,
		hostName:       hostName,
		store:          store,
		logger:         log,
		devices:        make(map[string]*deviceEntry),
		byRSDName:      make(map[string]*deviceEntry),
		bonjour:        make(map[string]BonjourService),
		bonjourNotify:  make(chan struct{}),
		watchers:       make(map[*watcher]struct{}),
		holders:        make(map[string]*deviceEntry),
		activePairings: make(map[string]*pairingSession),
		listeners:      make(map[*net.UnixListener]struct{}),
		notifyCh:       make(chan func(), 256),
	}
	for udid, record := range records {
		entry := m.getOrCreateLocked(udid)
		entry.remoteRecord = record
		entry.name = cmp.Or(record.DeviceName, entry.name, udid)
		entry.model = cmp.Or(record.DeviceModel, entry.model)
		entry.authState = AuthAuthenticated
		m.recomputeStateLocked(entry)
	}
	go m.notifyLoop()
	return m, nil
}

func (m *Manager) notifyLoop() {
	for {
		select {
		case <-m.ctx.Done():
			return
		case fn := <-m.notifyCh:
			fn()
		}
	}
}

func (m *Manager) enqueueCallback(fn func()) {
	select {
	case m.notifyCh <- fn:
	case <-m.ctx.Done():
	default:
		go fn()
	}
}

func (m *Manager) SetHandler(handler EventHandler) {
	m.access.Lock()
	m.handler = handler
	m.access.Unlock()
}

func (m *Manager) SetBonjourAdvertiser(advertiser BonjourAdvertiser) {
	m.access.Lock()
	m.advertiser = advertiser
	m.access.Unlock()
}

func (m *Manager) ServeFD(listenerFD int32) error {
	file := os.NewFile(uintptr(listenerFD), "device.sock")
	listener, err := net.FileListener(file)
	_ = file.Close()
	if err != nil {
		return E.Cause(err, "open device.sock listener")
	}
	unixListener, ok := listener.(*net.UnixListener)
	if !ok {
		_ = listener.Close()
		return E.New("device.sock descriptor is not a unix listener")
	}
	unixListener.SetUnlinkOnClose(false)
	return m.Serve(unixListener)
}

func (m *Manager) Serve(listener *net.UnixListener) error {
	m.access.Lock()
	if m.closed {
		m.access.Unlock()
		_ = listener.Close()
		return net.ErrClosed
	}
	m.listeners[listener] = struct{}{}
	m.access.Unlock()
	go func() {
		defer func() {
			m.access.Lock()
			delete(m.listeners, listener)
			m.access.Unlock()
			_ = listener.Close()
		}()
		for {
			conn, err := listener.AcceptUnix()
			if err != nil {
				return
			}
			go m.serveConn(conn)
		}
	}()
	return nil
}

func (m *Manager) Close() {
	m.access.Lock()
	if m.closed {
		m.access.Unlock()
		return
	}
	m.closed = true
	m.selfDiscovery = nil
	if m.usbmuxCancel != nil {
		m.usbmuxCancel()
		m.usbmuxCancel = nil
	}
	for _, session := range m.activePairings {
		session.cancel()
	}
	clear(m.activePairings)
	listeners := slices.Collect(maps.Keys(m.listeners))
	clear(m.listeners)
	for _, entry := range m.devices {
		clear(entry.holders)
		m.dropTunnelLocked(entry)
	}
	clear(m.holders)
	m.access.Unlock()

	m.beaconAccess.Lock()
	if m.beaconCancel != nil {
		m.beaconCancel()
	}
	m.beaconAccess.Unlock()

	m.cancel()
	for _, listener := range listeners {
		_ = listener.Close()
	}
}

func (m *Manager) getOrCreateLocked(udid string) *deviceEntry {
	if existing, ok := m.devices[udid]; ok {
		return existing
	}
	m.nextMonotonicID++
	m.nextRSDSession++
	m.stateSeq++
	id := m.nextMonotonicID
	rsdName := fmt.Sprintf("coredevice-%d", m.nextRSDSession)
	rsdUUID := strings.ToUpper(uuid.NewString())
	entry := &deviceEntry{
		udid:            udid,
		ecid:            hardwareECID(udid),
		monotonicID:     id,
		stateSeq:        m.stateSeq,
		rsdName:         rsdName,
		rsdUUID:         rsdUUID,
		name:            udid,
		authState:       AuthUnauthenticated,
		connectionState: ConnectionUnavailable,
		rsdState:        RSDStateDisconnected,
		holders:         make(map[string]*usageAssertion),
	}
	m.devices[udid] = entry
	m.byRSDName[rsdName] = entry
	return entry
}

func (m *Manager) removeEntryLocked(entry *deviceEntry, err error) []wireEvent {
	events := m.invalidateHoldersLocked(entry, err)
	delete(m.devices, entry.udid)
	delete(m.byRSDName, entry.rsdName)
	return append(events, wireEvent{Event: "device_removed", UDID: entry.udid, RSDName: entry.rsdName})
}

func (m *Manager) generationMatchesLocked(udid string, expected uint64) bool {
	if m.closed {
		return false
	}
	entry, ok := m.devices[udid]
	return ok && entry.generation == expected
}

func (m *Manager) recomputeStateLocked(entry *deviceEntry) {
	m.stateSeq++
	entry.stateSeq = m.stateSeq
	if m.isPublishedLocked(entry) {
		entry.connectionState = ConnectionConnected
		entry.rsdState = RSDStateConnected
		return
	}
	entry.rsdState = RSDStateDisconnected
	if entry.isSelf || entry.usbDeviceID != 0 || len(entry.networkAddrs) > 0 || len(entry.manualAddrs) > 0 {
		entry.connectionState = ConnectionAvailable
	} else {
		entry.connectionState = ConnectionUnavailable
	}
}

func (m *Manager) updatedEventLocked(entry *deviceEntry) wireEvent {
	m.recomputeStateLocked(entry)
	record := m.snapshotRecordLocked(entry)
	return wireEvent{Event: "device_updated", Device: &record}
}

func (m *Manager) snapshotRecordLocked(entry *deviceEntry) DeviceRecord {
	attachedPhysically := entry.usbDeviceID != 0 || entry.isSelf
	var wirelessConn int64
	if entry.networkAdvertActive || len(entry.networkAddrs) > 0 || len(entry.manualAddrs) > 0 {
		wirelessConn = 1
	}
	rec := DeviceRecord{
		UDID:                 entry.udid,
		Name:                 cmp.Or(entry.name, entry.model, entry.udid),
		Model:                entry.model,
		ECID:                 entry.ecid,
		MonotonicID:          entry.monotonicID,
		StateSeq:             entry.stateSeq,
		ConnectionState:      entry.connectionState,
		AttachedPhysically:   attachedPhysically,
		NetworkAdvertActive:  entry.networkAdvertActive,
		WirelessConnectivity: wirelessConn,
		AuthState:            entry.authState,
		IsWirelesslyPairable: entry.isWirelesslyPairable && entry.authState != AuthAuthenticated,
		RSDName:              entry.rsdName,
		RSDUUID:              entry.rsdUUID,
		RSDState:             entry.rsdState,
		PropertiesBPlistB64:  entry.propertiesBPlist,
		LockdownBPlistB64:    entry.lockdownBPlist,
		WireProtocolVersion:  entry.wireProtocolVersion,
	}
	if entry.connectionState == ConnectionConnected {
		if entry.activeTransport != "" {
			rec.TransportProtocol = "tcp"
		}
		rec.TunnelIP = entry.tunnelIP
		rec.Services = maps.Clone(entry.services)
	}
	return rec
}

func hasDDIServices(entry *deviceEntry) bool {
	for _, service := range entry.services {
		if slices.Contains(service.Features, "com.apple.coredevice.feature.capturesysdiagnose") {
			return true
		}
	}
	return false
}

func (m *Manager) snapshotSummaryLocked(entry *deviceEntry) Summary {
	transport := entry.activeTransport
	if transport == "" {
		switch {
		case entry.isSelf:
			transport = m.selfTransport
		case entry.usbDeviceID != 0:
			transport = TransportUSB
		case entry.networkAdvertActive || len(entry.networkAddrs) > 0 || len(entry.manualAddrs) > 0:
			transport = TransportNetwork
		}
	}
	return Summary{
		UDID:                 entry.udid,
		Name:                 cmp.Or(entry.name, entry.model, entry.udid),
		Model:                entry.model,
		OSVersion:            entry.osVersion,
		ConnectionState:      entry.connectionState,
		AuthState:            entry.authState,
		Transport:            transport,
		IsSelf:               entry.isSelf,
		HasPairingRecord:     entry.remoteRecord != nil,
		DDIServicesAvailable: entry.connectionState == ConnectionConnected && hasDDIServices(entry),
		IsWired:              entry.usbDeviceID != 0,
		IsWireless:           entry.networkAdvertActive || len(entry.networkAddrs) > 0 || len(entry.manualAddrs) > 0,
		IsWirelesslyPairable: entry.isWirelesslyPairable && entry.authState != AuthAuthenticated,
		RSDName:              entry.rsdName,
	}
}

func (m *Manager) broadcastLocked(events ...wireEvent) {
	if len(events) == 0 {
		return
	}
	for _, ev := range events {
		for w := range m.watchers {
			w.events = append(w.events, ev)
			select {
			case w.wake <- struct{}{}:
			default:
			}
		}
	}
	handler := m.handler
	if handler == nil {
		return
	}
	devicesChanged := false
	for _, ev := range events {
		switch ev.Event {
		case "device_found", "device_updated", "device_removed":
			devicesChanged = true
		case "awaiting_user_consent":
			udid := ev.UDID
			m.enqueueCallback(func() { handler.AwaitingUserConsent(udid) })
		case "pairing_challenge":
			udid := ev.UDID
			incorrect := ev.LastAttemptIncorrect != nil && *ev.LastAttemptIncorrect
			throttle := 0
			if ev.ThrottleSeconds != nil {
				throttle = *ev.ThrottleSeconds
			}
			m.enqueueCallback(func() { handler.PairingChallenge(udid, incorrect, throttle) })
		}
	}
	if devicesChanged {
		m.enqueueCallback(func() { handler.DevicesChanged() })
	}
}

func (m *Manager) subscribeWire() ([]DeviceRecord, *watcher) {
	m.access.Lock()
	defer m.access.Unlock()
	w := &watcher{wake: make(chan struct{}, 1)}
	m.watchers[w] = struct{}{}
	m.discoverSelfLocked()
	return m.sortedDeviceRecordsLocked(), w
}

func (m *Manager) unsubscribeWire(w *watcher) {
	m.access.Lock()
	delete(m.watchers, w)
	m.access.Unlock()
}

func (m *Manager) takeEvents(w *watcher) []wireEvent {
	m.access.Lock()
	defer m.access.Unlock()
	events := w.events
	w.events = nil
	return events
}

func (m *Manager) sortedEntriesLocked() []*deviceEntry {
	entries := slices.Collect(maps.Values(m.devices))
	slices.SortFunc(entries, func(a, b *deviceEntry) int {
		return cmp.Compare(a.monotonicID, b.monotonicID)
	})
	return entries
}

func (m *Manager) sortedDeviceRecordsLocked() []DeviceRecord {
	return common.Map(m.sortedEntriesLocked(), m.snapshotRecordLocked)
}

func (m *Manager) DeviceRecords() []DeviceRecord {
	m.access.Lock()
	defer m.access.Unlock()
	return m.sortedDeviceRecordsLocked()
}

func (m *Manager) Summaries() []Summary {
	m.access.Lock()
	defer m.access.Unlock()
	return common.Map(m.sortedEntriesLocked(), m.snapshotSummaryLocked)
}

func (m *Manager) GetDeviceRecord(rsdName, udid string) (DeviceRecord, bool) {
	m.access.Lock()
	defer m.access.Unlock()
	entry := m.lookupLocked(rsdName, udid)
	if entry == nil {
		return DeviceRecord{}, false
	}
	return m.snapshotRecordLocked(entry), true
}

func (m *Manager) lookupLocked(rsdName, udid string) *deviceEntry {
	if rsdName != "" {
		entry, ok := m.byRSDName[rsdName]
		if !ok || (udid != "" && entry.udid != udid) {
			return nil
		}
		return entry
	}
	if udid != "" {
		return m.devices[udid]
	}
	return nil
}

func (m *Manager) Heartbeat(ctx context.Context, rsdName, udid string) bool {
	m.access.Lock()
	entry := m.lookupLocked(rsdName, udid)
	if entry == nil || entry.device == nil || entry.device.Closed() {
		m.access.Unlock()
		return false
	}
	dev := entry.device
	m.access.Unlock()

	pingCtx, cancel := context.WithTimeout(ctx, heartbeatTimeout)
	defer cancel()
	return dev.Ping(pingCtx) == nil && pingCtx.Err() == nil
}

func (m *Manager) ConnectServiceFD(ctx context.Context, rsdName, udid, service string) (int, error) {
	if service == "" || rsdName == "" {
		return -1, errInvalidInput.because(nil)
	}
	m.access.Lock()
	entry := m.lookupLocked(rsdName, udid)
	if entry == nil || entry.connectionState == ConnectionUnavailable {
		m.access.Unlock()
		return -1, errDeviceNotFound.because(nil)
	}
	dev := entry.device
	m.access.Unlock()
	if dev == nil || dev.Closed() {
		return -1, errTunnel.because(nil)
	}
	if !dev.HasService(service) {
		return -1, errConnectionFailed.withErrno(unix.ESRCH, E.Extend(coredevice.ErrServiceNotFound, service))
	}
	dialCtx, cancel := context.WithTimeout(ctx, dialServiceTimeout)
	defer cancel()
	serviceConn, err := dev.DialService(dialCtx, service)
	if err != nil {
		if errors.Is(err, coredevice.ErrServiceNotFound) {
			return -1, errConnectionFailed.withErrno(unix.ESRCH, err)
		}
		return -1, errConnectionFailed.withErrno(unix.ECONNREFUSED, err)
	}
	if tcpConn, ok := serviceConn.(*net.TCPConn); ok {
		fd, dupErr := dupTCPFD(tcpConn)
		_ = tcpConn.Close()
		if dupErr != nil {
			return -1, errConnectionFailed.withErrno(unix.EIO, dupErr)
		}
		_ = unix.SetNonblock(fd, false)
		return fd, nil
	}
	clientFD, serverConn, err := openLoopbackPair()
	if err != nil {
		_ = serviceConn.Close()
		return -1, errConnectionFailed.withErrno(unix.EIO, err)
	}
	go relayTCPService(m.ctx, serverConn, serviceConn)
	return clientFD, nil
}

func dupTCPFD(tcpConn *net.TCPConn) (int, error) {
	raw, err := tcpConn.SyscallConn()
	if err != nil {
		return -1, err
	}
	fd := -1
	var dupErr error
	if err := raw.Control(func(descriptor uintptr) {
		fd, dupErr = unix.FcntlInt(descriptor, unix.F_DUPFD_CLOEXEC, 0)
	}); err != nil {
		return -1, err
	}
	if dupErr != nil {
		return -1, dupErr
	}
	return fd, nil
}

func openLoopbackPair() (int, *net.TCPConn, error) {
	listener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return -1, nil, err
	}
	defer listener.Close()

	type acceptResult struct {
		conn *net.TCPConn
		err  error
	}
	addr := listener.Addr().(*net.TCPAddr)
	clientConn, err := net.DialTCP("tcp4", nil, addr)
	if err != nil {
		return -1, nil, err
	}
	clientAddr := clientConn.LocalAddr().String()
	acceptCh := make(chan acceptResult, 1)
	go func() {
		for {
			conn, err := listener.AcceptTCP()
			if err != nil {
				acceptCh <- acceptResult{err: err}
				return
			}
			if conn.RemoteAddr().String() != clientAddr {
				_ = conn.Close()
				continue
			}
			acceptCh <- acceptResult{conn: conn}
			return
		}
	}()
	accepted := <-acceptCh
	if accepted.err != nil {
		_ = clientConn.Close()
		return -1, nil, accepted.err
	}
	fd, err := dupTCPFD(clientConn)
	_ = clientConn.Close()
	if err != nil {
		_ = accepted.conn.Close()
		return -1, nil, err
	}
	_ = unix.SetNonblock(fd, false)
	return fd, accepted.conn, nil
}

func relayTCPService(ctx context.Context, local *net.TCPConn, service net.Conn) {
	defer local.Close()
	defer service.Close()
	_ = bufio.CopyConn(ctx, local, service)
}
