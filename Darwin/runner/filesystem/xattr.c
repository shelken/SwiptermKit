#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/vfd.h"
#include "runner/sandbox/sandbox.h"
#include "runner/shim.h"
#include "shared/fs_client.h"
#include "shared/volume.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/kauth.h>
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
    return changing || (darwin_sandbox_permits("file-read-xattr", node, node->host.st_mode) &&
                        darwin_node_access(node, R_OK, true) == 0);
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

enum : size_t {
    FILESEC_MAX_SIZE = KAUTH_FILESEC_SIZE(KAUTH_ACL_MAX_ENTRIES),
};

static bool filesec_convert(struct kauth_filesec *fsec, size_t size, bool to_disk) {
    if (!KAUTH_FILESEC_VALID(size) || size > FILESEC_MAX_SIZE) {
        return false;
    }
    uint32_t magic = to_disk ? fsec->fsec_magic : ntohl(fsec->fsec_magic);
    uint32_t count = to_disk ? fsec->fsec_entrycount : ntohl(fsec->fsec_entrycount);
    if (magic != KAUTH_FILESEC_MAGIC) {
        return false;
    }
    if (count != KAUTH_FILESEC_NOACL && (count > KAUTH_ACL_MAX_ENTRIES || size != KAUTH_FILESEC_SIZE(count))) {
        return false;
    }
    if (count == KAUTH_FILESEC_NOACL && size != KAUTH_FILESEC_SIZE(0)) {
        return false;
    }
    fsec->fsec_magic = to_disk ? htonl(magic) : magic;
    fsec->fsec_entrycount = to_disk ? htonl(count) : count;
    fsec->fsec_flags = to_disk ? htonl(fsec->fsec_flags) : ntohl(fsec->fsec_flags);
    if (count != KAUTH_FILESEC_NOACL) {
        for (uint32_t i = 0; i < count; ++i) {
            fsec->fsec_ace[i].ace_flags =
                to_disk ? htonl(fsec->fsec_ace[i].ace_flags) : ntohl(fsec->fsec_ace[i].ace_flags);
            fsec->fsec_ace[i].ace_rights =
                to_disk ? htonl(fsec->fsec_ace[i].ace_rights) : ntohl(fsec->fsec_ace[i].ace_rights);
        }
    }
    return true;
}

static bool filesec_is_empty(const struct kauth_filesec *fsec) {
    static const guid_t none = {};
    return (fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) &&
           memcmp(&fsec->fsec_owner, &none, sizeof(none)) == 0 && memcmp(&fsec->fsec_group, &none, sizeof(none)) == 0;
}

ssize_t darwin_image_get_filesec(const darwin_node *node, uint64_t ino, void *buffer, size_t size) {
    uint8_t raw[FILESEC_MAX_SIZE];
    apfs_ino_t target = ino != 0 ? ino : node->ino;
    ssize_t length = fs_client_getxattr(node->mount->options.image, target, KAUTH_FILESEC_XATTR, raw, sizeof(raw), 0);
    if (length == -ENOATTR) {
        return 0;
    }
    if (length < 0) {
        errno = -(int)length;
        return -1;
    }
    if (!filesec_convert((struct kauth_filesec *)raw, (size_t)length, false)) {
        errno = EIO;
        return -1;
    }
    if (buffer != nullptr && size >= (size_t)length) {
        memcpy(buffer, raw, (size_t)length);
    }
    return length;
}

int darwin_image_set_filesec(const darwin_node *node, const void *security, size_t size) {
    if ((node->mount->options.flags & MNT_RDONLY) != 0) {
        errno = EROFS;
        return -1;
    }
    fs_client *client = node->mount->options.image;
    uint8_t raw[FILESEC_MAX_SIZE];
    struct kauth_filesec *fsec = (struct kauth_filesec *)raw;
    if (security == nullptr || security == _FILESEC_REMOVE_ACL) {
        memset(fsec, 0, KAUTH_FILESEC_SIZE(0));
        fsec->fsec_magic = KAUTH_FILESEC_MAGIC;
        fsec->fsec_entrycount = KAUTH_FILESEC_NOACL;
        size = KAUTH_FILESEC_SIZE(0);
    } else {
        if (!KAUTH_FILESEC_VALID(size) || size > FILESEC_MAX_SIZE) {
            errno = EINVAL;
            return -1;
        }
        memcpy(raw, security, size);
        if (fsec->fsec_magic != KAUTH_FILESEC_MAGIC) {
            errno = EINVAL;
            return -1;
        }
        if (fsec->fsec_entrycount == 0) {
            if (size != KAUTH_FILESEC_SIZE(0)) {
                errno = EINVAL;
                return -1;
            }
            fsec->fsec_entrycount = KAUTH_FILESEC_NOACL;
        }
    }
    static const guid_t none = {};
    bool missing_owner = memcmp(&fsec->fsec_owner, &none, sizeof(none)) == 0;
    bool missing_group = memcmp(&fsec->fsec_group, &none, sizeof(none)) == 0;
    if (missing_owner || missing_group) {
        uint8_t existing[FILESEC_MAX_SIZE];
        ssize_t existing_len = darwin_image_get_filesec(node, 0, existing, sizeof(existing));
        if (existing_len > 0) {
            const struct kauth_filesec *old = (const struct kauth_filesec *)existing;
            if (missing_owner) {
                fsec->fsec_owner = old->fsec_owner;
            }
            if (missing_group) {
                fsec->fsec_group = old->fsec_group;
            }
        }
    }
    if (filesec_is_empty(fsec)) {
        int err = fs_client_removexattr(client, node->ino, KAUTH_FILESEC_XATTR);
        if (err != 0 && err != -ENOATTR) {
            errno = -err;
            return -1;
        }
        return 0;
    }
    if (!filesec_convert(fsec, size, true)) {
        errno = EINVAL;
        return -1;
    }
    int err = fs_client_setxattr(client, node->ino, KAUTH_FILESEC_XATTR, raw, size, 0, 0);
    if (err != 0) {
        errno = -err;
        return -1;
    }
    return 0;
}

