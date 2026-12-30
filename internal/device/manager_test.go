package device_test

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"io"
	"net"
	"net/netip"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/swipt-automation/SwiptermKit/internal/device"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/proxy"

	"github.com/google/uuid"
	"golang.org/x/sys/unix"
	"howett.net/plist"
)

func startTestServer(t *testing.T, storageDir string) (*device.Manager, string) {
	t.Helper()
	mgr, err := device.NewManager(device.Options{
		StorageDirectory: storageDir,
		HostName:         "TestHost",
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	t.Cleanup(mgr.Close)

	sockDir, err := os.MkdirTemp("", "devsock-*")
	if err != nil {
		t.Fatalf("MkdirTemp: %v", err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(sockDir) })
	sockPath := filepath.Join(sockDir, "device.sock")

	listener, err := net.ListenUnix("unix", &net.UnixAddr{Name: sockPath, Net: "unix"})
	if err != nil {
		t.Fatalf("ListenUnix: %v", err)
	}
	if err := mgr.Serve(listener); err != nil {
		t.Fatalf("Serve: %v", err)
	}
	return mgr, sockPath
}

func dialDeviceSock(t *testing.T, sockPath string) *net.UnixConn {
	t.Helper()
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: sockPath, Net: "unix"})
	if err != nil {
		t.Fatalf("DialUnix: %v", err)
	}
	t.Cleanup(func() { _ = conn.Close() })
	return conn
}

func sendJSON(t *testing.T, conn *net.UnixConn, payload any) {
	t.Helper()
	data, err := json.Marshal(payload)
	if err != nil {
		t.Fatalf("marshal: %v", err)
	}
	var hdr [4]byte
	binary.BigEndian.PutUint32(hdr[:], uint32(len(data)))
	if _, err := conn.Write(append(hdr[:], data...)); err != nil {
		t.Fatalf("write frame: %v", err)
	}
}

func recvJSON(t *testing.T, conn *net.UnixConn) map[string]any {
	t.Helper()
	_ = conn.SetReadDeadline(time.Now().Add(5 * time.Second))
	var hdr [4]byte
	if _, err := io.ReadFull(conn, hdr[:]); err != nil {
		t.Fatalf("read header: %v", err)
	}
	n := binary.BigEndian.Uint32(hdr[:])
	buf := make([]byte, n)
	if _, err := io.ReadFull(conn, buf); err != nil {
		t.Fatalf("read payload: %v", err)
	}
	var msg map[string]any
	if err := json.Unmarshal(buf, &msg); err != nil {
		t.Fatalf("unmarshal: %v", err)
	}
	return msg
}

func recvJSONWithFD(t *testing.T, conn *net.UnixConn) (map[string]any, int) {
	t.Helper()
	_ = conn.SetReadDeadline(time.Now().Add(5 * time.Second))
	buf := make([]byte, 4096)
	oob := make([]byte, unix.CmsgSpace(4))
	n, oobn, _, _, err := conn.ReadMsgUnix(buf, oob)
	if err != nil {
		t.Fatalf("ReadMsgUnix: %v", err)
	}
	if n < 4 {
		t.Fatalf("short frame: %d", n)
	}
	frameLen := int(binary.BigEndian.Uint32(buf[:4]))
	payload := append([]byte(nil), buf[4:n]...)
	if len(payload) < frameLen {
		rest := make([]byte, frameLen-len(payload))
		if _, err := io.ReadFull(conn, rest); err != nil {
			t.Fatalf("read remaining frame: %v", err)
		}
		payload = append(payload, rest...)
	}
	var msg map[string]any
	if err := json.Unmarshal(payload[:frameLen], &msg); err != nil {
		t.Fatalf("unmarshal: %v", err)
	}
	msgs, err := unix.ParseSocketControlMessage(oob[:oobn])
	if err != nil {
		t.Fatalf("ParseSocketControlMessage: %v", err)
	}
	for _, sc := range msgs {
		fds, err := unix.ParseUnixRights(&sc)
		if err == nil && len(fds) > 0 {
			return msg, fds[0]
		}
	}
	t.Fatalf("no SCM_RIGHTS fd received (reply=%v)", msg)
	return nil, -1
}

