#include "LibSwiptermDarwin.h"
#include "apfs/apfs.h"
#include "control/data.h"
#include "control/files.h"
#include "shared/fs_protocol.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

// The iOS and macOS SDKs ship libarchive without headers.

struct archive;
struct archive_entry;
struct archive_entry_linkresolver;

enum {
    ARCHIVE_EOF = 1,
    ARCHIVE_OK = 0,
    ARCHIVE_WARN = -20,
};

extern struct archive *archive_read_new(void);
extern int archive_read_support_filter_all(struct archive *);
extern int archive_read_support_format_tar(struct archive *);
extern int archive_read_open_fd(struct archive *, int fd, size_t block_size);
extern int archive_read_next_header(struct archive *, struct archive_entry **);
extern int archive_read_data_block(struct archive *, const void **buffer, size_t *size, int64_t *offset);
extern int64_t archive_filter_bytes(struct archive *, int);
extern int archive_read_free(struct archive *);

extern struct archive *archive_write_new(void);
extern int archive_write_add_filter_gzip(struct archive *);
extern int archive_write_set_format_pax_restricted(struct archive *);
extern int archive_write_set_format_option(struct archive *, const char *module, const char *option, const char *value);
extern int archive_write_open_fd(struct archive *, int fd);
extern int archive_write_header(struct archive *, struct archive_entry *);
extern ssize_t archive_write_data(struct archive *, const void *, size_t);
extern int archive_write_close(struct archive *);
extern int archive_write_free(struct archive *);

extern int archive_format(struct archive *);
extern const char *archive_error_string(struct archive *);

extern struct archive_entry *archive_entry_new(void);
extern void archive_entry_free(struct archive_entry *);
extern const char *archive_entry_pathname(struct archive_entry *);
extern const char *archive_entry_hardlink(struct archive_entry *);
extern const char *archive_entry_symlink(struct archive_entry *);
extern mode_t archive_entry_mode(struct archive_entry *);
extern int64_t archive_entry_uid(struct archive_entry *);
extern int64_t archive_entry_gid(struct archive_entry *);
extern int64_t archive_entry_size(struct archive_entry *);
extern time_t archive_entry_mtime(struct archive_entry *);
extern long archive_entry_mtime_nsec(struct archive_entry *);
extern int archive_entry_mtime_is_set(struct archive_entry *);
extern void archive_entry_copy_stat(struct archive_entry *, const struct stat *);
extern void archive_entry_copy_pathname(struct archive_entry *, const char *);
extern void archive_entry_copy_symlink(struct archive_entry *, const char *);
extern void archive_entry_set_mode(struct archive_entry *, mode_t);
extern void archive_entry_set_size(struct archive_entry *, int64_t);
extern void archive_entry_set_mtime(struct archive_entry *, time_t, long);

extern struct archive_entry_linkresolver *archive_entry_linkresolver_new(void);
extern void archive_entry_linkresolver_set_strategy(struct archive_entry_linkresolver *, int format);
extern void archive_entry_linkresolver_free(struct archive_entry_linkresolver *);
extern void archive_entry_linkify(struct archive_entry_linkresolver *, struct archive_entry **,
                                  struct archive_entry **);

typedef struct {
    struct archive *archive;
    darwin_data *data;
    darwin_progress progress;
    // Of the content that is done.
    int64_t total;
    int64_t done;
    char **error_message;
} transfer;

enum { TRANSFER_BUFFER = 1 << 20 };

// These two set the message of the operation, which every error has where it is returned.

static int transfer_failed(const transfer *state, const char *path, int code) {
    darwin_set_error(state->error_message, "%s: %s", path, strerror(code));
    return code;
}

static int archive_failed(const transfer *state) {
    darwin_set_error(state->error_message, "%s", archive_error_string(state->archive));
    return EIO;
}

static int transfer_report(transfer *state) {
    double fraction = state->total > 0 ? (double)state->done / (double)state->total : 0;
    return darwin_progress_report(&state->progress, fraction < 0.99 ? fraction : 0.99, state->error_message);
}

static int transfer_open(transfer *state, const char *data_path, bool read_only,
                         swipterm_darwin_progress_handler progress, void *context) {
    int error =
        darwin_data_open(data_path, &(darwin_data_options){.read_only = read_only}, &state->data, state->error_message);
    state->progress = (darwin_progress){.data = state->data, .handler = progress, .context = context};
    return error;
}

// MARK: - Size

// APFS keeps the size of a directory's contents once asked to.
enum : unsigned long {
    APFSIOC_MAINTAIN_DIR_STATS = 0x80084A02,
    APFSIOC_GET_DIR_STATS_EXT = 0xC0284A20,
};

enum : uint64_t { APFS_DIR_STATS_FAST_PATH = 1 };

typedef struct {
    uint64_t flags;
    uint64_t reserved;
    uint64_t children;
    int64_t size;
    uint64_t generation;
} apfs_dir_stats;

static int size_maintain(const char *data_path) {
    uint64_t flags = 0;
    return fsctl(data_path, APFSIOC_MAINTAIN_DIR_STATS, &flags, 0) == 0 ? 0 : errno;
}

// iOS sandboxes deny system-fsctl for APFS directory stats (observed on iPadOS 27.2.1 24B156).
static bool fsctl_unavailable(int error) {
    return error == EPERM || error == EACCES || error == ENOTSUP;
}

enum : fsobj_type_t { ENTRY_REGULAR = 1, ENTRY_DIRECTORY = 2, ENTRY_SYMLINK = 5, ENTRY_FIFO = 7 };

enum {
    SIZE_BUFFER = 32 * 1024,
    SIZE_IDENTITY = ATTR_CMN_DEVID | ATTR_CMN_FILEID,
    SIZE_FILE_ATTRS = ATTR_FILE_LINKCOUNT | ATTR_FILE_DATALENGTH,
};

typedef struct {
    uint32_t length;
    attribute_set_t returned;
    uint32_t error;
    attrreference_t name;
    dev_t device;
    fsobj_type_t type;
    ino_t inode;

    union {
        uint32_t children;
        uint32_t links;
    };

    off_t size;
} __attribute__((packed)) size_entry;

typedef struct {
    CFMutableSetRef links;
    int64_t total;
    int64_t entries;
    char **error_message;
} size_scan;

static int size_file(size_scan *scan, dev_t device, ino_t inode, uint32_t links, off_t size) {
    if (links > 1) {
        uint64_t id[] = {(uint64_t)device, inode};
        CFDataRef key = CFDataCreate(nullptr, (const UInt8 *)id, sizeof(id));
        if (key == nullptr) {
            return ENOMEM;
        }
        if (CFSetContainsValue(scan->links, key)) {
            CFRelease(key);
            return 0;
        }
        CFSetAddValue(scan->links, key);
        CFRelease(key);
    }
    scan->total += size;
    return 0;
}

