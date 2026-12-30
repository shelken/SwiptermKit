package device

import (
	"context"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"errors"
	"io"
	"net"
	"strings"
	"time"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice"

	"github.com/google/uuid"
	"golang.org/x/sys/unix"
	"howett.net/plist"
)

const (
	maxFrameSize                 = 16 << 20
	remoteXPCVersionFlags uint64 = 0x0100000000000006
)

const (
	ConnectionUnavailable = "unavailable"
	ConnectionAvailable   = "available"
	ConnectionConnected   = "connected"

	AuthUnauthenticated         = "unauthenticated"
	AuthAuthenticated           = "authenticated"
	AuthManualPairingInProgress = "manual_pairing_in_progress"

	TransportRemoted = "remoted"
	TransportProxy   = "proxy"
	TransportUSB     = "usb"
	TransportNetwork = "network"

	RSDStateAttached     = 1
	RSDStateConnected    = 2
	RSDStateDisconnected = 3
)

type ServiceRecord struct {
	Port              uint16   `json:"port"`
	Version           int64    `json:"version"`
	Features          []string `json:"features"`
	UsesRemoteXPC     *bool    `json:"uses_remote_xpc,omitempty"`
	EncryptSocketData *bool    `json:"encrypt_socket_data,omitempty"`
	PropertiesBPlist  string   `json:"properties_bplist"`
}

type DeviceRecord struct {
	UDID                 string                   `json:"udid"`
	Name                 string                   `json:"name"`
	Model                string                   `json:"model,omitempty"`
	ECID                 uint64                   `json:"ecid,omitempty"`
	MonotonicID          uint64                   `json:"monotonic_id"`
	StateSeq             uint64                   `json:"state_seq"`
	ConnectionState      string                   `json:"connection_state"`
	AttachedPhysically   bool                     `json:"attached_physically"`
	NetworkAdvertActive  bool                     `json:"network_advert_active"`
	WirelessConnectivity int64                    `json:"wireless_connectivity,omitempty"`
	AuthState            string                   `json:"auth_state"`
	IsWirelesslyPairable bool                     `json:"is_wirelessly_pairable"`
	TransportProtocol    string                   `json:"transport_protocol,omitempty"`
	RSDName              string                   `json:"rsd_name"`
	RSDUUID              string                   `json:"rsd_uuid"`
	TunnelIP             string                   `json:"tunnel_ip,omitempty"`
	RSDState             int                      `json:"rsd_state"`
	PropertiesBPlistB64  string                   `json:"properties_bplist_b64,omitempty"`
	LockdownBPlistB64    string                   `json:"lockdown_bplist_b64,omitempty"`
	WireProtocolVersion  int64                    `json:"wire_protocol_version,omitempty"`
	Services             map[string]ServiceRecord `json:"services,omitzero"`
}

type Summary struct {
	UDID                 string
	Name                 string
	Model                string
	OSVersion            string
	ConnectionState      string
	AuthState            string
	Transport            string
	IsSelf               bool
	HasPairingRecord     bool
	DDIServicesAvailable bool
	IsWired              bool
	IsWireless           bool
	IsWirelesslyPairable bool
	RSDName              string
}

type wireRequest struct {
	Op                    string `json:"op"`
	UDID                  string `json:"udid,omitempty"`
	RSDName               string `json:"rsd_name,omitempty"`
	Service               string `json:"service,omitempty"`
	BoundToConnection     bool   `json:"bound_to_connection,omitempty"`
	Flags                 *int64 `json:"flags,omitempty"`
	AssertionID           string `json:"assertion_id,omitempty"`
	RequireNonInteractive bool   `json:"require_non_interactive,omitempty"`
	PIN                   string `json:"pin,omitempty"`
	CurrentOnly           bool   `json:"current_only,omitempty"`
}

type wireReply struct {
	OK          bool            `json:"ok"`
	Error       string          `json:"error,omitempty"`
	ErrorCode   int             `json:"error_code,omitempty"`
	Errno       int             `json:"errno,omitempty"`
	Code        int             `json:"code,omitempty"`
	Message     string          `json:"message,omitempty"`
	Underlying  string          `json:"underlying,omitempty"`
	Devices     *[]DeviceRecord `json:"devices,omitempty"`
	Device      *DeviceRecord   `json:"device,omitempty"`
	AssertionID string          `json:"assertion_id,omitempty"`
	Alive       *bool           `json:"alive,omitempty"`
}

