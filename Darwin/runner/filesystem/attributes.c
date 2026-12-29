#include "runner/filesystem/descriptors.h"
#include "runner/filesystem/filesystem.h"

#include "runner/filesystem/root.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#ifdef DARWIN_WORKER
#include "worker/terminal.h"
#endif

// MARK: - Attribute lists

typedef enum {
    COMMON_ATTRIBUTE,
    VOLUME_ATTRIBUTE,
    DIRECTORY_ATTRIBUTE,
    FILE_ATTRIBUTE,
    EXTENDED_ATTRIBUTE,
    ATTRIBUTE_GROUPS,
} attribute_group;

// Where the buffer has the attribute, or 0.
static size_t attribute_offset(const struct attrlist *request, uint32_t options, const void *buffer, size_t size,
                               attribute_group group, attrgroup_t attribute) {
    static const uint8_t common_sizes[] = {
        sizeof(attrreference_t), // ATTR_CMN_NAME
        sizeof(dev_t),           // ATTR_CMN_DEVID
        sizeof(fsid_t),          // ATTR_CMN_FSID
        sizeof(fsobj_type_t),    // ATTR_CMN_OBJTYPE
        sizeof(fsobj_tag_t),     // ATTR_CMN_OBJTAG
        sizeof(fsobj_id_t),      // ATTR_CMN_OBJID
        sizeof(fsobj_id_t),      // ATTR_CMN_OBJPERMANENTID
        sizeof(fsobj_id_t),      // ATTR_CMN_PAROBJID
        sizeof(text_encoding_t), // ATTR_CMN_SCRIPT
        sizeof(struct timespec), // ATTR_CMN_CRTIME
        sizeof(struct timespec), // ATTR_CMN_MODTIME
        sizeof(struct timespec), // ATTR_CMN_CHGTIME
        sizeof(struct timespec), // ATTR_CMN_ACCTIME
        sizeof(struct timespec), // ATTR_CMN_BKUPTIME
        32,                      // ATTR_CMN_FNDRINFO
        sizeof(uid_t),           // ATTR_CMN_OWNERID
        sizeof(gid_t),           // ATTR_CMN_GRPID
        sizeof(uint32_t),        // ATTR_CMN_ACCESSMASK
        sizeof(uint32_t),        // ATTR_CMN_FLAGS
        sizeof(uint32_t),        // ATTR_CMN_GEN_COUNT / NAMEDATTRCOUNT
        sizeof(attrreference_t), // ATTR_CMN_DOCUMENT_ID / NAMEDATTRLIST
        sizeof(uint32_t),        // ATTR_CMN_USERACCESS
        sizeof(attrreference_t), // ATTR_CMN_EXTENDED_SECURITY
        16,                      // ATTR_CMN_UUID
        16,                      // ATTR_CMN_GRPUUID
        sizeof(uint64_t),        // ATTR_CMN_FILEID
        sizeof(uint64_t),        // ATTR_CMN_PARENTID
        sizeof(attrreference_t), // ATTR_CMN_FULLPATH
        sizeof(struct timespec), // ATTR_CMN_ADDEDTIME
        sizeof(uint32_t),        // ATTR_CMN_ERROR
        sizeof(uint32_t),        // ATTR_CMN_DATA_PROTECT_FLAGS
    };
    static const uint8_t volume_sizes[] = {
        sizeof(uint32_t),        // ATTR_VOL_FSTYPE
        sizeof(uint32_t),        // ATTR_VOL_SIGNATURE
        sizeof(off_t),           // ATTR_VOL_SIZE
        sizeof(off_t),           // ATTR_VOL_SPACEFREE
        sizeof(off_t),           // ATTR_VOL_SPACEAVAIL
        sizeof(off_t),           // ATTR_VOL_MINALLOCATION
        sizeof(off_t),           // ATTR_VOL_ALLOCATIONCLUMP
        sizeof(uint32_t),        // ATTR_VOL_IOBLOCKSIZE
        sizeof(uint32_t),        // ATTR_VOL_OBJCOUNT
        sizeof(uint32_t),        // ATTR_VOL_FILECOUNT
        sizeof(uint32_t),        // ATTR_VOL_DIRCOUNT
        sizeof(uint32_t),        // ATTR_VOL_MAXOBJCOUNT
        sizeof(attrreference_t), // ATTR_VOL_MOUNTPOINT
        sizeof(attrreference_t), // ATTR_VOL_NAME
        sizeof(uint32_t),        // ATTR_VOL_MOUNTFLAGS
        sizeof(attrreference_t), // ATTR_VOL_MOUNTEDDEVICE
    };
    static const uint8_t directory_sizes[] = {
        sizeof(uint32_t), // ATTR_DIR_LINKCOUNT
        sizeof(uint32_t), // ATTR_DIR_ENTRYCOUNT
        sizeof(uint32_t), // ATTR_DIR_MOUNTSTATUS
        sizeof(off_t),    // ATTR_DIR_ALLOCSIZE
        sizeof(uint32_t), // ATTR_DIR_IOBLOCKSIZE
        sizeof(off_t),    // ATTR_DIR_DATALENGTH
    };
    static const uint8_t file_sizes[] = {
        sizeof(uint32_t),        // ATTR_FILE_LINKCOUNT
        sizeof(off_t),           // ATTR_FILE_TOTALSIZE
        sizeof(off_t),           // ATTR_FILE_ALLOCSIZE
        sizeof(uint32_t),        // ATTR_FILE_IOBLOCKSIZE
        sizeof(uint32_t),        // ATTR_FILE_CLUMPSIZE
        sizeof(uint32_t),        // ATTR_FILE_DEVTYPE
        sizeof(uint32_t),        // ATTR_FILE_FILETYPE
        sizeof(uint32_t),        // ATTR_FILE_FORKCOUNT
        sizeof(attrreference_t), // ATTR_FILE_FORKLIST
        sizeof(off_t),           // ATTR_FILE_DATALENGTH
        sizeof(off_t),           // ATTR_FILE_DATAALLOCSIZE
        sizeof(extentrecord),    // ATTR_FILE_DATAEXTENTS
        sizeof(off_t),           // ATTR_FILE_RSRCLENGTH
        sizeof(off_t),           // ATTR_FILE_RSRCALLOCSIZE
        sizeof(extentrecord),    // ATTR_FILE_RSRCEXTENTS
    };
    static const uint8_t extended_sizes[] = {
        0,                       // Unused
        0,                       // Unused
        sizeof(attrreference_t), // ATTR_CMNEXT_RELPATH
        sizeof(off_t),           // ATTR_CMNEXT_PRIVATESIZE
        sizeof(uint64_t),        // ATTR_CMNEXT_LINKID
        sizeof(attrreference_t), // ATTR_CMNEXT_NOFIRMLINKPATH
    };

    static const struct {
        const uint8_t *sizes;
        unsigned count;
    } groups[ATTRIBUTE_GROUPS] = {
        [COMMON_ATTRIBUTE] = {common_sizes, sizeof(common_sizes)},
        [VOLUME_ATTRIBUTE] = {volume_sizes, sizeof(volume_sizes)},
        [DIRECTORY_ATTRIBUTE] = {directory_sizes, sizeof(directory_sizes)},
        [FILE_ATTRIBUTE] = {file_sizes, sizeof(file_sizes)},
        [EXTENDED_ATTRIBUTE] = {extended_sizes, sizeof(extended_sizes)},
    };

    if (group == EXTENDED_ATTRIBUTE && (options & FSOPT_ATTR_CMN_EXTENDED) == 0) {
        return 0;
    }
    uint32_t total;
    if (size < sizeof(total)) {
        return 0;
    }
    memcpy(&total, buffer, sizeof(total));
    size_t offset = sizeof(total);
    attribute_set_t present = {request->commonattr, request->volattr, request->dirattr, request->fileattr,
                               request->forkattr};
    if ((present.commonattr & ATTR_CMN_RETURNED_ATTRS) != 0) {
        if (offset + sizeof(present) > MIN(total, size)) {
            return 0;
        }
        memcpy(&present, (const char *)buffer + offset, sizeof(present));
        offset += sizeof(present);
    }
    const attrgroup_t returned[ATTRIBUTE_GROUPS] = {present.commonattr, present.volattr, present.dirattr,
                                                    present.fileattr, present.forkattr};
    if ((returned[group] & attribute) == 0) {
        return 0;
    }
    for (attribute_group earlier = COMMON_ATTRIBUTE; earlier <= group; ++earlier) {
        for (unsigned bit = 0; bit < groups[earlier].count; ++bit) {
            if (earlier == group && 1u << bit == attribute) {
                size_t length = groups[group].sizes[bit];
                return offset + length > MIN(total, size) ? 0 : offset;
            }
            if ((returned[earlier] & 1u << bit) != 0) {
                bool document_id = earlier == COMMON_ATTRIBUTE && bit == 20 && (options & FSOPT_ATTR_CMN_EXTENDED) != 0;
                offset += document_id ? sizeof(uint32_t) : groups[earlier].sizes[bit];
            }
        }
    }
    return 0;
}

