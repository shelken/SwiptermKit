package device

import (
	"cmp"
	"context"
	"slices"
	"strconv"
	"strings"
	"sync"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/pairing"
	"github.com/swipt-automation/libcoredevice/usbmuxd"
)

const remoteLockdownService = "com.apple.mobile.lockdown.remote.trusted"

// The lockdown values remotepairingd reports to CoreDevice, by domain. "NULL"
// stands for the global domain.
var reportedLockdownValues = map[string][]string{
	"NULL": {
		"BuildVersion", "CPUArchitecture", "DeviceClass", "DeviceColor", "DeviceEnclosureColor", "DeviceName",
		"DeviceSupportsLockdown", "HWModelStr", "HardwareModel", "HumanReadableProductVersionString", "IsVirtualDevice",
		"MarketingNameString", "MobileDeviceMinimumVersion", "PasswordProtected", "ProductName", "ProductType",
		"ProductVersion", "ProductVersionExtra", "ReleaseType", "RunnableArchitectures", "SerialNumber",
		"SupplementalBuildVersion", "SupportedDeviceFamilies", "UniqueChipID", "UniqueDeviceID", "UserAssignedDeviceName",
	},
	"com.apple.security.mac.amfi":        {"DeveloperModeStatus"},
	"com.apple.mobile.ldwatch":           {"WatchCompanionCapability"},
	"com.apple.mobile.wireless_lockdown": nil,
}

type lockdownValues map[string]map[string]any

// Modern hardware UDIDs include UniqueChipID in the last 16 hexadecimal digits.
func hardwareECID(udid string) uint64 {
	chip, id, ok := strings.Cut(udid, "-")
	if !ok || len(chip) != 8 || len(id) != 16 {
		return 0
	}
	if _, err := strconv.ParseUint(chip, 16, 32); err != nil {
		return 0
	}
	ecid, _ := strconv.ParseUint(id, 16, 64)
	return ecid
}

func uniqueChipID(value any) uint64 {
	switch id := value.(type) {
	case uint64:
		return id
	case int64:
		return uint64(id)
	case string:
		if n, err := strconv.ParseUint(id, 0, 64); err == nil {
			return n
		}
	}
	return 0
}

func (m *Manager) queryLockdownValues(ctx context.Context, dev *coredevice.Device) lockdownValues {
	values := make(lockdownValues)
	if !dev.HasService(remoteLockdownService) {
		return values
	}
	ctx, cancel := context.WithTimeout(ctx, lockdownQueryTimeout)
	defer cancel()
	var group sync.WaitGroup
	var access sync.Mutex
	for domain, keys := range reportedLockdownValues {
		group.Go(func() {
			result, err := queryLockdownValue(ctx, dev, domain, "")
			if err != nil {
				m.logger.Debug("read lockdown domain ", domain, ": ", err)
			}
			domainValues, _ := result.(map[string]any)
			reported := make(map[string]any)
			for key, value := range domainValues {
				if keys != nil && !slices.Contains(keys, key) {
					continue
				}
				if sanitized, ok := sanitizePlistValue(value); ok {
					reported[key] = sanitized
				}
			}
			if domain == "NULL" {
				if dev.Info().ECID == 0 && uniqueChipID(reported["UniqueChipID"]) == 0 {
					v, _ := queryLockdownValue(ctx, dev, domain, "UniqueChipID")
					if id := uniqueChipID(v); id != 0 {
						reported["UniqueChipID"] = id
					}
				}
				if _, ok := reported["PasswordProtected"].(bool); !ok {
					if locked, err := dev.Locked(ctx); err == nil {
						reported["PasswordProtected"] = locked
					}
				}
			}
			if len(reported) == 0 {
				return
			}
			access.Lock()
			values[domain] = reported
			access.Unlock()
		})
	}
	group.Wait()
	return values
}

func queryLockdownValue(ctx context.Context, dev *coredevice.Device, domain, key string) (any, error) {
	request := map[string]any{
		"Label":           clientName,
		"ProtocolVersion": "2",
		"Request":         "GetValue",
	}
	if domain != "NULL" {
		request["Domain"] = domain
	}
	if key != "" {
		request["Key"] = key
	}
	var reply struct {
		Error string
		Value any
	}
	err := dev.Query(ctx, remoteLockdownService, request, &reply)
	if err != nil {
		return nil, err
	}
	if reply.Error != "" {
		return nil, E.New(reply.Error)
	}
	return reply.Value, nil
}