static int size_directory(size_scan *scan, int parent, const char *name) {
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return darwin_error(scan->error_message, "open", name, errno);
    }
    struct attrlist attrs = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_ERROR | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | SIZE_IDENTITY,
        .dirattr = ATTR_DIR_ENTRYCOUNT,
        .fileattr = SIZE_FILE_ATTRS,
    };
    char *buffer = malloc(SIZE_BUFFER);
    int error = buffer == nullptr ? ENOMEM : 0;
    while (error == 0) {
        int count = getattrlistbulk(fd, &attrs, buffer, SIZE_BUFFER, FSOPT_PACK_INVAL_ATTRS);
        if (count <= 0) {
            error = count < 0 ? errno : 0;
            break;
        }
        const char *cursor = buffer;
        for (int i = 0; i < count && error == 0; ++i) {
            const size_entry *entry = (const size_entry *)cursor;
            cursor += entry->length;
            if (entry->error || !(entry->returned.commonattr & ATTR_CMN_NAME)) {
                error = entry->error ? entry->error : EIO;
                break;
            }
            const char *child = (const char *)entry + offsetof(size_entry, name) + entry->name.attr_dataoffset;
            if (entry->type == ENTRY_DIRECTORY) {
                ++scan->entries;
                if (!(entry->returned.dirattr & ATTR_DIR_ENTRYCOUNT) || entry->children) {
                    error = size_directory(scan, fd, child);
                }
                continue;
            }
            if (entry->returned.commonattr & ATTR_CMN_OBJTYPE) {
                if (entry->type == ENTRY_FIFO) {
                    ++scan->entries;
                    continue;
                }
                if (entry->type != ENTRY_REGULAR && entry->type != ENTRY_SYMLINK) {
                    continue;
                }
                if ((entry->returned.commonattr & SIZE_IDENTITY) == SIZE_IDENTITY &&
                    entry->returned.fileattr == SIZE_FILE_ATTRS) {
                    ++scan->entries;
                    error = size_file(scan, entry->device, entry->inode, entry->links, entry->size);
                    continue;
                }
            }
            struct stat st;
            if (fstatat(fd, child, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                error = darwin_error(scan->error_message, "read", child, errno);
            } else if (S_ISDIR(st.st_mode)) {
                ++scan->entries;
                error = size_directory(scan, fd, child);
            } else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
                ++scan->entries;
                error = size_file(scan, st.st_dev, st.st_ino, st.st_nlink, st.st_size);
            } else if (S_ISFIFO(st.st_mode)) {
                ++scan->entries;
            }
        }
    }
    free(buffer);
    close(fd);
    return darwin_error(scan->error_message, "read", name, error);
}

static int tree_measure(const char *data_path, int64_t *size_out, int64_t *entries_out, char **error_message) {
    size_scan scan = {
        .links = CFSetCreateMutable(nullptr, 0, &kCFTypeSetCallBacks),
        .error_message = error_message,
    };
    if (scan.links == nullptr) {
        return darwin_error(error_message, "read", data_path, ENOMEM);
    }
    int error = size_directory(&scan, AT_FDCWD, data_path);
    CFRelease(scan.links);
    if (error == 0) {
        *size_out = scan.total;
        if (entries_out != nullptr) {
            *entries_out = scan.entries;
        }
    }
    return error;
}

static int tree_size(const char *data_path, int64_t *size_out, char **error_message) {
    return tree_measure(data_path, size_out, nullptr, error_message);
}

static int create_fakefs(const char *data_path, char **error_message) {
    if (mkdir(data_path, 0755) != 0) {
        return darwin_error(error_message, "create", data_path, errno);
    }
    int error = size_maintain(data_path);
    if (error != 0 && !fsctl_unavailable(error)) {
        rmdir(data_path);
        return darwin_error(error_message, "maintain the size of", data_path, error);
    }
    return 0;
}

static int create_apfs(const char *data_path, char **error_message) {
    int fd = open(data_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        return darwin_error(error_message, "create", data_path, errno);
    }
    apfs_format_options options = {.volume_name = "Data"};
    int error = -apfs_format(fd, &options);
    if (close(fd) != 0 && error == 0) {
        error = errno;
    }
    if (error != 0) {
        unlink(data_path);
    }
    return darwin_error(error_message, "format", data_path, error);
}

int swipterm_darwin_data_create(const char *data_path, swipterm_darwin_data_format format, char **error_message) {
    switch (format) {
    case SWIPTERM_DARWIN_DATA_FAKEFS:
        return create_fakefs(data_path, error_message);
    case SWIPTERM_DARWIN_DATA_APFS:
        return create_apfs(data_path, error_message);
    }
}

int swipterm_darwin_data_size(const char *data_path, int64_t *size_out, char **error_message) {
    struct stat info;
    if (stat(data_path, &info) != 0) {
        return darwin_error(error_message, "read the size of", data_path, errno);
    }
    if (S_ISREG(info.st_mode)) {
        *size_out = info.st_blocks * S_BLKSIZE;
        return 0;
    }
    apfs_dir_stats stats = {.flags = APFS_DIR_STATS_FAST_PATH};
    int error = fsctl(data_path, APFSIOC_GET_DIR_STATS_EXT, &stats, 0) == 0 ? 0 : errno;
    if (error == ENOTSUP) {
        error = size_maintain(data_path);
        if (error == 0) {
            stats = (apfs_dir_stats){.flags = APFS_DIR_STATS_FAST_PATH};
            error = fsctl(data_path, APFSIOC_GET_DIR_STATS_EXT, &stats, 0) == 0 ? 0 : errno;
        }
    }
    if (error != 0) {
        return fsctl_unavailable(error) ? tree_size(data_path, size_out, error_message)
                                        : darwin_error(error_message, "read the size of", data_path, error);
    }
    *size_out = stats.size;
    return 0;
}

// MARK: - Export

typedef struct {
    transfer transfer;
    struct archive_entry_linkresolver *links;
    void *buffer;
} data_export;

static int export_content(data_export *export, const darwin_node *node, const char *path) {
    transfer *state = &export->transfer;
    ssize_t length;
    for (off_t offset = 0;
         (length = darwin_node_ops(node)->read_at(node, export->buffer, TRANSFER_BUFFER, offset)) != 0;
         offset += length) {
        if (length < 0) {
            return transfer_failed(state, path, errno);
        }
        if (archive_write_data(state->archive, export->buffer, (size_t)length) < 0) {
            return archive_failed(state);
        }
        state->done += length;
        int error = transfer_report(state);
        if (error != 0) {
            return error;
        }
    }
    return 0;
}