// Replaces the string of the attribute at `offset`, unless that is 0.
static void replace_string(void *buffer, size_t size, size_t offset, const char *string) {
    if (offset == 0) {
        return;
    }
    uint32_t total;
    memcpy(&total, buffer, sizeof(total));
    attrreference_t ref;
    memcpy(&ref, (const char *)buffer + offset, sizeof(ref));
    if (ref.attr_dataoffset <= 0) {
        return;
    }
    size_t target = offset + (size_t)ref.attr_dataoffset;
    size_t length = strlen(string) + 1;
    size_t old_padded = (ref.attr_length + 3u) & ~3u;
    size_t new_padded = (length + 3u) & ~3u;
    size_t aligned_total = (total + 3u) & ~3u;
    if (length <= ref.attr_length || target + old_padded == aligned_total) {
        if (target + old_padded == aligned_total && new_padded > old_padded) {
            total = (uint32_t)(target + length);
            memcpy(buffer, &total, sizeof(total));
        }
    } else {
        target = aligned_total;
        ref.attr_dataoffset = (int32_t)(target - offset);
        total = (uint32_t)(target + length);
        memcpy(buffer, &total, sizeof(total));
    }
    ref.attr_length = (uint32_t)length;
    memcpy((char *)buffer + offset, &ref, sizeof(ref));
    if (target < size) {
        strlcpy((char *)buffer + target, string, size - target);
    }
}