type wireEvent struct {
	Event                string        `json:"event"`
	Device               *DeviceRecord `json:"device,omitempty"`
	UDID                 string        `json:"udid,omitempty"`
	RSDName              string        `json:"rsd_name,omitempty"`
	LastAttemptIncorrect *bool         `json:"last_attempt_incorrect,omitempty"`
	ThrottleSeconds      *int          `json:"throttle_seconds,omitempty"`
	AssertionIDs         []string      `json:"assertion_ids,omitempty"`
	ErrorCode            int           `json:"error_code,omitempty"`
	Code                 int           `json:"code,omitempty"`
	Message              string        `json:"message,omitempty"`
	Underlying           string        `json:"underlying,omitempty"`
	PIN                  string        `json:"pin,omitempty"`
	SendingDevice        string        `json:"sending_device,omitempty"`
}

func readFrame(r io.Reader) ([]byte, error) {
	var header [4]byte
	if _, err := io.ReadFull(r, header[:]); err != nil {
		return nil, err
	}
	length := binary.BigEndian.Uint32(header[:])
	if length == 0 || length > maxFrameSize {
		return nil, E.New("device.sock: invalid frame length ", length)
	}
	payload := make([]byte, length)
	if _, err := io.ReadFull(r, payload); err != nil {
		return nil, err
	}
	return payload, nil
}

func encodeFrame(v any) ([]byte, error) {
	payload, err := json.Marshal(v)
	if err != nil {
		return nil, err
	}
	if len(payload) == 0 || len(payload) > maxFrameSize {
		return nil, E.New("device.sock: reply exceeds max frame size")
	}
	frame := make([]byte, 4+len(payload))
	binary.BigEndian.PutUint32(frame[:4], uint32(len(payload)))
	copy(frame[4:], payload)
	return frame, nil
}

func writeFrame(w io.Writer, v any) error {
	frame, err := encodeFrame(v)
	if err != nil {
		return err
	}
	_, err = w.Write(frame)
	return err
}

func writeFrameWithFD(conn *net.UnixConn, v any, fd int) error {
	frame, err := encodeFrame(v)
	if err != nil {
		return err
	}
	oob := unix.UnixRights(fd)
	n, oobn, err := conn.WriteMsgUnix(frame, oob, nil)
	if err != nil {
		return err
	}
	if oobn != len(oob) {
		return E.New("device.sock: short SCM_RIGHTS write")
	}
	for n < len(frame) {
		written, err := conn.Write(frame[n:])
		if err != nil {
			return err
		}
		n += written
	}
	return nil
}

func encodeBPlist(value any) string {
	data, err := plist.Marshal(value, plist.BinaryFormat)
	if err != nil {
		return ""
	}
	return base64.StdEncoding.EncodeToString(data)
}

func serviceRecord(detail coredevice.ServiceDetail) ServiceRecord {
	properties := plistDictionary(detail.Properties)
	delete(properties, "Port")
	if _, ok := properties["ServiceVersion"].(uint64); ok {
		properties["ServiceVersion"] = detail.ServiceVersion
	}
	if detail.Features == nil {
		detail.Features = []string{}
	}
	return ServiceRecord{
		Port:              detail.Port,
		Version:           detail.ServiceVersion,
		Features:          detail.Features,
		UsesRemoteXPC:     detail.UsesRemoteXPC,
		EncryptSocketData: detail.EncryptSocketData,
		PropertiesBPlist:  encodeBPlist(properties),
	}
}

func deviceProperties(udid string, properties map[string]any) map[string]any {
	clean := plistDictionary(properties)
	if _, ok := clean["RemoteXPCVersionFlags"]; !ok {
		clean["RemoteXPCVersionFlags"] = remoteXPCVersionFlags
	}
	if _, ok := clean["IsVirtualDevice"]; !ok {
		clean["IsVirtualDevice"] = coredevice.IsGuest(udid)
	}
	if udid != "" {
		if _, ok := clean["UniqueDeviceID"]; !ok {
			clean["UniqueDeviceID"] = udid
		}
	}
	return clean
}

