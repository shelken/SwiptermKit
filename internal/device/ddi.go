package device

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/swipt-automation/libcoredevice"
	"github.com/swipt-automation/libcoredevice/imagemounter"
)

func (m *Manager) SetDiskImageDirectory(directory string) {
	dir := strings.TrimSpace(directory)
	m.access.Lock()
	defer m.access.Unlock()
	m.diskImageDir = dir
	m.resetDiskImageManagersLocked()
}

func (m *Manager) SetDiskImageProvider(provider func(ctx context.Context, productType string) (string, error)) {
	m.access.Lock()
	defer m.access.Unlock()
	m.diskImageProvider = provider
	m.resetDiskImageManagersLocked()
}

func (m *Manager) resetDiskImageManagersLocked() {
	for _, entry := range m.devices {
		entry.ddiDir = ""
		entry.ddiManifestMod = time.Time{}
		entry.ddiManifestSize = 0
		entry.ddiCurrent = false
		entry.ddiManager = nil
	}
}

func manifestStamp(directory string) (time.Time, int64) {
	if directory == "" {
		return time.Time{}, 0
	}
	info, err := os.Stat(filepath.Join(directory, "BuildManifest.plist"))
	if err != nil {
		return time.Time{}, 0
	}
	return info.ModTime(), info.Size()
}

// Mounting the Developer Disk Image resets RSD, so it is done before the
// assertion that needs its services is granted.
func (m *Manager) prepareDeveloperServices(ctx context.Context, id string) error {
	entry, err := m.lockTunnel(ctx, id)
	if err != nil {
		return err
	}
	prepared := entry.ddiPrepared
	if prepared == nil {
		provider := m.diskImageProvider
		fallbackDir := m.diskImageDir
		if provider == nil && fallbackDir == "" {
			m.access.Unlock()
			return nil
		}
		if provider == nil && entry.ddiCurrent && hasDDIServices(entry) && entry.ddiDir == fallbackDir {
			mod, size := manifestStamp(fallbackDir)
			if entry.ddiManifestMod.Equal(mod) && entry.ddiManifestSize == size {
				m.access.Unlock()
				return nil
			}
		}
		prepared = make(chan struct{})
		entry.ddiPrepared = prepared
		holder := m.addHolderLocked(entry)
		dev := entry.device
		productType := dev.Info().ProductType
		go func() {
			m.runPrepareDeveloperServices(entry, dev, productType, provider, fallbackDir)
			m.access.Lock()
			entry.ddiPrepared = nil
			m.access.Unlock()
			close(prepared)
			m.release(holder)
		}()
	}
	m.access.Unlock()
	select {
	case <-prepared:
		return nil
	case <-ctx.Done():
		m.release(id)
		return ctx.Err()
	}
}

func (m *Manager) runPrepareDeveloperServices(
	entry *deviceEntry,
	dev *coredevice.Device,
	productType string,
	provider func(ctx context.Context, productType string) (string, error),
	fallbackDir string,
) {
	mountCtx, cancel := context.WithTimeout(m.ctx, ddiMountTimeout)
	defer cancel()
	dir := fallbackDir
	if provider != nil {
		resolved, err := provider(mountCtx, productType)
		if err != nil {
			m.logger.Warn("resolve the Developer Disk Image for ", entry.udid, ": ", err)
			return
		}
		dir = strings.TrimSpace(resolved)
	}
	if dir == "" {
		return
	}
	mod, size := manifestStamp(dir)
	m.access.Lock()
	if entry.device != dev {
		m.access.Unlock()
		return
	}
	if entry.ddiManager == nil || entry.ddiDir != dir || !entry.ddiManifestMod.Equal(mod) || entry.ddiManifestSize != size {
		entry.ddiDir = dir
		entry.ddiManifestMod = mod
		entry.ddiManifestSize = size
		entry.ddiCurrent = false
		entry.ddiManager = imagemounter.NewManager(imagemounter.ManagerOptions{
			Directory: dir,
			Immutable: true,
			Logger:    m.logger,
		})
	}
	if entry.ddiCurrent && hasDDIServices(entry) {
		m.access.Unlock()
		return
	}
	mounter := entry.ddiManager
	m.access.Unlock()

	if err := prepareDiskImage(mountCtx, dev, mounter); err != nil {
		m.logger.Warn("mount the Developer Disk Image on ", entry.udid, ": ", err)
		return
	}
	m.access.Lock()
	if entry.device == dev && entry.ddiManager == mounter {
		if m.refreshServicesLocked(entry) {
			m.broadcastLocked(m.updatedEventLocked(entry))
		}
		entry.ddiCurrent = hasDDIServices(entry)
	}
	m.access.Unlock()
}

func prepareDiskImage(ctx context.Context, dev *coredevice.Device, mounter *imagemounter.Manager) error {
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	go func() {
		select {
		case <-dev.Done():
			cancel()
		case <-ctx.Done():
		}
	}()
	lockCtx, lockCancel := context.WithTimeout(ctx, lockdownQueryTimeout)
	locked, err := dev.Locked(lockCtx)
	lockCancel()
	if err == nil && locked {
		return nil
	}
	return mounter.Prepare(ctx, dev)
}