static void attributes_set_owner(const struct attrlist *request, uint32_t options, const darwin_node *node, int fd,
                                 void *buffer, size_t size) {
    const attrgroup_t wanted = ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS;
    struct stat info;
    if ((request->commonattr & wanted) == 0 || darwin_node_ops(node)->stat(node, fd, &info) != 0) {
        return;
    }

    const struct {
        attrgroup_t attribute;
        uint32_t value;
    } values[] = {
        {ATTR_CMN_OWNERID, info.st_uid},
        {ATTR_CMN_GRPID, info.st_gid},
        {ATTR_CMN_ACCESSMASK, info.st_mode},
        {ATTR_CMN_FLAGS, info.st_flags},
    };

    for (size_t i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        size_t offset = (request->commonattr & values[i].attribute) == 0
                            ? 0
                            : attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, values[i].attribute);
        if (offset != 0) {
            memcpy((char *)buffer + offset, &values[i].value, sizeof(values[i].value));
        }
    }
}

// Replaces what the volume knows with what the process sees.
static void attributes_strip_root(const struct attrlist *request, uint32_t options, darwin_node *node, void *buffer,
                                  size_t size) {
    if ((request->volattr & (ATTR_VOL_MOUNTPOINT | ATTR_VOL_MOUNTEDDEVICE)) != 0) {
        struct statfs info;
        if (darwin_node_statfs(node, &info) == 0) {
            replace_string(buffer, size,
                           attribute_offset(request, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTPOINT),
                           info.f_mntonname);
            replace_string(buffer, size,
                           attribute_offset(request, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTEDDEVICE),
                           info.f_mntfromname);
        }
    }
    darwin_root_strip(node->guest);
    replace_string(buffer, size, attribute_offset(request, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_FULLPATH),
                   guest_display(node->guest));
    replace_string(buffer, size,
                   attribute_offset(request, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_NOFIRMLINKPATH),
                   guest_display(node->guest));
}