func plistDictionary(properties map[string]any) map[string]any {
	clean := make(map[string]any, len(properties))
	for key, value := range properties {
		if sanitized, ok := sanitizePlistValue(value); ok {
			clean[key] = sanitized
		}
	}
	return clean
}

func sanitizePlistValue(value any) (any, bool) {
	switch value := value.(type) {
	case nil:
		return nil, false
	case bool, int64, uint64, float64, string, []string, []byte, time.Time:
		return value, true
	case int:
		return int64(value), true
	case uint:
		return uint64(value), true
	case uuid.UUID:
		return strings.ToUpper(value.String()), true
	case map[string]any:
		return plistDictionary(value), true
	case []any:
		out := make([]any, 0, len(value))
		for _, item := range value {
			if sanitized, ok := sanitizePlistValue(item); ok {
				out = append(out, sanitized)
			}
		}
		return out, true
	default:
		return nil, false
	}
}

func (m *Manager) serveConn(conn *net.UnixConn) {
	defer conn.Close()
	var bound []string
	defer func() {
		for _, id := range bound {
			m.ReleaseAssertion(id)
		}
	}()
	for {
		payload, err := readFrame(conn)
		if err != nil {
			return
		}
		var req wireRequest
		if err := json.Unmarshal(payload, &req); err != nil {
			_ = writeFrame(conn, errorReply(errInvalidInput.because(err)))
			return
		}
		switch req.Op {
		case "watch_devices":
			m.serveWatchDevices(conn, req.CurrentOnly)
			return
		case "start_beaconing":
			m.serveStartBeaconing(conn)
			return
		case "connect_service":
			reqCtx, stopWatch := watchConnClose(m.ctx, conn)
			m.serveConnectService(reqCtx, conn, req)
			stopWatch()
		default:
			var reply wireReply
			if isBlockingOp(req.Op) {
				reqCtx, stopWatch := watchConnClose(m.ctx, conn)
				reply = m.handleOneShot(reqCtx, req)
				stopWatch()
			} else {
				reply = m.handleOneShot(m.ctx, req)
			}
			if req.BoundToConnection && reply.AssertionID != "" {
				bound = append(bound, reply.AssertionID)
			}
			if err := writeFrame(conn, reply); err != nil {
				m.ReleaseAssertion(reply.AssertionID)
				return
			}
		}
	}
}

func isBlockingOp(op string) bool {
	switch op {
	case "acquire_assertion", "heartbeat", "pair", "unpair", "populate_metadata":
		return true
	default:
		return false
	}
}

func watchConnClose(parent context.Context, conn *net.UnixConn) (context.Context, func()) {
	ctx, cancel := context.WithCancel(parent)
	raw, err := conn.SyscallConn()
	if err != nil {
		return ctx, cancel
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		var b [1]byte
		_ = raw.Read(func(fd uintptr) bool {
			n, _, recvErr := unix.Recvfrom(int(fd), b[:], unix.MSG_PEEK|unix.MSG_DONTWAIT)
			if recvErr == unix.EAGAIN || recvErr == unix.EWOULDBLOCK {
				return false
			}
			if recvErr != nil || n == 0 {
				cancel()
			}
			return true
		})
	}()
	return ctx, func() {
		_ = conn.SetReadDeadline(time.Now())
		<-done
		_ = conn.SetReadDeadline(time.Time{})
		cancel()
	}
}