static int export_file(data_export *export, const darwin_node *node, const char *path) {
    transfer *state = &export->transfer;
    struct stat info;
    if (darwin_node_ops(node)->stat(node, -1, &info) != 0) {
        return transfer_failed(state, path, errno);
    }
    info.st_flags = 0;
    char target[PATH_MAX];
    if (S_ISLNK(info.st_mode)) {
        ssize_t length = darwin_node_ops(node)->readlink(node, -1, target, sizeof(target) - 1);
        if (length < 0) {
            return transfer_failed(state, path, errno);
        }
        target[length] = '\0';
    }
    struct archive_entry *entry = archive_entry_new();
    archive_entry_copy_stat(entry, &info);
    archive_entry_copy_pathname(entry, path);
    if (S_ISLNK(info.st_mode)) {
        archive_entry_copy_symlink(entry, target);
    }
    struct archive_entry *deferred = nullptr;
    archive_entry_linkify(export->links, &entry, &deferred);
    int error = archive_write_header(state->archive, entry) < ARCHIVE_WARN ? archive_failed(state) : 0;
    if (error == 0 && S_ISREG(info.st_mode) && archive_entry_hardlink(entry) == nullptr) {
        error = export_content(export, node, path);
    }
    archive_entry_free(entry);
    return error ?: transfer_report(state);
}

static int export_directory(data_export *export, const darwin_node *directory) {
    transfer *state = &export->transfer;
    char **names = nullptr;
    size_t count = 0;
    int error = darwin_node_names(directory, &names, &count);
    // Directories can be nested deeper than the stack of a thread allows for.
    darwin_node *child = calloc(1, sizeof(*child));
    if (error != 0 || child == nullptr) {
        error = transfer_failed(state, guest_display(directory->guest), error ?: ENOMEM);
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        if (!darwin_node_child(directory, names[i], child)) {
            error = transfer_failed(state, names[i], errno);
        } else if (child->exists && !S_ISSOCK(child->host.st_mode)) {
            error = export_file(export, child, child->guest + 1);
            if (error == 0 && S_ISDIR(child->host.st_mode)) {
                error = export_directory(export, child);
            }
        }
    }
    if (child != nullptr) {
        darwin_node_release(child);
        free(child);
    }
    darwin_names_free(names, count);
    return error;
}

static int export_added(const transfer *state, const swipterm_darwin_export_file *file) {
    struct archive_entry *entry = archive_entry_new();
    archive_entry_copy_pathname(entry, file->path);
    archive_entry_set_mode(entry, S_IFREG | 0644);
    archive_entry_set_size(entry, (int64_t)file->size);
    archive_entry_set_mtime(entry, time(nullptr), 0);
    int status = archive_write_header(state->archive, entry);
    archive_entry_free(entry);
    return status < ARCHIVE_WARN || archive_write_data(state->archive, file->content, file->size) < 0
               ? archive_failed(state)
               : 0;
}

static int export_archive(data_export *export, int fd, const swipterm_darwin_export_file *files, size_t count) {
    transfer *state = &export->transfer;
    if (archive_write_add_filter_gzip(state->archive) != ARCHIVE_OK ||
        archive_write_set_format_pax_restricted(state->archive) != ARCHIVE_OK ||
        archive_write_set_format_option(state->archive, "pax", "hdrcharset", "BINARY") != ARCHIVE_OK ||
        archive_write_open_fd(state->archive, fd) != ARCHIVE_OK) {
        return archive_failed(state);
    }
    archive_entry_linkresolver_set_strategy(export->links, archive_format(state->archive));
    int error = 0;
    for (size_t i = 0; error == 0 && i < count; ++i) {
        error = export_added(state, &files[i]);
    }
    if (error == 0) {
        DARWIN_NODE(root);
        error = darwin_data_resolve(state->data, "/", &root) ? export_directory(export, &root)
                                                             : transfer_failed(state, state->data->path, errno);
    }
    return error != 0 || archive_write_close(state->archive) == ARCHIVE_OK ? error : archive_failed(state);
}

static int export_total(transfer *state) {
    darwin_fs_volume *volume = state->data->volume;
    if (volume == nullptr) {
        return swipterm_darwin_data_size(state->data->path, &state->total, state->error_message);
    }
    apfs_statfs_info info = {};
    int error = EIO;
    if (darwin_fs_volume_lock(volume)) {
        error = -darwin_fs_statfs(volume, &info);
        darwin_fs_volume_unlock(volume);
    }
    state->total = (int64_t)(info.used_blocks * info.block_size);
    return error == 0 ? 0 : transfer_failed(state, state->data->path, error);
}

int swipterm_darwin_data_export(const char *data_path, const char *archive_path,
                                const swipterm_darwin_export_file *files, size_t count,
                                swipterm_darwin_progress_handler progress, void *context, char **error_message) {
    data_export export = {.transfer.error_message = error_message};
    transfer *state = &export.transfer;
    int error = transfer_open(state, data_path, true, progress, context);
    if (error != 0) {
        return error;
    }
    error = export_total(state);
    if (error == 0) {
        int fd = open(archive_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd < 0) {
            error = transfer_failed(state, archive_path, errno);
        } else {
            state->archive = archive_write_new();
            export.links = archive_entry_linkresolver_new();
            export.buffer = malloc(TRANSFER_BUFFER);
            error = export.buffer == nullptr ? transfer_failed(state, archive_path, ENOMEM)
                                             : export_archive(&export, fd, files, count);
            free(export.buffer);
            archive_entry_linkresolver_free(export.links);
            archive_write_free(state->archive);
            if (close(fd) != 0 && error == 0) {
                error = transfer_failed(state, archive_path, errno);
            }
            if (error != 0) {
                unlink(archive_path);
            }
        }
    }
    darwin_data_close(state->data, nullptr);
    return error;
}

// MARK: - Import

// A directory whose modification time is still to be set, because the files that come later change it.
typedef struct {
    char *path;
    struct timespec modified;
} imported_directory;

typedef struct {
    transfer transfer;
    const char *const *excluded;
    imported_directory *directories;
    size_t directory_count;
    size_t directory_capacity;
} data_import;