static void path_to_host(void *buffer, size_t size, size_t offset) {
    attrreference_t ref;
    if (offset == 0) {
        return;
    }
    memcpy(&ref, (const char *)buffer + offset, sizeof(ref));
    size_t start = offset + (size_t)ref.attr_dataoffset;
    char host[PATH_MAX];
    if (start + ref.attr_length <= size && darwin_guest_path_alias((const char *)buffer + start, host)) {
        replace_string(buffer, size, offset, host);
    }
}

void darwin_attributes_to_host(const void *list, uint32_t options, void *buffer, size_t size) {
    path_to_host(buffer, size, attribute_offset(list, options, buffer, size, COMMON_ATTRIBUTE, ATTR_CMN_FULLPATH));
    path_to_host(buffer, size, attribute_offset(list, options, buffer, size, VOLUME_ATTRIBUTE, ATTR_VOL_MOUNTPOINT));
    path_to_host(buffer, size,
                 attribute_offset(list, options, buffer, size, EXTENDED_ATTRIBUTE, ATTR_CMNEXT_NOFIRMLINKPATH));
}

int shim_fgetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    const struct attrlist *request = list;
    bool need_path =
        (request->commonattr & (ATTR_CMN_NAME | ATTR_CMN_FULLPATH)) != 0 || request->volattr != 0 ||
        ((options & FSOPT_ATTR_CMN_EXTENDED) != 0 && (request->forkattr & ATTR_CMNEXT_NOFIRMLINKPATH) != 0);
    if (!darwin_fd_find(fd, &node, need_path) ||
        darwin_node_ops(&node)->get_attributes(&node, fd, list, buffer, size, options) != 0) {
        return -1;
    }
    if (node.mount != nullptr) {
        attributes_set_owner(request, options, &node, fd, buffer, size);
    }
    if (need_path && node.mount != nullptr) {
        attributes_strip_root(request, options, &node, buffer, size);
    }
    return 0;
}
DARWIN_SHIM(fgetattrlist)

