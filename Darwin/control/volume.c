#include "LibSwiptermDarwin.h"
#include "control/data.h"
#include "control/files.h"
#include "shared/log.h"

#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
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

enum : fsobj_type_t { ENTRY_REGULAR = 1, ENTRY_DIRECTORY = 2, ENTRY_SYMLINK = 5 };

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
                if (!(entry->returned.dirattr & ATTR_DIR_ENTRYCOUNT) || entry->children) {
                    error = size_directory(scan, fd, child);
                }
                continue;
            }
            if (entry->returned.commonattr & ATTR_CMN_OBJTYPE) {
                if (entry->type != ENTRY_REGULAR && entry->type != ENTRY_SYMLINK) {
                    continue;
                }
                if ((entry->returned.commonattr & SIZE_IDENTITY) == SIZE_IDENTITY &&
                    entry->returned.fileattr == SIZE_FILE_ATTRS) {
                    error = size_file(scan, entry->device, entry->inode, entry->links, entry->size);
                    continue;
                }
            }
            struct stat st;
            if (fstatat(fd, child, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                error = darwin_error(scan->error_message, "read", child, errno);
            } else if (S_ISDIR(st.st_mode)) {
                error = size_directory(scan, fd, child);
            } else if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
                error = size_file(scan, st.st_dev, st.st_ino, st.st_nlink, st.st_size);
            }
        }
    }
    free(buffer);
    close(fd);
    return darwin_error(scan->error_message, "read", name, error);
}

static int tree_size(const char *data_path, int64_t *size_out, char **error_message) {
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
    }
    return error;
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