// Makes `out` the path in the volume, which is "/" for the root directory.
static int import_path(const char *name, char out[DARWIN_PATH_MAX]) {
    size_t used = 0;
    out[used] = '\0';
    for (const char *cursor = name; *(cursor += strspn(cursor, "/")) != '\0';) {
        size_t length = strcspn(cursor, "/");
        if (length == 2 && cursor[0] == '.' && cursor[1] == '.') {
            return EINVAL;
        }
        if (length != 1 || cursor[0] != '.') {
            if (used + length + 2 > DARWIN_PATH_MAX) {
                return ENAMETOOLONG;
            }
            out[used++] = '/';
            memcpy(out + used, cursor, length);
            used += length;
            out[used] = '\0';
        }
        cursor += length;
    }
    if (used == 0) {
        strcpy(out, "/");
    }
    return 0;
}

static bool import_excludes(const data_import *import, const char *path) {
    for (const char *const *excluded = import->excluded; excluded != nullptr && *excluded != nullptr; ++excluded) {
        if (strcmp(path + 1, *excluded) == 0) {
            return true;
        }
    }
    return false;
}

// Finds where a file goes, whose directory is made if the archive had none.
static int import_resolve(const darwin_data *data, const char *path, darwin_node *node) {
    if (darwin_data_resolve(data, path, node)) {
        return 0;
    }
    if (errno != ENOENT) {
        return errno;
    }
    char directory[DARWIN_PATH_MAX];
    strlcpy(directory, path, sizeof(directory));
    *strrchr(directory, '/') = '\0';
    return darwin_directories_make(data->mounts, directory, 0755) ?: darwin_data_resolve(data, path, node) ? 0 : errno;
}

// Makes room for a file. The last one of a name in the archive counts.
static int import_replace(const darwin_data *data, const char *path, darwin_node *node) {
    int error = import_resolve(data, path, node);
    if (error != 0 || !node->exists) {
        return error;
    }
    if (S_ISDIR(node->host.st_mode)) {
        return EISDIR;
    }
    return darwin_node_ops(node)->remove(node, false) == 0 && darwin_data_resolve(data, path, node) ? 0 : errno;
}

static int import_content(data_import *import, struct archive_entry *entry, const darwin_node *node, const char *path) {
    transfer *state = &import->transfer;
    const void *bytes;
    size_t size;
    int64_t offset;
    int64_t end = 0;
    int status;
    while ((status = archive_read_data_block(state->archive, &bytes, &size, &offset)) == ARCHIVE_OK) {
        // Exports have the holes of files as zeros.
        const char *content = bytes;
        bool hole = size == 0 || (content[0] == 0 && memcmp(content, content + 1, size - 1) == 0);
        int error = hole ? 0 : darwin_node_write(node, bytes, size, offset);
        if (error != 0) {
            return transfer_failed(state, path, error);
        }
        end = hole ? end : offset + (int64_t)size;
        state->done = archive_filter_bytes(state->archive, -1);
        error = transfer_report(state);
        if (error != 0) {
            return error;
        }
    }
    if (status != ARCHIVE_EOF) {
        return archive_failed(state);
    }
    // The file can end with a hole.
    return archive_entry_size(entry) <= end || darwin_node_ops(node)->truncate(node, archive_entry_size(entry)) == 0
               ? 0
               : transfer_failed(state, path, errno);
}

static int import_link(data_import *import, const char *target, const char *path) {
    const darwin_data *data = import->transfer.data;
    char existing[DARWIN_PATH_MAX];
    DARWIN_NODE(from);
    DARWIN_NODE(to);
    int error = import_path(target, existing);
    if (error == 0) {
        error = !darwin_data_resolve(data, existing, &from) ? errno : from.exists ? 0 : ENOENT;
    }
    error = error ?: import_replace(data, path, &to);
    return error != 0 || darwin_node_ops(&from)->link(&from, &to) == 0 ? error : errno;
}

static int import_directory(data_import *import, const darwin_attr *attr, const char *path) {
    DARWIN_NODE(node);
    int error = import_resolve(import->transfer.data, path, &node);
    if (error != 0) {
        return error;
    }
    if (!node.exists) {
        return darwin_node_ops(&node)->make(&node, attr) == 0 ? 0 : errno;
    }
    return !S_ISDIR(node.host.st_mode) ? ENOTDIR : darwin_node_ops(&node)->set_attr(&node, -1, attr) == 0 ? 0 : errno;
}

static int import_defer(data_import *import, const char *path, struct timespec modified) {
    if (import->directory_count == import->directory_capacity) {
        size_t capacity = import->directory_capacity == 0 ? 256 : import->directory_capacity * 2;
        imported_directory *grown = realloc(import->directories, capacity * sizeof(*grown));
        if (grown == nullptr) {
            return ENOMEM;
        }
        import->directories = grown;
        import->directory_capacity = capacity;
    }
    char *copy = strdup(path);
    if (copy == nullptr) {
        return ENOMEM;
    }
    import->directories[import->directory_count++] = (imported_directory){.path = copy, .modified = modified};
    return 0;
}

static int import_time(const darwin_node *node, struct timespec modified) {
    struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, modified};
    return darwin_node_ops(node)->set_times(node, -1, times) == 0 ? 0 : errno;
}

static int import_entry(data_import *import, struct archive_entry *entry) {
    transfer *state = &import->transfer;
    const char *name = archive_entry_pathname(entry) ?: "";
    char path[DARWIN_PATH_MAX];
    int error = import_path(name, path);
    if (error != 0) {
        return transfer_failed(state, name, error);
    }
    if (strcmp(path, "/") == 0 || import_excludes(import, path)) {
        return 0;
    }
    const char *target = archive_entry_hardlink(entry);
    if (target != nullptr) {
        error = import_link(import, target, path);
        return error == 0 ? 0 : transfer_failed(state, path, error);
    }
    darwin_attr attr = {
        .uid = (uid_t)archive_entry_uid(entry),
        .gid = (gid_t)archive_entry_gid(entry),
        .mode = archive_entry_mode(entry),
    };
    bool timed = archive_entry_mtime_is_set(entry) != 0;
    struct timespec modified = {.tv_sec = archive_entry_mtime(entry), .tv_nsec = archive_entry_mtime_nsec(entry)};
    if (S_ISDIR(attr.mode)) {
        error = import_directory(import, &attr, path) ?: timed ? import_defer(import, path, modified) : 0;
        return error == 0 ? 0 : transfer_failed(state, path, error);
    }
    if (!S_ISREG(attr.mode) && !S_ISLNK(attr.mode) && !S_ISFIFO(attr.mode)) {
        return 0;
    }
    DARWIN_NODE(node);
    error = import_replace(state->data, path, &node);
    if (error == 0) {
        const darwin_volume_ops *ops = darwin_node_ops(&node);
        error = (S_ISLNK(attr.mode) ? ops->symlink(&node, archive_entry_symlink(entry) ?: "", &attr)
                                    : ops->make(&node, &attr)) == 0
                    ? 0
                    : errno;
    }
    if (error != 0) {
        return transfer_failed(state, path, error);
    }
    if (S_ISREG(attr.mode)) {
        error = import_content(import, entry, &node, path);
        if (error != 0) {
            return error;
        }
    }
    error = timed ? import_time(&node, modified) : 0;
    return error == 0 ? 0 : transfer_failed(state, path, error);
}