int shim_getattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, unsigned long options) {
    DARWIN_NODE(node);
    if (!darwin_node_resolve_at(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, &node) ||
        !darwin_node_permits(&node, DARWIN_ACCESS_READ)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    if (darwin_node_ops(&node)->get_attributes(&node, -1, list, buffer, size, (uint32_t)options) != 0) {
        return -1;
    }
    attributes_set_owner(list, (uint32_t)options, &node, -1, buffer, size);
    attributes_strip_root(list, (uint32_t)options, &node, buffer, size);
    return 0;
}
DARWIN_SHIM(getattrlistat)

int shim_getattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_getattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(getattrlist)

// Replaces what the kernel knows about the entries with what the process sees.
static void entries_translate(int fd, const struct attrlist *list, char *buffer, int count, uint64_t options) {
    struct attrlist request = *list;
    request.commonattr &= ~(attrgroup_t)ATTR_CMN_ERROR;
    for (char *target = buffer; count > 0; --count) {
        uint32_t length;
        memcpy(&length, target, sizeof(length));
        size_t offset = attribute_offset(list, (uint32_t)options, target, length, COMMON_ATTRIBUTE, ATTR_CMN_NAME);
        attrreference_t name;
        memcpy(&name, target + offset, sizeof(name));
        char *entry = offset != 0 ? malloc(length) : nullptr;
        uint32_t total = 0;
        if (entry != nullptr && shim_getattrlistat(fd, target + offset + name.attr_dataoffset, &request, entry, length,
                                                   options | FSOPT_NOFOLLOW) == 0) {
            memcpy(&total, entry, sizeof(total));
        }
        if (total != 0 && total <= length) {
            memcpy(target + sizeof(length), entry + sizeof(length), total - sizeof(length));
        }
        free(entry);
        target += length;
    }
}

static int entries_read(int fd, const struct attrlist *list, char *buffer, size_t size, uint64_t options) {
    if ((list->commonattr & ATTR_CMN_NAME) == 0 || (list->commonattr & ATTR_CMN_RETURNED_ATTRS) == 0) {
        errno = EINVAL;
        return -1;
    }
    int saved = errno;
    char entries[4096];
    size_t used = 0;
    int count = 0;
    // Of the entry that comes next.
    off_t position;
    ssize_t length;
    while ((length = darwin_vfd_getdirentries(fd, entries, sizeof(entries), &position)) > 0) {
        const struct dirent *entry;
        for (ssize_t offset = 0; offset < length; offset += entry->d_reclen, position = (off_t)entry->d_seekoff) {
            entry = (const struct dirent *)(entries + offset);
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            size_t left = size - used;
            uint32_t total = 0;
            errno = ERANGE;
            if (left > sizeof(total) && shim_getattrlistat(fd, entry->d_name, (void *)list, buffer + used, left,
                                                           options | FSOPT_NOFOLLOW) == 0) {
                memcpy(&total, buffer + used, sizeof(total));
                total = (total + 7u) & ~7u;
                errno = ERANGE;
            } else if (errno == ENOENT) {
                continue;
            }
            if (total == 0 || total > left) {
                int error = errno;
                darwin_vfd_lseek(fd, position, SEEK_SET);
                errno = count > 0 ? saved : error;
                return count > 0 ? count : -1;
            }
            memcpy(buffer + used, &total, sizeof(total));
            used += total;
            ++count;
        }
    }
    if (length < 0 && count == 0) {
        return -1;
    }
    errno = saved;
    return count;
}

static int shim_getattrlistbulk(int fd, void *list, void *buffer, size_t size, uint64_t options) {
    if (darwin_vfd_is_virtual(fd)) {
        return entries_read(fd, list, buffer, size, options);
    }
    int count = darwin_fd_visible(fd) ? getattrlistbulk(fd, list, buffer, size, options) : -1;
    if (count > 0) {
        entries_translate(fd, list, buffer, count, options);
    }
    return count;
}
DARWIN_SHIM(getattrlistbulk)

int shim_fsetattrlist(int fd, void *list, void *buffer, size_t size, unsigned int options) {
    DARWIN_NODE(node);
    return darwin_fd_writable(fd, "file-write-flags", &node)
               ? darwin_node_ops(&node)->set_attributes(&node, fd, list, buffer, size, options)
               : -1;
}
DARWIN_SHIM(fsetattrlist)

int shim_setattrlistat(int dirfd, const char *path, void *list, void *buffer, size_t size, uint32_t options) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, (options & FSOPT_NOFOLLOW) == 0, DARWIN_ACCESS_OWNER, &node)
               ? darwin_node_ops(&node)->set_attributes(&node, -1, list, buffer, size, options)
               : -1;
}
DARWIN_SHIM(setattrlistat)

int shim_setattrlist(const char *path, void *list, void *buffer, size_t size, unsigned int options) {
    return shim_setattrlistat(AT_FDCWD, path, list, buffer, size, options);
}
DARWIN_SHIM(setattrlist)

// MARK: - Owner and mode

static const uid_t keep_id = (uid_t)-1;

