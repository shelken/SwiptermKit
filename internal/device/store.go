package device

import (
	"errors"
	"io/fs"
	"net/netip"
	"os"
	"path/filepath"
	"strings"

	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/pairing"
)

const pairingRecordSuffix = ".plist"

type recordStore struct {
	directory string
}

func newRecordStore(directory string) *recordStore {
	return &recordStore{directory: directory}
}

func (s *recordStore) filePath(udid string) string {
	return filepath.Join(s.directory, udid+pairingRecordSuffix)
}

func (s *recordStore) loadAll() (map[string]*pairing.Record, error) {
	if s.directory == "" {
		return map[string]*pairing.Record{}, nil
	}
	entries, err := os.ReadDir(s.directory)
	if errors.Is(err, fs.ErrNotExist) {
		return map[string]*pairing.Record{}, nil
	}
	if err != nil {
		return nil, E.Cause(err, "read pairing records")
	}
	records := make(map[string]*pairing.Record)
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		udid, ok := strings.CutSuffix(entry.Name(), pairingRecordSuffix)
		if !ok || udid == "" || coredevice.IsGuest(udid) {
			continue
		}
		data, err := os.ReadFile(filepath.Join(s.directory, entry.Name()))
		if err != nil {
			continue
		}
		record, err := pairing.ParseRecord(data)
		if err != nil {
			continue
		}
		if record.DeviceUDID == "" {
			record.DeviceUDID = udid
		}
		records[udid] = record
	}
	return records, nil
}

func (s *recordStore) save(udid string, record *pairing.Record) error {
	if s.directory == "" {
		return nil
	}
	data, err := record.Marshal()
	if err != nil {
		return err
	}
	if err := os.MkdirAll(s.directory, 0o700); err != nil {
		return E.Cause(err, "create pairing directory")
	}
	target := s.filePath(udid)
	temp, err := os.CreateTemp(s.directory, ".pairing-*.tmp")
	if err != nil {
		return err
	}
	tempPath := temp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tempPath)
		}
	}()
	if err := temp.Chmod(0o600); err != nil {
		_ = temp.Close()
		return err
	}
	if _, err := temp.Write(data); err != nil {
		_ = temp.Close()
		return err
	}
	if err := temp.Sync(); err != nil {
		_ = temp.Close()
		return err
	}
	if err := temp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tempPath, target); err != nil {
		return err
	}
	cleanup = false
	return nil
}

func (s *recordStore) remove(udid string) error {
	if s.directory == "" {
		return nil
	}
	err := os.Remove(s.filePath(udid))
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	return err
}

type BonjourService struct {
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

func sortDialableAddresses(raw []string, port uint16) []netip.AddrPort {
	if port == 0 {
		return nil
	}
	parsed := make([]netip.AddrPort, 0, len(raw))
	for _, text := range raw {
		addr, err := netip.ParseAddr(strings.TrimSpace(text))
		if err != nil {
			continue
		}
		addr = addr.Unmap()
		if !addr.IsValid() || addr.IsLoopback() || addr.IsUnspecified() {
			continue
		}
		parsed = append(parsed, netip.AddrPortFrom(addr, port))
	}
	return sortAddrPorts(parsed)
}

func sortAddrPorts(addrs []netip.AddrPort) []netip.AddrPort {
	if len(addrs) == 0 {
		return nil
	}
	var v4, v6Global, v6LinkLocal []netip.AddrPort
	seen := make(map[netip.AddrPort]struct{}, len(addrs))
	for _, ap := range addrs {
		if _, dup := seen[ap]; dup {
			continue
		}
		seen[ap] = struct{}{}
		addr := ap.Addr()
		switch {
		case addr.Is4():
			v4 = append(v4, ap)
		case addr.IsLinkLocalUnicast():
			v6LinkLocal = append(v6LinkLocal, ap)
		default:
			v6Global = append(v6Global, ap)
		}
	}
	result := make([]netip.AddrPort, 0, len(v4)+len(v6Global)+len(v6LinkLocal))
	result = append(result, v4...)
	result = append(result, v6Global...)
	result = append(result, v6LinkLocal...)
	return result
}
