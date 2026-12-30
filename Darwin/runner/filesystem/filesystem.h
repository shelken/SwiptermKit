#pragma once

#include "runner/filesystem/nodes.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mount.h>

int darwin_open_at(int dirfd, const char *path, int flags, mode_t mode);
int darwin_node_statfs(const darwin_node *node, struct statfs *info);
int darwin_fd_statfs(int fd, struct statfs *info);
// The volumes without host files, of which it returns the number.
int darwin_images_statfs(struct statfs *out, size_t capacity);
bool darwin_image_mount_point(dev_t device, char path[MNAMELEN]);
// Replaces the paths that getattrlist found by what host code can use.
void darwin_attributes_to_host(const void *list, uint32_t options, void *buffer, size_t size);
void darwin_quarantine_created(int fd);
// Opens the file of a stream and returns the descriptor.
int darwin_stream_open(const char *path, const char *mode);
FILE *darwin_fdopen(int fd, const char *mode);
int darwin_fileno(FILE *stream);
// Forgets the databases of the process that forked, which lie on the heap of its host.
void darwin_databases_restored(void);
DIR *darwin_fdopendir(int fd);
int darwin_closedir(DIR *dir);
mode_t darwin_current_umask(void);
mode_t shim_umask(mode_t mask);

FILE *shim_freopen(const char *path, const char *mode, FILE *stream);
int shim_open(const char *path, int flags, ...);
int shim_close(int fd);
int shim_dup2(int fd, int target);
int shim_fcntl(int fd, int command, ...);
int shim_fstat(int fd, struct stat *info);
int shim_fstatat(int dirfd, const char *path, struct stat *info, int flags);
int shim_stat(const char *path, struct stat *info);
int shim_lstat(const char *path, struct stat *info);
int shim_statfs(const char *path, struct statfs *info);
int shim_access(const char *path, int mode);
int shim_faccessat(int dirfd, const char *path, int mode, int flags);
struct accessx_descriptor;
// With `aliases`, the paths are those that host code has.
int darwin_accessx(const struct accessx_descriptor *list, size_t size, int *results, bool aliases);
int shim_unlink(const char *path);
int shim_symlinkat(const char *target, int dirfd, const char *path);
int shim_rmdir(const char *path);
int shim_mkdirat(int dirfd, const char *path, mode_t mode);
int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags);
int shim_chdir(const char *path);
// The host has no directory for one of an image. Host code that uses a relative path fails there instead of using files
// of another directory.
void darwin_leave_host_directory(bool thread);
int shim_fchdir(int fd);
char *shim_getcwd(char *buffer, size_t size);
DIR *shim_opendir(const char *path);
struct dirent *shim_readdir(DIR *dir);
int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_removexattr(const char *path, const char *name, int options);
int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options);
int shim_fremovexattr(int fd, const char *name, int options);

static inline void darwin_close_keep_errno(int fd) {
    int saved = errno;
    shim_close(fd);
    errno = saved;
}