static int attr_change(const darwin_node *node, int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    const darwin_cred *cred = darwin_cred_current();
    bool root = cred->uid == 0;
    if (node->mount == nullptr) {
        if (set_mode) {
            return fchmod(fd, mode & ALLPERMS);
        }
        if (!root &&
            ((uid != keep_id && uid != cred->uid) || (gid != (gid_t)keep_id && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        return fchown(fd, keep_id, (gid_t)keep_id);
    }
    darwin_attr attr;
    darwin_meta_get(node->mount, fd, node->rel, &node->host, &attr);
    if (!root && cred->uid != attr.uid) {
        errno = EPERM;
        return -1;
    }
    if (set_mode) {
        if (!root && !S_ISDIR(attr.mode) && (mode & S_ISTXT) != 0) {
            errno = EFTYPE;
            return -1;
        }
        attr.mode = (attr.mode & S_IFMT) | (mode & ALLPERMS);
        if (!root && !darwin_cred_member(cred, attr.gid)) {
            attr.mode &= ~S_ISGID;
        }
    } else {
        if (!root && ((uid != keep_id && uid != attr.uid) ||
                      (gid != (gid_t)keep_id && gid != attr.gid && !darwin_cred_member(cred, gid)))) {
            errno = EPERM;
            return -1;
        }
        attr.uid = uid == keep_id ? attr.uid : uid;
        attr.gid = gid == (gid_t)keep_id ? attr.gid : gid;
        if (!root) {
            attr.mode &= ~(S_ISUID | S_ISGID);
        }
    }
#ifdef DARWIN_WORKER
    int error;
    if (terminal_set_mode(node->guest, attr.mode & ACCESSPERMS, &error)) {
        return error ? shim_fail(error) : 0;
    }
#endif
    return darwin_node_ops(node)->set_attr(node, fd, &attr);
}

static bool path_writable(int dirfd, const char *path, int flags, const char *operation, darwin_node *node) {
    if (!darwin_node_resolve_at_flags(dirfd, path, flags, node)) {
        return false;
    }
    if (!node->exists) {
        errno = ENOENT;
        return false;
    }
    return darwin_node_writable(node, operation);
}

static int file_attr_change(int fd, bool set_mode, mode_t mode, uid_t uid, gid_t gid) {
    DARWIN_NODE(node);
    const char *operation = set_mode ? "file-write-mode" : "file-write-owner";
#ifdef DARWIN_WORKER
    char terminal[PATH_MAX];
    if (terminal_slave_path(fd, terminal, sizeof(terminal))) {
        if (!darwin_namespace_resolve(&darwin_runtime, terminal, false, &node) ||
            !darwin_node_writable(&node, operation)) {
            return -1;
        }
        return attr_change(&node, -1, set_mode, mode, uid, gid);
    }
#endif
    if (!darwin_fd_writable(fd, operation, &node)) {
        return -1;
    }
    return attr_change(&node, fd, set_mode, mode, uid, gid);
}

int shim_fchmod(int fd, mode_t mode) {
    return file_attr_change(fd, true, mode, keep_id, (gid_t)keep_id);
}
DARWIN_SHIM(fchmod)

int shim_fchown(int fd, uid_t owner, gid_t group) {
    return file_attr_change(fd, false, 0, owner, group);
}
DARWIN_SHIM(fchown)

int shim_fchmodat(int dirfd, const char *path, mode_t mode, int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-mode", &node)) {
        return -1;
    }
    return attr_change(&node, -1, true, mode, keep_id, (gid_t)keep_id);
}
DARWIN_SHIM(fchmodat)

int shim_chmod(const char *path, mode_t mode) {
    return shim_fchmodat(AT_FDCWD, path, mode, 0);
}
DARWIN_SHIM(chmod)

int shim_lchmod(const char *path, mode_t mode) {
    return shim_fchmodat(AT_FDCWD, path, mode, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lchmod)

int shim_fchownat(int dirfd, const char *path, uid_t owner, gid_t group, int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-owner", &node)) {
        return -1;
    }
    return attr_change(&node, -1, false, 0, owner, group);
}
DARWIN_SHIM(fchownat)

int shim_chown(const char *path, uid_t owner, gid_t group) {
    return shim_fchownat(AT_FDCWD, path, owner, group, 0);
}
DARWIN_SHIM(chown)

int shim_lchown(const char *path, uid_t owner, gid_t group) {
    return shim_fchownat(AT_FDCWD, path, owner, group, AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lchown)

int shim_chmodx_np(const char *path, filesec_t security) {
    (void)path;
    (void)security;
    errno = ENOTSUP;
    return -1;
}
DARWIN_SHIM(chmodx_np)

int shim_fchmodx_np(int fd, filesec_t security) {
    (void)fd;
    (void)security;
    errno = ENOTSUP;
    return -1;
}
DARWIN_SHIM(fchmodx_np)

// MARK: - Times

static bool times_permitted(darwin_node *node, int fd, const struct timespec times[2]) {
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid == 0 || node->mount == nullptr) {
        return true;
    }
    darwin_attr attr;
    darwin_meta_get(node->mount, fd, node->rel, &node->host, &attr);
    if (cred->uid == attr.uid) {
        return true;
    }
    bool now = times == nullptr || (times[0].tv_nsec == UTIME_NOW && times[1].tv_nsec == UTIME_NOW);
    if (now && darwin_cred_permits(cred, &attr, W_OK, true)) {
        return true;
    }
    errno = now ? EACCES : EPERM;
    return false;
}

int shim_futimens(int fd, const struct timespec times[2]) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-times", &node) || !times_permitted(&node, fd, times)) {
        return -1;
    }
    return darwin_node_ops(&node)->set_times(&node, fd, times);
}
DARWIN_SHIM(futimens)