func TestWireProtocolListWatchAndManualPairing(t *testing.T) {
	storageDir := t.TempDir()
	mgr, sockPath := startTestServer(t, storageDir)

	watchConn := dialDeviceSock(t, sockPath)
	sendJSON(t, watchConn, map[string]any{"op": "watch_devices", "current_only": false})
	ev := recvJSON(t, watchConn)
	if ev["event"] != "all_listed" {
		t.Fatalf("expected all_listed, got %v", ev)
	}

	mgr.UpdateBonjourService(device.BonjourService{
		ServiceName: "pair-svc-1",
		ServiceType: "_remotepairing-manual-pairing._tcp",
		Identifier:  "AAAABBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF",
		Name:        "Test iPhone",
		Model:       "iPhone16,1",
		Port:        49152,
		Addresses:   []string{"192.0.2.10"},
	})

	foundEv := recvJSON(t, watchConn)
	if foundEv["event"] != "device_found" {
		t.Fatalf("expected device_found, got %v", foundEv)
	}
	devMap := foundEv["device"].(map[string]any)
	rsdName := devMap["rsd_name"].(string)
	udid := devMap["udid"].(string)
	if udid != "AAAABBBB-CCCC-DDDD-EEEE-FFFFFFFFFFFF" || devMap["auth_state"] != "unauthenticated" || devMap["is_wirelessly_pairable"] != true {
		t.Fatalf("unexpected device_found payload: %v", devMap)
	}
	if int(devMap["rsd_state"].(float64)) != device.RSDStateDisconnected {
		t.Fatalf("expected unconnected device rsd_state=%d, got %v", device.RSDStateDisconnected, devMap["rsd_state"])
	}
	if uint64(devMap["state_seq"].(float64)) == 0 {
		t.Fatalf("expected positive state_seq, got %v", devMap["state_seq"])
	}

	rpcConn := dialDeviceSock(t, sockPath)
	sendJSON(t, rpcConn, map[string]any{"op": "list_devices"})
	listReply := recvJSON(t, rpcConn)
	if listReply["ok"] != true {
		t.Fatalf("list_devices failed: %v", listReply)
	}
	if len(listReply["devices"].([]any)) != 1 {
		t.Fatalf("expected 1 device, got %v", listReply["devices"])
	}

	sendJSON(t, rpcConn, map[string]any{"op": "get_device", "rsd_name": rsdName})
	getReply := recvJSON(t, rpcConn)
	if getReply["ok"] != true || getReply["device"].(map[string]any)["udid"] != udid {
		t.Fatalf("get_device mismatch: %v", getReply)
	}

	sendJSON(t, rpcConn, map[string]any{"op": "heartbeat", "rsd_name": rsdName})
	hbReply := recvJSON(t, rpcConn)
	if hbReply["ok"] != true || hbReply["alive"] != false {
		t.Fatalf("expected heartbeat alive=false, got %v", hbReply)
	}

	mgr.RemoveBonjourService("_remotepairing-manual-pairing._tcp", "pair-svc-1")
	removedEv := recvJSON(t, watchConn)
	if removedEv["event"] != "device_removed" || removedEv["udid"] != udid || removedEv["rsd_name"] != rsdName {
		t.Fatalf("unexpected device_removed event: %v", removedEv)
	}
}