static int import_archive(data_import *import, int fd) {
    transfer *state = &import->transfer;
    archive_read_support_filter_all(state->archive);
    archive_read_support_format_tar(state->archive);
    if (archive_read_open_fd(state->archive, fd, TRANSFER_BUFFER) != ARCHIVE_OK) {
        return archive_failed(state);
    }
    struct archive_entry *entry;
    int status;
    int error = 0;
    while (error == 0 && (status = archive_read_next_header(state->archive, &entry)) != ARCHIVE_EOF) {
        state->done = archive_filter_bytes(state->archive, -1);
        error = status < ARCHIVE_WARN ? archive_failed(state) : import_entry(import, entry) ?: transfer_report(state);
    }
    for (size_t i = import->directory_count; error == 0 && i > 0; --i) {
        const imported_directory *directory = &import->directories[i - 1];
        DARWIN_NODE(node);
        error = !darwin_data_resolve(state->data, directory->path, &node) ? errno
                : node.exists && S_ISDIR(node.host.st_mode)               ? import_time(&node, directory->modified)
                                                                          : 0;
        if (error != 0) {
            transfer_failed(state, directory->path, error);
        }
    }
    return error;
}

static int import_volume(data_import *import, int fd, const char *data_path, swipterm_darwin_progress_handler progress,
                         void *context) {
    transfer *state = &import->transfer;
    int error = transfer_open(state, data_path, false, progress, context);
    if (error != 0) {
        return error;
    }
    state->archive = archive_read_new();
    error = import_archive(import, fd);
    archive_read_free(state->archive);
    for (size_t i = 0; i < import->directory_count; ++i) {
        free(import->directories[i].path);
    }
    free(import->directories);
    int failed = darwin_data_close(state->data, error == 0 ? state->error_message : nullptr);
    return error ?: failed;
}

int swipterm_darwin_data_import(const char *archive_path, const char *data_path, swipterm_darwin_data_format format,
                                const char *const *excluded, swipterm_darwin_progress_handler progress, void *context,
                                char **error_message) {
    data_import import = {.transfer.error_message = error_message, .excluded = excluded};
    int fd = open(archive_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return transfer_failed(&import.transfer, archive_path, errno);
    }
    struct stat info;
    int error = fstat(fd, &info) == 0 ? 0 : transfer_failed(&import.transfer, archive_path, errno);
    if (error == 0) {
        import.transfer.total = info.st_size;
        error = swipterm_darwin_data_create(data_path, format, error_message);
    }
    if (error == 0) {
        error = import_volume(&import, fd, data_path, progress, context);
        if (error != 0) {
            darwin_remove_tree(data_path);
        }
    }
    close(fd);
    return error;
}

// MARK: - Convert fakefs to APFS

enum : uint64_t { CONVERT_PROGRESS_INTERVAL_NS = 150 * NSEC_PER_MSEC };

enum : uint32_t { CONVERT_CACHE_SLOTS = 4096u };

enum : int64_t { CONVERT_ENTRY_WEIGHT = 4096 };

typedef struct {
    uint64_t dev;
    uint64_t ino;
    apfs_ino_t dst_ino;
    bool used;
} hardlink_entry;

typedef struct {
    int src_fd;
    char *source_path;
    apfs_volume *vol;
    swipterm_darwin_progress_handler handler;
    void *context;
    uint64_t next_report;
    int64_t total;
    int64_t done;
    char **error_message;
    uint8_t *buffer;
    char *xattr_names;
    size_t xattr_names_cap;
    void *xattr_value;
    size_t xattr_value_cap;
    char *path;
    size_t path_len;
    size_t path_cap;
    hardlink_entry *hardlinks;
    size_t hardlink_count;
    size_t hardlink_cap;
} data_convert;

static int convert_failed(const data_convert *state, const char *path, int code) {
    darwin_set_error(state->error_message, "%s: %s", path, strerror(code));
    return code;
}