func (m *Manager) cacheMetadataLocked(entry *deviceEntry, dev *coredevice.Device, values lockdownValues) *pairing.Record {
	info := dev.Info()
	properties := deviceProperties(entry.udid, info.Properties)
	global := values["NULL"]
	if global == nil {
		global = make(map[string]any)
		values["NULL"] = global
	}
	for _, key := range reportedLockdownValues["NULL"] {
		if global[key] == nil && properties[key] != nil {
			global[key] = properties[key]
		}
	}
	for key, source := range map[string]string{
		"HardwareModel": "HWModel", "HWModelStr": "HWModel", "MarketingNameString": "marketing-name",
		"ProductVersion": "OSVersion", "HumanReadableProductVersionString": "OSVersion",
	} {
		if global[key] == nil && properties[source] != nil {
			global[key] = properties[source]
		}
	}
	name, _ := global["DeviceName"].(string)
	userName, _ := global["UserAssignedDeviceName"].(string)
	model, _ := global["ProductType"].(string)
	version, _ := global["ProductVersion"].(string)
	name = cmp.Or(strings.TrimSpace(name), strings.TrimSpace(userName))
	if name == "" && (entry.name == "" || entry.name == entry.udid) {
		if entry.isSelf {
			name = m.hostName
		} else {
			name = model
		}
	}
	entry.name = cmp.Or(name, entry.name)
	entry.model = cmp.Or(info.ProductType, model, entry.model)
	entry.osVersion = cmp.Or(info.OSVersion, version, entry.osVersion)
	entry.ecid = cmp.Or(info.ECID, uniqueChipID(properties["UniqueChipID"]), uniqueChipID(global["UniqueChipID"]), entry.ecid)
	if entry.ecid != 0 {
		properties["UniqueChipID"] = entry.ecid
		global["UniqueChipID"] = entry.ecid
	}
	if entry.name != entry.udid {
		global["DeviceName"] = entry.name
		if global["UserAssignedDeviceName"] == nil {
			global["UserAssignedDeviceName"] = entry.name
		}
	}
	if global["PasswordProtected"] == nil && entry.usbPasswordProtected != nil {
		global["PasswordProtected"] = *entry.usbPasswordProtected
	}
	entry.propertiesBPlist = encodeBPlist(properties)
	entry.lockdownBPlist = encodeBPlist(values)
	if entry.remoteRecord == nil {
		return nil
	}
	copied := *entry.remoteRecord
	if entry.name != entry.udid {
		copied.DeviceName = entry.name
	}
	copied.DeviceModel = cmp.Or(entry.model, copied.DeviceModel)
	if copied.DeviceName == entry.remoteRecord.DeviceName && copied.DeviceModel == entry.remoteRecord.DeviceModel {
		return nil
	}
	entry.remoteRecord = &copied
	return &copied
}

func (m *Manager) PopulateMetadata(ctx context.Context, udid string) (DeviceRecord, error) {
	m.access.Lock()
	entry := m.availableDeviceLocked(udid)
	if entry == nil {
		m.access.Unlock()
		return DeviceRecord{}, errDeviceNotFound.because(nil)
	}
	if entry.authState != AuthAuthenticated {
		client, usbID := m.usbmuxClient, entry.usbDeviceID
		m.access.Unlock()
		if usbID != 0 && client != nil {
			m.probeUSBDevice(ctx, client, usbmuxd.Device{ID: usbID, UDID: udid})
			if ctx.Err() != nil {
				return DeviceRecord{}, ctx.Err()
			}
		}
		record, ok := m.GetDeviceRecord("", udid)
		if !ok {
			return DeviceRecord{}, errDeviceNotFound.because(nil)
		}
		return record, nil
	}

	id := m.addHolderLocked(entry)
	dev := entry.device
	m.access.Unlock()
	defer m.release(id)

	var values lockdownValues
	if dev != nil {
		values = m.queryLockdownValues(ctx, dev)
		if ctx.Err() != nil {
			return DeviceRecord{}, ctx.Err()
		}
	}
	entry, err := m.lockTunnel(ctx, id)
	if err != nil {
		return DeviceRecord{}, err
	}
	var updatedRecord *pairing.Record
	if dev != nil {
		updatedRecord = m.cacheMetadataLocked(entry, dev, values)
		m.refreshServicesLocked(entry)
		m.broadcastLocked(m.updatedEventLocked(entry))
	}
	record := m.snapshotRecordLocked(entry)
	m.access.Unlock()
	if updatedRecord != nil {
		if err := m.store.save(record.UDID, updatedRecord); err != nil {
			m.logger.Warn("save pairing record for ", record.UDID, ": ", err)
		}
	}
	return record, nil
}

func (m *Manager) readMetadataLocked(entry *deviceEntry) {
	if m.closed || entry.readingMetadata || entry.authState != AuthAuthenticated {
		return
	}
	if entry.propertiesBPlist != "" && entry.ecid != 0 {
		return
	}
	if entry.usbDeviceID == 0 && (entry.remoteRecord == nil || len(entry.networkAddrs) == 0) {
		return
	}
	entry.readingMetadata = true
	udid := entry.udid
	go func() {
		if _, err := m.PopulateMetadata(m.ctx, udid); err != nil {
			m.logger.Debug("read metadata of ", udid, ": ", err)
		}
		m.access.Lock()
		entry.readingMetadata = false
		m.access.Unlock()
	}()
}