func (m *Manager) handleOneShot(ctx context.Context, req wireRequest) wireReply {
	switch req.Op {
	case "list_devices":
		devices := m.DeviceRecords()
		if devices == nil {
			devices = []DeviceRecord{}
		}
		return wireReply{OK: true, Devices: &devices}
	case "get_device":
		record, ok := m.GetDeviceRecord(req.RSDName, req.UDID)
		if !ok {
			return errorReply(errDeviceNotFound.because(nil))
		}
		return wireReply{OK: true, Device: &record}
	case "acquire_assertion":
		assertionID, record, err := m.AcquireAssertion(ctx, req.UDID, req.Flags)
		if err != nil {
			return errorReply(err)
		}
		return wireReply{OK: true, AssertionID: assertionID, Device: &record}
	case "release_assertion":
		m.ReleaseAssertion(req.AssertionID)
		return wireReply{OK: true}
	case "heartbeat":
		alive := m.Heartbeat(ctx, req.RSDName, req.UDID)
		return wireReply{OK: true, Alive: &alive}
	case "pair":
		return deviceReply(m.Pair(ctx, req.UDID, req.RequireNonInteractive))
	case "attempt_pin":
		if err := m.AttemptPIN(req.UDID, req.PIN); err != nil {
			return errorReply(err)
		}
		return wireReply{OK: true}
	case "cancel_pair":
		return deviceReply(m.CancelPair(req.UDID))
	case "unpair":
		return deviceReply(m.Unpair(ctx, req.UDID))
	case "populate_metadata":
		return deviceReply(m.PopulateMetadata(ctx, req.UDID))
	default:
		return errorReply(errInvalidInput.because(E.New("unknown op: ", req.Op)))
	}
}

func deviceReply(record DeviceRecord, err error) wireReply {
	if err != nil {
		return errorReply(err)
	}
	return wireReply{OK: true, Device: &record}
}

func (m *Manager) serveConnectService(ctx context.Context, conn *net.UnixConn, req wireRequest) {
	fd, err := m.ConnectServiceFD(ctx, req.RSDName, req.UDID, req.Service)
	if err != nil {
		_ = writeFrame(conn, errorReply(err))
		return
	}
	err = writeFrameWithFD(conn, wireReply{OK: true}, fd)
	_ = unix.Close(fd)
	if err != nil {
		m.logger.Debug("device.sock: send service fd failed: ", err)
	}
}

func (m *Manager) serveWatchDevices(conn *net.UnixConn, currentOnly bool) {
	initial, w := m.subscribeWire()
	defer m.unsubscribeWire(w)
	for i := range initial {
		record := initial[i]
		if err := writeFrame(conn, wireEvent{Event: "device_found", Device: &record}); err != nil {
			return
		}
	}
	if err := writeFrame(conn, wireEvent{Event: "all_listed"}); err != nil {
		return
	}
	if currentOnly {
		return
	}
	disconnected := make(chan struct{})
	go func() {
		defer close(disconnected)
		var scratch [1]byte
		for {
			if _, err := conn.Read(scratch[:]); err != nil {
				return
			}
		}
	}()
	for {
		select {
		case <-m.ctx.Done():
			return
		case <-disconnected:
			return
		case <-w.wake:
			for _, ev := range m.takeEvents(w) {
				if err := writeFrame(conn, ev); err != nil {
					return
				}
			}
		}
	}
}

func (m *Manager) serveStartBeaconing(conn *net.UnixConn) {
	ctx, cancel := context.WithCancel(m.ctx)
	defer cancel()
	go func() {
		var scratch [1]byte
		for {
			if _, err := conn.Read(scratch[:]); err != nil {
				cancel()
				return
			}
		}
	}()
	started := false
	err := m.RunBeaconing(ctx, func() error {
		if err := writeFrame(conn, wireReply{OK: true}); err != nil {
			cancel()
			return err
		}
		started = true
		return nil
	}, func(ev BeaconEvent) {
		we := wireEvent{
			Event:         ev.Event,
			Device:        ev.Device,
			PIN:           ev.PIN,
			SendingDevice: ev.SendingDevice,
			Message:       ev.Message,
		}
		if writeErr := writeFrame(conn, we); writeErr != nil {
			cancel()
		}
	})
	if err == nil || ctx.Err() != nil {
		return
	}
	if !started {
		_ = writeFrame(conn, errorReply(errPairingFailed.because(err)))
	} else if errors.Is(err, context.Canceled) {
		_ = writeFrame(conn, wireEvent{Event: "empty"})
	} else {
		described, underlying := describeError(errPairingFailed.because(err))
		_ = writeFrame(conn, wireEvent{Event: "failure", ErrorCode: described.code, Code: described.code, Message: described.message, Underlying: underlying})
	}
}

func errorReply(err error) wireReply {
	described, underlying := describeError(err)
	return wireReply{
		Error:      described.message,
		ErrorCode:  described.code,
		Errno:      int(described.errno),
		Code:       described.code,
		Message:    described.message,
		Underlying: underlying,
	}
}