func TestWireProtocolBeaconingAndPIN(t *testing.T) {
	storageDir := t.TempDir()
	mgr, sockPath := startTestServer(t, storageDir)

	advertised := make(chan struct {
		name        string
		serviceType string
		port        uint16
		txt         []byte
	}, 1)
	stopped := make(chan struct{}, 1)
	mgr.SetBonjourAdvertiser(&testAdvertiser{
		onStart: func(name, serviceType string, port uint16, txt []byte) error {
			advertised <- struct {
				name        string
				serviceType string
				port        uint16
				txt         []byte
			}{name, serviceType, port, txt}
			return nil
		},
		onStop: func() {
			stopped <- struct{}{}
		},
	})

	beaconConn := dialDeviceSock(t, sockPath)
	sendJSON(t, beaconConn, map[string]any{"op": "start_beaconing"})
	if reply := recvJSON(t, beaconConn); reply["ok"] != true {
		t.Fatalf("start_beaconing failed: %v", reply)
	}

	select {
	case adv := <-advertised:
		if adv.serviceType != pairing.ServiceType || adv.port == 0 || len(adv.txt) == 0 {
			t.Fatalf("unexpected beacon advertisement: %+v", adv)
		}
		pinCh := make(chan string, 1)
		doneClient := make(chan error, 1)
		go func() {
			conn, err := net.DialTimeout("tcp", net.JoinHostPort("127.0.0.1", strconv.Itoa(int(adv.port))), 3*time.Second)
			if err != nil {
				doneClient <- err
				return
			}
			_, err = pairing.Setup(context.Background(), conn, pairing.SetupOptions{
				HostName: "MockiPhone",
				RequestPIN: func(ctx context.Context) (string, error) {
					select {
					case pin := <-pinCh:
						return pin, nil
					case <-ctx.Done():
						return "", ctx.Err()
					}
				},
			})
			doneClient <- err
		}()

		ev := recvJSON(t, beaconConn)
		if ev["event"] != "show_pin" {
			t.Fatalf("expected show_pin, got %v", ev)
		}
		pin, _ := ev["pin"].(string)
		if len(pin) != 6 {
			t.Fatalf("expected 6-digit pin, got %q", pin)
		}
		pinCh <- pin

		if err := <-doneClient; err != nil {
			t.Fatalf("pairing.Setup client failed: %v", err)
		}
		nextEv := recvJSON(t, beaconConn)
		msg, _ := nextEv["underlying"].(string)
		if nextEv["event"] != "failure" || !strings.Contains(msg, "no UDID") {
			t.Fatalf("expected post-M6 no-UDID failure event, got %v", nextEv)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for beacon advertisement")
	}

	select {
	case <-stopped:
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for StopAdvertising")
	}
}

const (
	mockUDID    = "00008130-0011223344556677"
	echoService = "com.apple.test.echo"
	slowService = "com.apple.test.stall"
)

// mockSelfDevice answers like the device SwipDebug.openDevice() returns.
type mockSelfDevice struct {
	dials           atomic.Int32
	connections     chan net.Conn
	stalled         chan struct{}
	stalledCanceled chan struct{}
}

func (d *mockSelfDevice) dial(context.Context) (net.Conn, error) {
	d.dials.Add(1)
	client, server := net.Pipe()
	srv := proxy.NewServer()
	srv.Handle("device", "", func(_ context.Context, call *proxy.Call) error {
		return call.Accept(struct {
			Properties   []byte
			Services     map[string]uint16
			Address      netip.Addr
			LocalAddress netip.Addr
		}{
			Properties: minimalXPCMessage(mockUDID, uuid.MustParse("11111111-2222-3333-4444-555555555555")),
			Services: map[string]uint16{
				echoService: 51000,
				slowService: 51002,
				"com.apple.mobile.lockdown.remote.trusted": 51001,
			},
			Address:      netip.MustParseAddr("fe80::1%lo0"),
			LocalAddress: netip.MustParseAddr("fe80::2%lo0"),
		})
	})
	srv.Handle("query", "", func(_ context.Context, call *proxy.Call) error {
		var q struct {
			Service string
			Message map[string]any
		}
		if err := call.Decode(&q); err != nil {
			return err
		}
		value := map[string]any{"DeviceName": "not your iPhone", "PhoneNumber": "private"}
		if q.Message["Domain"] == "com.apple.security.mac.amfi" {
			value = map[string]any{"DeveloperModeStatus": true}
		}
		data, err := plist.Marshal(map[string]any{"Value": value}, plist.BinaryFormat)
		if err != nil {
			return err
		}
		return call.Accept(data)
	})
	srv.Handle("service", "", func(ctx context.Context, call *proxy.Call) error {
		var name string
		if err := call.Decode(&name); err != nil {
			return err
		}
		if name == slowService {
			d.stalled <- struct{}{}
			<-ctx.Done()
			d.stalledCanceled <- struct{}{}
			return ctx.Err()
		}
		if err := call.Accept(nil); err != nil {
			return err
		}
		_, _ = io.Copy(call.Conn, call.Conn)
		return nil
	})
	go func() { _ = srv.Serve(context.Background(), server, nil) }()
	d.connections <- server
	return client, nil
}

func waitDevice(t *testing.T, conn *net.UnixConn, event, connectionState string) map[string]any {
	t.Helper()
	for {
		ev := recvJSON(t, conn)
		record, _ := ev["device"].(map[string]any)
		if ev["event"] == event && (record == nil || record["connection_state"] == connectionState) {
			return ev
		}
		if ev["event"] != "device_updated" {
			t.Fatalf("expected %s (%s), got %v", event, connectionState, ev)
		}
	}
}

func TestWireProtocolSelfDeviceUsageAssertions(t *testing.T) {
	mgr, sockPath := startTestServer(t, t.TempDir())
	watchConn := dialDeviceSock(t, sockPath)
	sendJSON(t, watchConn, map[string]any{"op": "watch_devices"})
	if ev := recvJSON(t, watchConn); ev["event"] != "all_listed" {
		t.Fatalf("expected all_listed, got %v", ev)
	}
	mock := &mockSelfDevice{
		connections:     make(chan net.Conn, 16),
		stalled:         make(chan struct{}, 1),
		stalledCanceled: make(chan struct{}, 1),
	}
	mgr.SetSelfDeviceDialer(mock.dial)

	// Discovery reads what the device is and leaves no tunnel.
	found := waitDevice(t, watchConn, "device_found", "available")["device"].(map[string]any)
	if found["udid"] != mockUDID || found["name"] != "not your iPhone" || found["model"] != "iPhone16,1" ||
		found["tunnel_ip"] != nil || found["services"] != nil || int(found["rsd_state"].(float64)) != device.RSDStateDisconnected {
		t.Fatalf("unexpected idle device: %v", found)
	}
	if summaries := mgr.Summaries(); len(summaries) != 1 || !summaries[0].IsSelf || summaries[0].HasPairingRecord {
		t.Fatalf("unexpected self summary: %+v", summaries)
	}
	var ddiProducts []string
	mgr.SetDiskImageProvider(func(_ context.Context, productType string) (string, error) {
		ddiProducts = append(ddiProducts, productType)
		return "", nil
	})
	if len(ddiProducts) != 0 {
		t.Fatalf("disk image provider called before assertion: %v", ddiProducts)
	}
	raw, err := base64.StdEncoding.DecodeString(found["lockdown_bplist_b64"].(string))
	if err != nil {
		t.Fatal(err)
	}
	var lockdown map[string]map[string]any
	if _, err := plist.Unmarshal(raw, &lockdown); err != nil {
		t.Fatal(err)
	}
	if lockdown["com.apple.security.mac.amfi"]["DeveloperModeStatus"] != true || lockdown["NULL"]["PhoneNumber"] != nil {
		t.Fatalf("unexpected lockdown values: %v", lockdown)
	}
	<-mock.connections

	rpcConn := dialDeviceSock(t, sockPath)
	acquire := func(conn *net.UnixConn, bound bool) (string, map[string]any) {
		t.Helper()
		sendJSON(t, conn, map[string]any{"op": "acquire_assertion", "udid": mockUDID, "bound_to_connection": bound})
		reply := recvJSON(t, conn)
		if reply["ok"] != true {
			t.Fatalf("acquire_assertion failed: %v", reply)
		}
		return reply["assertion_id"].(string), reply["device"].(map[string]any)
	}
	release := func(id string) {
		t.Helper()
		sendJSON(t, rpcConn, map[string]any{"op": "release_assertion", "udid": mockUDID, "assertion_id": id})
		if reply := recvJSON(t, rpcConn); reply["ok"] != true {
			t.Fatalf("release_assertion failed: %v", reply)
		}
	}
	alive := func(rsdName any) bool {
		t.Helper()
		sendJSON(t, rpcConn, map[string]any{"op": "heartbeat", "rsd_name": rsdName})
		return recvJSON(t, rpcConn)["alive"] == true
	}

	first, record := acquire(rpcConn, false)
	rsdName := record["rsd_name"]
	if record["connection_state"] != "connected" || record["tunnel_ip"] != "fe80::1" || !alive(rsdName) {
		t.Fatalf("unexpected connected device: %v", record)
	}
	if len(ddiProducts) != 1 || ddiProducts[0] != "iPhone16,1" {
		t.Fatalf("expected on-demand disk image resolution for iPhone16,1, got %v", ddiProducts)
	}
	sendJSON(t, rpcConn, map[string]any{"op": "unpair", "udid": mockUDID})
	if unpairSelf := recvJSON(t, rpcConn); unpairSelf["ok"] != false || int(unpairSelf["code"].(float64)) != 1014 {
		t.Fatalf("expected pairingRecordNotFound when unpairing self without record, got %v", unpairSelf)
	}
	waitDevice(t, watchConn, "device_updated", "connected")
	second, record := acquire(rpcConn, false)
	if record["rsd_name"] != rsdName || mock.dials.Load() != 2 {
		t.Fatalf("assertions do not share the tunnel: %v", record)
	}

	sendJSON(t, rpcConn, map[string]any{"op": "connect_service", "rsd_name": rsdName, "service": "com.apple.missing"})
	if missing := recvJSON(t, rpcConn); missing["ok"] != false || int(missing["errno"].(float64)) != int(unix.ESRCH) {
		t.Fatalf("expected ESRCH for missing service, got %v", missing)
	}
	sendJSON(t, rpcConn, map[string]any{"op": "connect_service", "rsd_name": rsdName, "service": echoService})
	_, svcFD := recvJSONWithFD(t, rpcConn)
	service := os.NewFile(uintptr(svcFD), "service")
	defer service.Close()
	message := []byte("hello coredevice")
	if _, err := service.Write(message); err != nil {
		t.Fatal(err)
	}
	echo := make([]byte, len(message))
	if _, err := io.ReadFull(service, echo); err != nil || string(echo) != string(message) {
		t.Fatalf("echo mismatch: %q, %v", echo, err)
	}
	stallConn := dialDeviceSock(t, sockPath)
	sendJSON(t, stallConn, map[string]any{"op": "connect_service", "rsd_name": rsdName, "service": slowService})
	<-mock.stalled
	_ = stallConn.Close()
	select {
	case <-mock.stalledCanceled:
	case <-time.After(3 * time.Second):
		t.Fatal("peer close did not cancel in-flight connect_service")
	}

	// The tunnel lasts until the last assertion is released.
	release(first)
	if !alive(rsdName) {
		t.Fatal("the tunnel ended while an assertion was left")
	}
	release(second)
	idle := waitDevice(t, watchConn, "device_updated", "available")["device"].(map[string]any)
	if alive(rsdName) || idle["name"] != "not your iPhone" || idle["properties_bplist_b64"] == nil || idle["services"] != nil {
		t.Fatalf("unexpected idle device: %v", idle)
	}
	<-mock.connections

	// A tunnel that fails invalidates its assertions and is not brought up again.
	third, record := acquire(rpcConn, false)
	if record["rsd_name"] == rsdName {
		t.Fatal("a new tunnel kept the previous rsd_name")
	}
	waitDevice(t, watchConn, "device_updated", "connected")
	_ = (<-mock.connections).Close()
	invalidated := waitDevice(t, watchConn, "assertions_invalidated", "")
	if ids := invalidated["assertion_ids"].([]any); len(ids) != 1 || ids[0] != third || int(invalidated["code"].(float64)) != 1007 {
		t.Fatalf("unexpected invalidation: %v", invalidated)
	}
	waitDevice(t, watchConn, "device_updated", "available")
	time.Sleep(200 * time.Millisecond)
	if dials := mock.dials.Load(); dials != 3 {
		t.Fatalf("the tunnel was brought up again: %d dials", dials)
	}

	// An assertion bound to its connection ends with it.
	owner := dialDeviceSock(t, sockPath)
	acquire(owner, true)
	waitDevice(t, watchConn, "device_updated", "connected")
	_ = owner.Close()
	waitDevice(t, watchConn, "device_updated", "available")

	mgr.SetSelfDeviceDialer(nil)
	waitDevice(t, watchConn, "device_removed", "")
	sendJSON(t, rpcConn, map[string]any{"op": "acquire_assertion", "udid": mockUDID})
	if reply := recvJSON(t, rpcConn); reply["ok"] != false || int(reply["code"].(float64)) != 1000 {
		t.Fatalf("expected deviceNotFound, got %v", reply)
	}
}

func TestImportExportPairingRecordRoundTrip(t *testing.T) {
	storageDir := t.TempDir()
	mgr, sockPath := startTestServer(t, storageDir)

	pub, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("GenerateKey: %v", err)
	}
	altIRK := make([]byte, 16)
	_, _ = rand.Read(altIRK)
	hostIRK := make([]byte, 16)
	_, _ = rand.Read(hostIRK)
	udid := "00008142-0018314C2680C01C"
	original := &pairing.Record{
		Identifier:  "HOST-ID-1234",
		PublicKey:   pub,
		PrivateKey:  priv,
		AltIRK:      altIRK,
		HostIRK:     hostIRK,
		DeviceName:  "Sekai's iPad",
		DeviceModel: "iPad17,1",
		DeviceUDID:  udid,
	}
	raw, err := original.Marshal()
	if err != nil {
		t.Fatalf("Marshal: %v", err)
	}

	watchConn := dialDeviceSock(t, sockPath)
	sendJSON(t, watchConn, map[string]any{"op": "watch_devices", "current_only": false})
	if ev := recvJSON(t, watchConn); ev["event"] != "all_listed" {
		t.Fatalf("expected all_listed, got %v", ev)
	}

	summary, err := mgr.ImportPairingRecord(raw)
	if err != nil {
		t.Fatalf("ImportPairingRecord: %v", err)
	}
	if summary.UDID != udid || summary.Name != "Sekai's iPad" || summary.Model != "iPad17,1" ||
		summary.AuthState != device.AuthAuthenticated || !summary.HasPairingRecord {
		t.Fatalf("unexpected imported summary: %+v", summary)
	}

	ev := recvJSON(t, watchConn)
	if ev["event"] != "device_found" || ev["device"].(map[string]any)["udid"] != udid {
		t.Fatalf("expected device_found for imported record, got %v", ev)
	}

	exported, err := mgr.ExportPairingRecord(udid)
	if err != nil {
		t.Fatalf("ExportPairingRecord: %v", err)
	}
	parsed, err := pairing.ParseRecord(exported)
	if err != nil {
		t.Fatalf("ParseRecord(exported): %v", err)
	}
	if parsed.DeviceUDID != udid || parsed.DeviceName != "Sekai's iPad" || parsed.DeviceModel != "iPad17,1" || parsed.Identifier != original.Identifier {
		t.Fatalf("round-trip mismatch: %+v", parsed)
	}

	// Verify missing alt_irk record is rejected cleanly.
	noIRK := *original
	noIRK.AltIRK = nil
	badRaw, _ := noIRK.Marshal()
	if _, err := mgr.ImportPairingRecord(badRaw); err == nil {
		t.Fatal("expected error importing record without alt_irk")
	}

	// Verify persistence across Manager reload.
	mgr2, err := device.NewManager(device.Options{StorageDirectory: storageDir, HostName: "TestHost"})
	if err != nil {
		t.Fatalf("reload NewManager: %v", err)
	}
	defer mgr2.Close()
	reloaded, err := mgr2.ExportPairingRecord(udid)
	if err != nil || len(reloaded) == 0 {
		t.Fatalf("expected persisted record after reload, err=%v", err)
	}

	// Unpairing removes wireless-only device completely and deletes persisted record.
	rpcConn := dialDeviceSock(t, sockPath)
	sendJSON(t, rpcConn, map[string]any{"op": "unpair", "udid": udid})
	unpairReply := recvJSON(t, rpcConn)
	if unpairReply["ok"] != true {
		t.Fatalf("unpair failed: %v", unpairReply)
	}
	remEv := recvJSON(t, watchConn)
	if remEv["event"] != "device_removed" || remEv["udid"] != udid {
		t.Fatalf("expected device_removed after unpair, got %v", remEv)
	}
	sendJSON(t, rpcConn, map[string]any{"op": "list_devices"})
	listAfter := recvJSON(t, rpcConn)
	if len(listAfter["devices"].([]any)) != 0 {
		t.Fatalf("expected 0 devices after unpair, got %v", listAfter["devices"])
	}
}

