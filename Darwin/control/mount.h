#pragma once

#include "shared/mounts.h"

// `source` is a path of the host or, for a volume without host files, of the volume.
int darwin_mount_add(darwin_container *container, const char *source, const char *guest_path,
                     const darwin_mount_options *options, char **error_message);
// Mounts `source` at "/" without a container.
int darwin_mount_alone(const char *source, const darwin_mount_options *options, darwin_mounts **out,
                       char **error_message);
int darwin_unmount_device(darwin_container *container, dev_t device, uid_t uid, bool force, pid_t *busy);
int darwin_mounts_publish(darwin_container *container, char **error_message);
int darwin_mount_check_use(darwin_container *container, const darwin_mount *mount, pid_t *busy);
int darwin_namespace_provide(darwin_container *container, const char *guest, const void *content, size_t size,
                             mode_t mode);