static uint64_t hardlink_hash(uint64_t dev, uint64_t ino) {
    uint64_t h = (dev * 0x9e3779b97f4a7c15ULL) ^ ino;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

static bool hardlink_find(const data_convert *state, dev_t dev, ino_t ino, apfs_ino_t *dst_ino_out) {
    if (state->hardlink_cap == 0) {
        return false;
    }
    size_t mask = state->hardlink_cap - 1;
    size_t idx = (size_t)hardlink_hash((uint64_t)dev, (uint64_t)ino) & mask;
    while (state->hardlinks[idx].used) {
        if (state->hardlinks[idx].dev == (uint64_t)dev && state->hardlinks[idx].ino == (uint64_t)ino) {
            *dst_ino_out = state->hardlinks[idx].dst_ino;
            return true;
        }
        idx = (idx + 1) & mask;
    }
    return false;
}

static int hardlink_insert(data_convert *state, dev_t dev, ino_t ino, apfs_ino_t dst_ino) {
    if (state->hardlink_count * 10 >= state->hardlink_cap * 7) {
        size_t new_cap = state->hardlink_cap == 0 ? 1024 : state->hardlink_cap * 2;
        hardlink_entry *grown = calloc(new_cap, sizeof(*grown));
        if (grown == nullptr) {
            return ENOMEM;
        }
        size_t mask = new_cap - 1;
        for (size_t i = 0; i < state->hardlink_cap; ++i) {
            if (!state->hardlinks[i].used) {
                continue;
            }
            size_t idx = (size_t)hardlink_hash(state->hardlinks[i].dev, state->hardlinks[i].ino) & mask;
            while (grown[idx].used) {
                idx = (idx + 1) & mask;
            }
            grown[idx] = state->hardlinks[i];
        }
        free(state->hardlinks);
        state->hardlinks = grown;
        state->hardlink_cap = new_cap;
    }
    size_t mask = state->hardlink_cap - 1;
    size_t idx = (size_t)hardlink_hash((uint64_t)dev, (uint64_t)ino) & mask;
    while (state->hardlinks[idx].used) {
        if (state->hardlinks[idx].dev == (uint64_t)dev && state->hardlinks[idx].ino == (uint64_t)ino) {
            state->hardlinks[idx].dst_ino = dst_ino;
            return 0;
        }
        idx = (idx + 1) & mask;
    }
    state->hardlinks[idx] = (hardlink_entry){
        .dev = (uint64_t)dev,
        .ino = (uint64_t)ino,
        .dst_ino = dst_ino,
        .used = true,
    };
    state->hardlink_count++;
    return 0;
}

static bool convert_path_push(data_convert *state, const char *name, size_t *saved_len) {
    size_t len = state->path_len;
    size_t nlen = strlen(name);
    size_t needed = len + 1 + nlen + 1;
    if (needed > state->path_cap) {
        size_t cap = state->path_cap == 0 ? PATH_MAX : state->path_cap * 2;
        while (cap < needed) {
            cap *= 2;
        }
        char *grown = realloc(state->path, cap);
        if (grown == nullptr) {
            return false;
        }
        state->path = grown;
        state->path_cap = cap;
    }
    *saved_len = len;
    state->path[len] = '/';
    memcpy(state->path + len + 1, name, nlen + 1);
    state->path_len = len + 1 + nlen;
    return true;
}

static void convert_path_pop(data_convert *state, size_t saved_len) {
    state->path_len = saved_len;
    state->path[saved_len] = '\0';
}

static int convert_report(data_convert *state, bool force) {
    if (state->handler == nullptr) {
        return 0;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!force && now < state->next_report) {
        return 0;
    }
    double fraction = state->total > 0 ? (double)state->done / (double)state->total : 0;
    if (fraction > 0.99) {
        fraction = 0.99;
    }
    // iOS terminates apps (0xdead10cc) that hold BSD file locks inside an App Group container while suspended.
    flock(state->src_fd, LOCK_UN);
    bool keep_going = state->handler(state->context, fraction);
    state->next_report = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + CONVERT_PROGRESS_INTERVAL_NS;
    if (!keep_going) {
        return convert_failed(state, state->source_path, ECANCELED);
    }
    if (flock(state->src_fd, LOCK_SH | LOCK_NB) != 0) {
        return darwin_error(state->error_message, "lock", state->source_path, errno);
    }
    return 0;
}

static bool skip_host_xattr(const char *name) {
    return darwin_meta_hidden(name) || fs_xattr_hidden(name) || strcmp(name, "com.apple.fs.symlink") == 0 ||
           strcmp(name, "com.apple.decmpfs") == 0 || strlen(name) > APFS_XATTR_NAME_MAX;
}

static int convert_copy_xattrs(data_convert *state, int fd, const char *host_path, apfs_ino_t dst_ino) {
    ssize_t list_len = fd >= 0 ? flistxattr(fd, state->xattr_names, state->xattr_names_cap, 0)
                               : listxattr(host_path, state->xattr_names, state->xattr_names_cap, XATTR_NOFOLLOW);
    if (list_len < 0 && errno == ERANGE) {
        ssize_t needed = fd >= 0 ? flistxattr(fd, nullptr, 0, 0) : listxattr(host_path, nullptr, 0, XATTR_NOFOLLOW);
        if (needed <= 0) {
            list_len = needed;
        } else {
            char *grown = realloc(state->xattr_names, (size_t)needed);
            if (grown == nullptr) {
                return convert_failed(state, host_path, ENOMEM);
            }
            state->xattr_names = grown;
            state->xattr_names_cap = (size_t)needed;
            list_len = fd >= 0 ? flistxattr(fd, state->xattr_names, state->xattr_names_cap, 0)
                               : listxattr(host_path, state->xattr_names, state->xattr_names_cap, XATTR_NOFOLLOW);
        }
    }
    if (list_len <= 0) {
        if (list_len == 0 || errno == ENOTSUP || errno == EPERM || errno == EACCES) {
            return 0;
        }
        return convert_failed(state, host_path, errno);
    }
    for (ssize_t pos = 0; pos < list_len;) {
        const char *name = state->xattr_names + pos;
        size_t step = strlen(name) + 1;
        pos += (ssize_t)step;
        if (skip_host_xattr(name)) {
            continue;
        }
        ssize_t val_len =
            fd >= 0 ? fgetxattr(fd, name, state->xattr_value, state->xattr_value_cap, 0, 0)
                    : getxattr(host_path, name, state->xattr_value, state->xattr_value_cap, 0, XATTR_NOFOLLOW);
        if (val_len < 0 && errno == ERANGE) {
            ssize_t needed = fd >= 0 ? fgetxattr(fd, name, nullptr, 0, 0, 0)
                                     : getxattr(host_path, name, nullptr, 0, 0, XATTR_NOFOLLOW);
            if (needed <= 0) {
                val_len = needed;
            } else {
                void *grown = realloc(state->xattr_value, (size_t)needed);
                if (grown == nullptr) {
                    return convert_failed(state, host_path, ENOMEM);
                }
                state->xattr_value = grown;
                state->xattr_value_cap = (size_t)needed;
                val_len =
                    fd >= 0 ? fgetxattr(fd, name, state->xattr_value, state->xattr_value_cap, 0, 0)
                            : getxattr(host_path, name, state->xattr_value, state->xattr_value_cap, 0, XATTR_NOFOLLOW);
            }
        }
        if (val_len < 0) {
            if (errno == ENOATTR || errno == EPERM || errno == EACCES) {
                continue;
            }
            return convert_failed(state, host_path, errno);
        }
        if (strcmp(name, XATTR_FINDERINFO_NAME) == 0 && val_len == 32) {
            static const uint8_t zero_finder[32];
            if (memcmp(state->xattr_value, zero_finder, sizeof(zero_finder)) == 0) {
                continue;
            }
        }
        int err = apfs_setxattr(state->vol, dst_ino, name, state->xattr_value, (size_t)val_len, 0, 0);
        if (err < 0) {
            return convert_failed(state, host_path, -err);
        }
    }
    return 0;
}

static int convert_set_times(data_convert *state, apfs_ino_t dst_ino, const struct stat *st, const char *path) {
    apfs_stat times = {
        .access_ns = darwin_image_time(st->st_atimespec),
        .mod_ns = darwin_image_time(st->st_mtimespec),
        .create_ns = darwin_image_time(st->st_birthtimespec),
    };
    int err =
        apfs_setattr(state->vol, dst_ino, APFS_SETATTR_ATIME | APFS_SETATTR_MTIME | APFS_SETATTR_BIRTHTIME, &times);
    return err < 0 ? convert_failed(state, path, -err) : 0;
}

static int convert_copy_regular(data_convert *state, int fd, apfs_ino_t dst_ino, const struct stat *st,
                                const char *path) {
    if (st->st_size <= 0) {
        return 0;
    }
    uint64_t offset = 0;
    uint64_t written_end = 0;
    for (;;) {
        ssize_t n = read(fd, state->buffer, TRANSFER_BUFFER);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return convert_failed(state, path, errno);
        }
        bool zero = state->buffer[0] == 0 && (n == 1 || memcmp(state->buffer, state->buffer + 1, (size_t)n - 1) == 0);
        if (!zero) {
            ssize_t wrote = apfs_pwrite(state->vol, dst_ino, state->buffer, (size_t)n, offset, nullptr);
            if (wrote != n) {
                return convert_failed(state, path, wrote < 0 ? -(int)wrote : EIO);
            }
            written_end = offset + (uint64_t)n;
        }
        offset += (uint64_t)n;
        state->done += n;
        int error = convert_report(state, false);
        if (error != 0) {
            return error;
        }
    }
    if (offset > written_end) {
        int err = apfs_setattr(state->vol, dst_ino, APFS_SETATTR_SIZE, &(apfs_stat){.size = offset});
        if (err < 0) {
            return convert_failed(state, path, -err);
        }
    }
    return 0;
}

