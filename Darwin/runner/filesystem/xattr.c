#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/shim.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/acl.h>
#include <sys/xattr.h>

static bool xattr_resolve(const char *path, int options, bool changing, darwin_node *node) {
    darwin_access access = changing ? DARWIN_ACCESS_WRITE : DARWIN_ACCESS_READ;
    if (!darwin_node_lookup(AT_FDCWD, path, (options & XATTR_NOFOLLOW) == 0, access, node)) {
        return false;
    }
    if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    return changing || darwin_node_access(node, R_OK, true) == 0;
}

ssize_t shim_getxattr(const char *path, const char *name, void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    return xattr_resolve(path, options, false, &node)
               ? darwin_node_ops(&node)->getxattr(&node, -1, name, value, size, position, options)
               : -1;
}
DARWIN_SHIM(getxattr)

ssize_t shim_fgetxattr(int fd, const char *name, void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, false)
               ? darwin_node_ops(&node)->getxattr(&node, fd, name, value, size, position, options)
               : -1;
}
DARWIN_SHIM(fgetxattr)

int shim_setxattr(const char *path, const char *name, const void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    return xattr_resolve(path, options, true, &node)
               ? darwin_node_ops(&node)->setxattr(&node, -1, name, value, size, position, options)
               : -1;
}
DARWIN_SHIM(setxattr)

int shim_fsetxattr(int fd, const char *name, const void *value, size_t size, uint32_t position, int options) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-xattr", &node)
               ? darwin_node_ops(&node)->setxattr(&node, fd, name, value, size, position, options)
               : -1;
}
DARWIN_SHIM(fsetxattr)

ssize_t shim_listxattr(const char *path, char *names, size_t size, int options) {
    DARWIN_NODE(node);
    return xattr_resolve(path, options, false, &node)
               ? darwin_node_ops(&node)->listxattr(&node, -1, names, size, options)
               : -1;
}
DARWIN_SHIM(listxattr)

ssize_t shim_flistxattr(int fd, char *names, size_t size, int options) {
    DARWIN_NODE(node);
    return darwin_fd_find(fd, &node, false) ? darwin_node_ops(&node)->listxattr(&node, fd, names, size, options) : -1;
}
DARWIN_SHIM(flistxattr)

int shim_removexattr(const char *path, const char *name, int options) {
    DARWIN_NODE(node);
    return xattr_resolve(path, options, true, &node) ? darwin_node_ops(&node)->removexattr(&node, -1, name, options)
                                                     : -1;
}
DARWIN_SHIM(removexattr)

int shim_fremovexattr(int fd, const char *name, int options) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-xattr", &node)
               ? darwin_node_ops(&node)->removexattr(&node, fd, name, options)
               : -1;
}
DARWIN_SHIM(fremovexattr)

// MARK: - Access control lists

// Only files of the host can have one.
static bool acl_host(const char *path, bool follow, darwin_access access, char host[PATH_MAX]) {
    DARWIN_NODE(node);
    return darwin_node_lookup(AT_FDCWD, path, follow, access, &node) &&
           darwin_node_ops(&node)->host_path(&node, host) == 0;
}

static acl_t acl_get(const char *path, bool follow, acl_type_t type) {
    char host[PATH_MAX];
    if (!acl_host(path, follow, DARWIN_ACCESS_READ, host)) {
        errno = errno == ENOTSUP ? ENOENT : errno;
        return nullptr;
    }
    return acl_get_link_np(host, type);
}

static int acl_set(const char *path, bool follow, acl_type_t type, acl_t acl) {
    char host[PATH_MAX];
    return acl_host(path, follow, DARWIN_ACCESS_OWNER, host) ? acl_set_link_np(host, type, acl) : -1;
}

acl_t shim_acl_get_file(const char *path, acl_type_t type) {
    return acl_get(path, true, type);
}
DARWIN_SHIM(acl_get_file)

acl_t shim_acl_get_link_np(const char *path, acl_type_t type) {
    return acl_get(path, false, type);
}
DARWIN_SHIM(acl_get_link_np)

static acl_t shim_acl_get_fd_np(int fd, acl_type_t type) {
    if (darwin_vfd_is_virtual(fd)) {
        errno = ENOENT;
        return nullptr;
    }
    return darwin_fd_visible(fd) ? acl_get_fd_np(fd, type) : nullptr;
}
DARWIN_SHIM(acl_get_fd_np)

static acl_t shim_acl_get_fd(int fd) {
    return shim_acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_get_fd)

int shim_acl_set_fd_np(int fd, acl_t acl, acl_type_t type) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-xattr", &node)) {
        return -1;
    }
    if (darwin_vfd_is_virtual(fd)) {
        errno = ENOTSUP;
        return -1;
    }
    return acl_set_fd_np(fd, acl, type);
}
DARWIN_SHIM(acl_set_fd_np)

int shim_acl_set_fd(int fd, acl_t acl) {
    return shim_acl_set_fd_np(fd, acl, ACL_TYPE_EXTENDED);
}
DARWIN_SHIM(acl_set_fd)

int shim_acl_set_file(const char *path, acl_type_t type, acl_t acl) {
    return acl_set(path, true, type, acl);
}
DARWIN_SHIM(acl_set_file)

int shim_acl_set_link_np(const char *path, acl_type_t type, acl_t acl) {
    return acl_set(path, false, type, acl);
}
DARWIN_SHIM(acl_set_link_np)

int shim_acl_delete_def_file(const char *path) {
    char host[PATH_MAX];
    return acl_host(path, true, DARWIN_ACCESS_OWNER, host) ? acl_delete_def_file(host) : errno == ENOTSUP ? 0 : -1;
}
DARWIN_SHIM(acl_delete_def_file)