static const struct timespec *timespecs_from(const struct timeval times[2], struct timespec out[2]) {
    if (times == nullptr) {
        return nullptr;
    }
    for (int index = 0; index < 2; ++index) {
        out[index] = (struct timespec){.tv_sec = times[index].tv_sec, .tv_nsec = (long)times[index].tv_usec * 1000};
    }
    return out;
}

int shim_futimes(int fd, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_futimens(fd, timespecs_from(times, converted));
}
DARWIN_SHIM(futimes)

int shim_utimensat(int dirfd, const char *path, const struct timespec times[2], int flags) {
    DARWIN_NODE(node);
    if (!path_writable(dirfd, path, flags, "file-write-times", &node) || !times_permitted(&node, -1, times)) {
        return -1;
    }
    return darwin_node_ops(&node)->set_times(&node, -1, times);
}
DARWIN_SHIM(utimensat)

int shim_utimes(const char *path, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_utimensat(AT_FDCWD, path, timespecs_from(times, converted), 0);
}
DARWIN_SHIM(utimes)

int shim_lutimes(const char *path, const struct timeval times[2]) {
    struct timespec converted[2];
    return shim_utimensat(AT_FDCWD, path, timespecs_from(times, converted), AT_SYMLINK_NOFOLLOW);
}
DARWIN_SHIM(lutimes)

int shim_utime(const char *path, const struct utimbuf *times) {
    struct timespec converted[2];
    if (times != nullptr) {
        converted[0] = (struct timespec){.tv_sec = times->actime};
        converted[1] = (struct timespec){.tv_sec = times->modtime};
    }
    return shim_utimensat(AT_FDCWD, path, times == nullptr ? nullptr : converted, 0);
}
DARWIN_SHIM(utime)

// MARK: - Flags

int shim_fchflags(int fd, unsigned int flags) {
    DARWIN_NODE(node);
    if (!darwin_fd_writable(fd, "file-write-flags", &node)) {
        return -1;
    }
    const darwin_cred *cred = darwin_cred_current();
    if (cred->uid != 0 && node.mount != nullptr) {
        darwin_attr attr;
        darwin_meta_get(node.mount, fd, node.rel, &node.host, &attr);
        if (cred->uid != attr.uid) {
            errno = EPERM;
            return -1;
        }
    }
    return darwin_node_ops(&node)->set_flags(&node, fd, flags);
}
DARWIN_SHIM(fchflags)

static int flags_change(int dirfd, const char *path, bool follow, unsigned int flags) {
    DARWIN_NODE(node);
    return darwin_node_lookup(dirfd, path, follow, DARWIN_ACCESS_OWNER, &node)
               ? darwin_node_ops(&node)->set_flags(&node, -1, flags)
               : -1;
}

int shim_chflags(const char *path, unsigned int flags) {
    return flags_change(AT_FDCWD, path, true, flags);
}
DARWIN_SHIM(chflags)

int shim_lchflags(const char *path, unsigned int flags) {
    return flags_change(AT_FDCWD, path, false, flags);
}
DARWIN_SHIM(lchflags)

int shim_fchflagsat(int dirfd, const char *path, uint32_t flags, int at_flags) {
    return flags_change(dirfd, path, (at_flags & AT_SYMLINK_NOFOLLOW) == 0, flags);
}
DARWIN_SHIM(fchflagsat)
