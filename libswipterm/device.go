package libswipterm

import (
	"context"
	"net"
	"os"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/sagernet/sing/common/logger"
	"github.com/swipt-automation/SwiptermKit/internal/device"
	"github.com/swipt-automation/libcoredevice"
)

func HasRemotedEntitlement() bool {
	return coredevice.HasRemotedEntitlement()
}

type DeviceSummary struct {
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

type DeviceBonjourService struct {
	ServiceName         string
	ServiceType         string
	Identifier          string
	AuthTag             string
	Name                string
	Model               string
	Port                uint16
	WireProtocolVersion int64
	Addresses           []string
}

type DeviceEventHandler interface {
	DevicesChanged()
	AwaitingUserConsent(udid string)
	PairingChallenge(udid string, lastAttemptIncorrect bool, throttleSeconds int32)
}

type DeviceBonjourAdvertiser interface {
	StartAdvertising(name string, serviceType string, port uint16, txtRecord []byte) error
	StopAdvertising()
}

type DeviceUSBMuxDialer interface {
	Dial() (int32, error)
}

type DeviceSelfDialer interface {
	Dial() (int32, error)
}

type DeviceDiskImageProvider interface {
	Resolve(productType string) (string, error)
}

type DeviceBeaconingHandler interface {
	ShowPIN(pin string, sendingDevice string)
	Paired(device DeviceSummary)
	Failed(message string)
	Ended()
}

type DeviceManager struct {
	manager *device.Manager
}

func NewDeviceManager(storageDirectory string, hostName string) (*DeviceManager, error) {
	manager, err := device.NewManager(device.Options{
		StorageDirectory: storageDirectory,
		HostName:         hostName,
		Logger:           logger.NOP(),
	})
	if err != nil {
		return nil, err
	}
	return &DeviceManager{manager: manager}, nil
}

type deviceEventAdapter struct {
	handler DeviceEventHandler
}

func (a deviceEventAdapter) DevicesChanged() {
	a.handler.DevicesChanged()
}

func (a deviceEventAdapter) AwaitingUserConsent(udid string) {
	a.handler.AwaitingUserConsent(udid)
}

func (a deviceEventAdapter) PairingChallenge(udid string, lastAttemptIncorrect bool, throttleSeconds int) {
	a.handler.PairingChallenge(udid, lastAttemptIncorrect, int32(throttleSeconds))
}

func (m *DeviceManager) SetHandler(handler DeviceEventHandler) {
	if handler == nil {
		m.manager.SetHandler(nil)
		return
	}
	m.manager.SetHandler(deviceEventAdapter{handler: handler})
}

func (m *DeviceManager) SetBonjourAdvertiser(advertiser DeviceBonjourAdvertiser) {
	m.manager.SetBonjourAdvertiser(advertiser)
}

func (m *DeviceManager) SetUSBMuxDialer(dialer DeviceUSBMuxDialer) {
	m.manager.SetUSBMuxDialer(func(ctx context.Context) (net.Conn, error) {
		return dialDescriptor(ctx, "usbmuxd", dialer.Dial)
	})
}

// dialDescriptor stops waiting for dial once ctx is done and closes what it returns afterwards.
func dialDescriptor(ctx context.Context, name string, dial func() (int32, error)) (net.Conn, error) {
	type result struct {
		conn net.Conn
		err  error
	}
	dialed := make(chan result)
	go func() {
		conn, err := openDescriptor(name, dial)
		select {
		case dialed <- result{conn, err}:
		case <-ctx.Done():
			if conn != nil {
				_ = conn.Close()
			}
		}
	}()
	select {
	case r := <-dialed:
		return r.conn, r.err
	case <-ctx.Done():
		return nil, ctx.Err()
	}
}

func openDescriptor(name string, dial func() (int32, error)) (net.Conn, error) {
	fd, err := dial()
	if err != nil {
		return nil, err
	}
	file := os.NewFile(uintptr(fd), name)
	conn, err := net.FileConn(file)
	_ = file.Close()
	if err != nil {
		return nil, E.Cause(err, "open ", name, " connection")
	}
	return conn, nil
}

func (m *DeviceManager) ClearUSBMuxDialer() {
	m.manager.SetUSBMuxDialer(nil)
}

func (m *DeviceManager) SetDiskImageDirectory(directory string) {
	m.manager.SetDiskImageDirectory(directory)
}

func (m *DeviceManager) SetDiskImageProvider(provider DeviceDiskImageProvider) {
	m.manager.SetDiskImageProvider(func(ctx context.Context, productType string) (string, error) {
		type result struct {
			dir string
			err error
		}
		resolved := make(chan result, 1)
		go func() {
			dir, err := provider.Resolve(productType)
			resolved <- result{dir, err}
		}()
		select {
		case r := <-resolved:
			return r.dir, r.err
		case <-ctx.Done():
			return "", ctx.Err()
		}
	})
}

func (m *DeviceManager) ClearDiskImageProvider() {
	m.manager.SetDiskImageProvider(nil)
}

func (m *DeviceManager) Serve(listenerFD int32) error {
	return m.manager.ServeFD(listenerFD)
}

func (m *DeviceManager) EnableDirectRemoted() {
	m.manager.EnableDirectRemoted()
}

func (m *DeviceManager) SetSelfDeviceDialer(dialer DeviceSelfDialer) {
	m.manager.SetSelfDeviceDialer(func(ctx context.Context) (net.Conn, error) {
		return dialDescriptor(ctx, "SwipDebug", dialer.Dial)
	})
}

func (m *DeviceManager) ClearSelfDeviceDialer() {
	m.manager.SetSelfDeviceDialer(nil)
}

func (m *DeviceManager) IdentifySelfDevice(ctx context.Context) error {
	return m.manager.IdentifySelfDevice(ctx)
}

func (m *DeviceManager) UpdateBonjourDevice(service DeviceBonjourService) {
	m.manager.UpdateBonjourService(device.BonjourService{
		ServiceName:         service.ServiceName,
		ServiceType:         service.ServiceType,
		Identifier:          service.Identifier,
		AuthTag:             service.AuthTag,
		Name:                service.Name,
		Model:               service.Model,
		Port:                service.Port,
		WireProtocolVersion: service.WireProtocolVersion,
		Addresses:           service.Addresses,
	})
}

func (m *DeviceManager) RemoveBonjourDevice(serviceType string, serviceName string) {
	m.manager.RemoveBonjourService(serviceType, serviceName)
}

func (m *DeviceManager) ListDevices() []DeviceSummary {
	return common.Map(m.manager.Summaries(), toDeviceSummary)
}

func (m *DeviceManager) Pair(ctx context.Context, udid string) error {
	_, err := m.manager.Pair(ctx, udid, false)
	return err
}

func (m *DeviceManager) AttemptPIN(udid string, pin string) error {
	return m.manager.AttemptPIN(udid, pin)
}

func (m *DeviceManager) CancelPair(udid string) {
	_, _ = m.manager.CancelPair(udid)
}

func (m *DeviceManager) Unpair(ctx context.Context, udid string) error {
	_, err := m.manager.Unpair(ctx, udid)
	return err
}

func (m *DeviceManager) ImportPairingRecord(data []byte) (DeviceSummary, error) {
	summary, err := m.manager.ImportPairingRecord(data)
	if err != nil {
		return DeviceSummary{}, err
	}
	return toDeviceSummary(summary), nil
}

func (m *DeviceManager) ExportPairingRecord(udid string) ([]byte, error) {
	return m.manager.ExportPairingRecord(udid)
}

func (m *DeviceManager) RunBeaconing(ctx context.Context, handler DeviceBeaconingHandler) error {
	err := m.manager.RunBeaconing(ctx, nil, func(ev device.BeaconEvent) {
		switch ev.Event {
		case "show_pin":
			handler.ShowPIN(ev.PIN, ev.SendingDevice)
		case "success":
			if ev.Summary != nil {
				handler.Paired(toDeviceSummary(*ev.Summary))
			}
		case "failure":
			handler.Failed(ev.Message)
		case "empty":
			handler.Ended()
		}
	})
	return err
}

func (m *DeviceManager) StopBeaconing() {
	m.manager.StopBeaconing()
}

func (m *DeviceManager) Close() {
	m.manager.Close()
}

func toDeviceSummary(summary device.Summary) DeviceSummary {
	return DeviceSummary{
		UDID:                 summary.UDID,
		Name:                 summary.Name,
		Model:                summary.Model,
		OSVersion:            summary.OSVersion,
		ConnectionState:      summary.ConnectionState,
		AuthState:            summary.AuthState,
		Transport:            summary.Transport,
		IsSelf:               summary.IsSelf,
		HasPairingRecord:     summary.HasPairingRecord,
		DDIServicesAvailable: summary.DDIServicesAvailable,
		IsWired:              summary.IsWired,
		IsWireless:           summary.IsWireless,
		IsWirelesslyPairable: summary.IsWirelesslyPairable,
		RSDName:              summary.RSDName,
	}
}