// minimalXPCMessage encodes an XPC v5 dictionary containing UniqueDeviceID, ProductType, a UUID, and a null field.
func minimalXPCMessage(udid string, bootUUID uuid.UUID) []byte {
	pad4 := func(b []byte) []byte {
		for len(b)%4 != 0 {
			b = append(b, 0)
		}
		return b
	}
	appendKey := func(b []byte, k string) []byte {
		return pad4(append(append(b, k...), 0))
	}
	var entries []byte
	// Count = 4 entries
	entries = binary.LittleEndian.AppendUint32(entries, 4)
	// 1. UniqueDeviceID (string)
	entries = appendKey(entries, "UniqueDeviceID")
	entries = binary.LittleEndian.AppendUint32(entries, 0x00009000)
	entries = binary.LittleEndian.AppendUint32(entries, uint32(len(udid)+1))
	entries = pad4(append(append(entries, udid...), 0))
	// 2. ProductType (string)
	product := "iPhone16,1"
	entries = appendKey(entries, "ProductType")
	entries = binary.LittleEndian.AppendUint32(entries, 0x00009000)
	entries = binary.LittleEndian.AppendUint32(entries, uint32(len(product)+1))
	entries = pad4(append(append(entries, product...), 0))
	// 3. BootSessionUUID (uuid)
	entries = appendKey(entries, "BootSessionUUID")
	entries = binary.LittleEndian.AppendUint32(entries, 0x0000a000)
	entries = append(entries, bootUUID[:]...)
	// 4. NullKey (null)
	entries = appendKey(entries, "NullKey")
	entries = binary.LittleEndian.AppendUint32(entries, 0x00001000)

	var body []byte
	body = binary.LittleEndian.AppendUint32(body, 0x42133742)
	body = binary.LittleEndian.AppendUint32(body, 5)
	body = binary.LittleEndian.AppendUint32(body, 0x0000f000)
	body = binary.LittleEndian.AppendUint32(body, uint32(len(entries)))
	body = append(body, entries...)

	var msg []byte
	msg = binary.LittleEndian.AppendUint32(msg, 0x29b00b92)
	msg = binary.LittleEndian.AppendUint32(msg, 0)
	msg = binary.LittleEndian.AppendUint64(msg, uint64(len(body)))
	msg = binary.LittleEndian.AppendUint64(msg, 0)
	msg = append(msg, body...)
	return msg
}

type testAdvertiser struct {
	onStart func(name, serviceType string, port uint16, txt []byte) error
	onStop  func()
}

func (a *testAdvertiser) StartAdvertising(name, serviceType string, port uint16, txt []byte) error {
	return a.onStart(name, serviceType, port, txt)
}

func (a *testAdvertiser) StopAdvertising() {
	a.onStop()
}