typedef struct {
    char *name;
    apfs_ino_t dst_ino;
    struct stat st;
} convert_subdir;

static int convert_directory(data_convert *state, apfs_ino_t dst_dir_ino) {
    int dir_fd = open(state->path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir_fd < 0) {
        return convert_failed(state, state->path, errno);
    }
    DIR *dir = fdopendir(dir_fd);
    if (dir == nullptr) {
        int err = errno;
        close(dir_fd);
        return convert_failed(state, state->path, err);
    }
    convert_subdir *subdirs = nullptr;
    size_t subdir_count = 0;
    size_t subdir_cap = 0;
    int error = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                error = convert_failed(state, state->path, errno);
            }
            break;
        }
        const char *name = entry->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        size_t name_len = strlen(name);
        struct stat st;
        if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            error = convert_failed(state, name, errno);
            break;
        }
        if (S_ISDIR(st.st_mode)) {
            int sub_fd = openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub_fd < 0) {
                error = convert_failed(state, name, errno);
                break;
            }
            darwin_attr attr;
            darwin_meta_read(sub_fd, nullptr, DARWIN_DATA_OWNER, DARWIN_DATA_GROUP, &st, &attr);
            apfs_stat dst_st = {};
            int err =
                apfs_mkdir(state->vol, dst_dir_ino, name, name_len, (uint16_t)attr.mode, attr.uid, attr.gid, &dst_st);
            if (err < 0) {
                close(sub_fd);
                error = convert_failed(state, name, -err);
                break;
            }
            error = convert_copy_xattrs(state, sub_fd, name, dst_st.ino);
            close(sub_fd);
            if (error != 0) {
                break;
            }
            if (subdir_count == subdir_cap) {
                size_t next = subdir_cap == 0 ? 32 : subdir_cap * 2;
                convert_subdir *grown = realloc(subdirs, next * sizeof(*grown));
                if (grown == nullptr) {
                    error = convert_failed(state, name, ENOMEM);
                    break;
                }
                subdirs = grown;
                subdir_cap = next;
            }
            char *copy = strdup(name);
            if (copy == nullptr) {
                error = convert_failed(state, name, ENOMEM);
                break;
            }
            subdirs[subdir_count++] = (convert_subdir){.name = copy, .dst_ino = dst_st.ino, .st = st};
            state->done += CONVERT_ENTRY_WEIGHT;
        } else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode) || S_ISFIFO(st.st_mode)) {
            apfs_ino_t existing = 0;
            if (st.st_nlink > 1 && hardlink_find(state, st.st_dev, st.st_ino, &existing)) {
                int err = apfs_link(state->vol, existing, dst_dir_ino, name, name_len);
                if (err < 0) {
                    error = convert_failed(state, name, -err);
                    break;
                }
            } else if (S_ISREG(st.st_mode)) {
                int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                if (fd < 0) {
                    error = convert_failed(state, name, errno);
                    break;
                }
                darwin_attr attr;
                darwin_meta_read(fd, nullptr, DARWIN_DATA_OWNER, DARWIN_DATA_GROUP, &st, &attr);
                apfs_stat dst_st = {};
                int err = apfs_create(state->vol, dst_dir_ino, name, name_len, (uint16_t)attr.mode, attr.uid, attr.gid,
                                      &dst_st);
                if (err < 0) {
                    close(fd);
                    error = convert_failed(state, name, -err);
                    break;
                }
                error = convert_copy_regular(state, fd, dst_st.ino, &st, name);
                if (error == 0) {
                    error = convert_copy_xattrs(state, fd, name, dst_st.ino);
                }
                close(fd);
                if (error == 0) {
                    error = convert_set_times(state, dst_st.ino, &st, name);
                }
                if (error == 0 && st.st_nlink > 1) {
                    int h_err = hardlink_insert(state, st.st_dev, st.st_ino, dst_st.ino);
                    if (h_err != 0) {
                        error = convert_failed(state, name, h_err);
                    }
                }
                if (error != 0) {
                    break;
                }
            } else {
                size_t saved = 0;
                if (!convert_path_push(state, name, &saved)) {
                    error = convert_failed(state, name, ENOMEM);
                    break;
                }
                darwin_attr attr;
                darwin_meta_read(-1, state->path, DARWIN_DATA_OWNER, DARWIN_DATA_GROUP, &st, &attr);
                apfs_stat dst_st = {};
                int err = 0;
                if (S_ISLNK(st.st_mode)) {
                    char target[PATH_MAX];
                    ssize_t tlen = readlinkat(dir_fd, name, target, sizeof(target) - 1);
                    if (tlen < 0) {
                        error = convert_failed(state, state->path, errno);
                    } else {
                        target[tlen] = '\0';
                        err = apfs_symlink(state->vol, dst_dir_ino, name, name_len, target, (size_t)tlen,
                                           (uint16_t)attr.mode, attr.uid, attr.gid, &dst_st);
                        if (err < 0) {
                            error = convert_failed(state, state->path, -err);
                        } else {
                            state->done += tlen;
                        }
                    }
                } else {
                    err = apfs_mknod(state->vol, dst_dir_ino, name, name_len, (uint16_t)attr.mode, attr.uid, attr.gid,
                                     0, &dst_st);
                    if (err < 0) {
                        error = convert_failed(state, state->path, -err);
                    }
                }
                if (error == 0) {
                    error = convert_copy_xattrs(state, -1, state->path, dst_st.ino);
                }
                if (error == 0) {
                    error = convert_set_times(state, dst_st.ino, &st, state->path);
                }
                if (error == 0 && st.st_nlink > 1) {
                    int h_err = hardlink_insert(state, st.st_dev, st.st_ino, dst_st.ino);
                    if (h_err != 0) {
                        error = convert_failed(state, state->path, h_err);
                    }
                }
                convert_path_pop(state, saved);
                if (error != 0) {
                    break;
                }
            }
            state->done += CONVERT_ENTRY_WEIGHT;
        }
        error = convert_report(state, false);
        if (error != 0) {
            break;
        }
    }
    closedir(dir);
    for (size_t i = 0; error == 0 && i < subdir_count; ++i) {
        size_t saved = 0;
        if (!convert_path_push(state, subdirs[i].name, &saved)) {
            error = convert_failed(state, subdirs[i].name, ENOMEM);
            break;
        }
        error = convert_directory(state, subdirs[i].dst_ino);
        if (error == 0) {
            error = convert_set_times(state, subdirs[i].dst_ino, &subdirs[i].st, state->path);
        }
        convert_path_pop(state, saved);
    }
    for (size_t i = 0; i < subdir_count; ++i) {
        free(subdirs[i].name);
    }
    free(subdirs);
    return error;
}