static acl_t image_acl_get(const darwin_node *node, acl_type_t type) {
    if (type != ACL_TYPE_EXTENDED) {
        errno = EINVAL;
        return nullptr;
    }
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t length = darwin_image_get_filesec(node, 0, raw, sizeof(raw));
    if (length < 0) {
        return nullptr;
    }
    const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
    if (length == 0 || fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
        errno = ENOENT;
        return nullptr;
    }
    return acl_copy_int_native(raw);
}

static int image_acl_set(const darwin_node *node, acl_type_t type, acl_t acl) {
    if (type != ACL_TYPE_EXTENDED || acl == nullptr) {
        errno = EINVAL;
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && cred->uid != node->host.st_uid) {
        errno = EPERM;
        return -1;
    }
    ssize_t size = acl_size(acl);
    if (size < (ssize_t)KAUTH_FILESEC_SIZE(0) || size > (ssize_t)FILESEC_MAX_SIZE) {
        errno = EINVAL;
        return -1;
    }
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t copied = acl_copy_ext_native(raw, acl, size);
    if (copied < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
        errno = EINVAL;
        return -1;
    }
    return darwin_image_set_filesec(node, raw, (size_t)copied);
}

int darwin_node_copy_filesec(const darwin_node *from, int from_fd, const darwin_node *to, int to_fd) {
    uint8_t raw[FILESEC_MAX_SIZE];
    ssize_t length = 0;
    if (!darwin_node_ops(from)->host_files) {
        length = darwin_image_get_filesec(from, 0, raw, sizeof(raw));
        if (length <= 0) {
            return (int)length;
        }
    } else {
        char host[PATH_MAX];
        acl_t acl = from_fd >= 0                                        ? acl_get_fd_np(from_fd, ACL_TYPE_EXTENDED)
                    : darwin_node_ops(from)->host_path(from, host) == 0 ? acl_get_link_np(host, ACL_TYPE_EXTENDED)
                                                                        : nullptr;
        if (acl == nullptr) {
            return errno == ENOENT || errno == ENOTSUP ? 0 : -1;
        }
        ssize_t size = acl_size(acl);
        length = size > 0 && size <= (ssize_t)FILESEC_MAX_SIZE ? acl_copy_ext_native(raw, acl, size) : -1;
        acl_free(acl);
        if (length < (ssize_t)KAUTH_FILESEC_SIZE(0)) {
            errno = EINVAL;
            return -1;
        }
    }
    if (!darwin_node_ops(to)->host_files) {
        return darwin_image_set_filesec(to, raw, (size_t)length);
    }
    const struct kauth_filesec *fsec = (const struct kauth_filesec *)raw;
    if (fsec->fsec_entrycount == 0 || fsec->fsec_entrycount == KAUTH_FILESEC_NOACL) {
        return 0;
    }
    acl_t acl = acl_copy_int_native(raw);
    if (acl == nullptr) {
        return -1;
    }
    char host[PATH_MAX];
    int result = to_fd >= 0                                      ? acl_set_fd_np(to_fd, acl, ACL_TYPE_EXTENDED)
                 : darwin_node_ops(to)->host_path(to, host) == 0 ? acl_set_link_np(host, ACL_TYPE_EXTENDED, acl)
                                                                 : -1;
    int saved = errno;
    acl_free(acl);
    errno = saved;
    return result;
}

static acl_t acl_get(const char *path, bool follow, acl_type_t type) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, follow, DARWIN_ACCESS_READ, &node)) {
        return nullptr;
    }
    if (!node.exists) {
        errno = ENOENT;
        return nullptr;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_get(&node, type);
    }
    char host[PATH_MAX];
    if (darwin_node_ops(&node)->host_path(&node, host) != 0) {
        errno = errno == ENOTSUP ? ENOENT : errno;
        return nullptr;
    }
    return acl_get_link_np(host, type);
}

static int acl_set(const char *path, bool follow, acl_type_t type, acl_t acl) {
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, follow, DARWIN_ACCESS_OWNER, &node)) {
        return -1;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_set(&node, type, acl);
    }
    char host[PATH_MAX];
    return darwin_node_ops(&node)->host_path(&node, host) == 0 ? acl_set_link_np(host, type, acl) : -1;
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
    DARWIN_NODE(node);
    if (!darwin_fd_find(fd, &node, !darwin_vfd_is_virtual(fd))) {
        return nullptr;
    }
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_get(&node, type);
    }
    return acl_get_fd_np(fd, type);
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
    if (!darwin_node_ops(&node)->host_files) {
        return image_acl_set(&node, type, acl);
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
    DARWIN_NODE(node);
    if (!darwin_node_lookup(AT_FDCWD, path, true, DARWIN_ACCESS_OWNER, &node)) {
        return -1;
    }
    if (!darwin_node_ops(&node)->host_files) {
        errno = ENOTSUP;
        return -1;
    }
    char host[PATH_MAX];
    return darwin_node_ops(&node)->host_path(&node, host) == 0 ? acl_delete_def_file(host) : -1;
}
DARWIN_SHIM(acl_delete_def_file)