int swipterm_darwin_data_convert_to_apfs(const char *source_path, const char *destination_path,
                                         swipterm_darwin_progress_handler progress, void *context,
                                         char **error_message) {
    data_convert state = {
        .src_fd = -1,
        .handler = progress,
        .context = context,
        .error_message = error_message,
    };
    state.src_fd = open(source_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (state.src_fd < 0) {
        return darwin_error(error_message, "open", source_path, errno);
    }
    if (flock(state.src_fd, LOCK_SH | LOCK_NB) != 0) {
        int err = errno;
        close(state.src_fd);
        return darwin_error(error_message, "lock", source_path, err);
    }
    state.source_path = realpath(source_path, nullptr);
    struct stat root_st;
    if (state.source_path == nullptr || fstat(state.src_fd, &root_st) != 0) {
        int err = errno;
        free(state.source_path);
        close(state.src_fd);
        return darwin_error(error_message, "open", source_path, err);
    }
    int64_t total_bytes = 0, total_entries = 0;
    flock(state.src_fd, LOCK_UN);
    int error = tree_measure(state.source_path, &total_bytes, &total_entries, error_message);
    if (error == 0 && flock(state.src_fd, LOCK_SH | LOCK_NB) != 0) {
        error = darwin_error(error_message, "lock", source_path, errno);
    }
    state.total = total_bytes + total_entries * CONVERT_ENTRY_WEIGHT;
    int dst_fd = -1;
    bool dst_created = false;
    if (error == 0) {
        dst_fd = open(destination_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (dst_fd < 0) {
            error = darwin_error(error_message, "create", destination_path, errno);
        } else {
            dst_created = true;
            apfs_format_options format_opts = {.volume_name = "Data"};
            int fmt_err = apfs_format(dst_fd, &format_opts);
            if (fmt_err < 0) {
                error = darwin_error(error_message, "format", destination_path, -fmt_err);
            }
        }
    }
    if (error == 0) {
        struct statfs host_fs;
        uint64_t max_size = fstatfs(dst_fd, &host_fs) == 0 ? (uint64_t)host_fs.f_blocks * (uint64_t)host_fs.f_bsize : 0;
        apfs_open_options open_opts = {
            .max_size_bytes = max_size,
            .cache_slots = CONVERT_CACHE_SLOTS,
        };
        int open_err = apfs_open(dst_fd, &open_opts, &state.vol);
        if (open_err < 0) {
            error = darwin_error(error_message, "open", destination_path, -open_err);
        }
    }
    if (error == 0) {
        size_t root_len = strlen(state.source_path);
        state.path_cap = root_len + PATH_MAX;
        state.path = malloc(state.path_cap);
        state.buffer = malloc(TRANSFER_BUFFER);
        state.xattr_names_cap = 4096;
        state.xattr_names = malloc(state.xattr_names_cap);
        state.xattr_value_cap = 4096;
        state.xattr_value = malloc(state.xattr_value_cap);
        if (state.path == nullptr || state.buffer == nullptr || state.xattr_names == nullptr ||
            state.xattr_value == nullptr) {
            error = convert_failed(&state, destination_path, ENOMEM);
        } else {
            memcpy(state.path, state.source_path, root_len + 1);
            state.path_len = root_len;
        }
    }
    if (error == 0) {
        darwin_attr root_attr;
        darwin_meta_read(state.src_fd, state.source_path, DARWIN_DATA_OWNER, DARWIN_DATA_GROUP, &root_st, &root_attr);
        apfs_stat attr_stat = {.mode = (uint16_t)root_attr.mode, .uid = root_attr.uid, .gid = root_attr.gid};
        int err =
            apfs_setattr(state.vol, APFS_ROOT_INO, APFS_SETATTR_MODE | APFS_SETATTR_UID | APFS_SETATTR_GID, &attr_stat);
        if (err < 0) {
            error = convert_failed(&state, state.source_path, -err);
        }
        if (error == 0) {
            error = convert_copy_xattrs(&state, state.src_fd, state.source_path, APFS_ROOT_INO);
        }
        if (error == 0) {
            error = convert_directory(&state, APFS_ROOT_INO);
        }
        if (error == 0) {
            error = convert_set_times(&state, APFS_ROOT_INO, &root_st, state.source_path);
        }
        if (error == 0) {
            error = convert_report(&state, true);
        }
    }
    if (state.vol != nullptr) {
        if (error == 0) {
            int close_err = apfs_close(state.vol);
            if (close_err < 0) {
                error = darwin_error(error_message, "store the changes of", destination_path, -close_err);
            }
        } else {
            apfs_abandon(state.vol);
        }
    }
    if (dst_fd >= 0 && close(dst_fd) != 0 && error == 0) {
        error = darwin_error(error_message, "store the changes of", destination_path, errno);
    }
    if (error != 0 && dst_created) {
        unlink(destination_path);
    }
    close(state.src_fd);
    free(state.hardlinks);
    free(state.path);
    free(state.xattr_value);
    free(state.xattr_names);
    free(state.buffer);
    free(state.source_path);
    return error;
}
