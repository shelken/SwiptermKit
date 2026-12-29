#include "LibSwiptermDarwin.h"
#include "control/files.h"
#include "shared/container.h"
#include "shared/directory.h"
#include "shared/files.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <unistd.h>

enum { COPY_CHUNK_SIZE = 1 << 20 };

static int resolve(darwin_container *container, const char *path, bool follow, bool writable, darwin_node *node) {
    if (path[0] != '/') {
        return EINVAL;
    }
    if (!darwin_namespace_resolve(container, path, follow, node)) {
        return errno;
    }
    return writable && (node->mount->options.flags & MNT_RDONLY) != 0 ? EROFS : 0;
}

static int resolve_existing(darwin_container *container, const char *path, bool follow, bool writable,
                            darwin_node *node) {
    int error = resolve(container, path, follow, writable, node);
    return error == 0 && !node->exists ? ENOENT : error;
}

static int resolve_file(darwin_container *container, const char *path, darwin_node *node) {
    int error = resolve_existing(container, path, true, false, node);
    return error == 0 && S_ISDIR(node->host.st_mode) ? EISDIR : error;
}

int swipterm_darwin_host_path(darwin_container *container, const char *path, bool follow, bool writable,
                              char host_out[PATH_MAX]) {
    DARWIN_NODE(node);
    int error = resolve(container, path, follow, writable, &node);
    return error != 0 || node.mount->ops->host_path(&node, host_out) == 0 ? error : errno;
}

int swipterm_darwin_stat(darwin_container *container, const char *path, bool follow, struct stat *stat_out) {
    DARWIN_NODE(node);
    int error = resolve_existing(container, path, follow, false, &node);
    return error != 0 || node.mount->ops->stat(&node, -1, stat_out) == 0 ? error : errno;
}

int swipterm_darwin_read_file(darwin_container *container, const char *path, void **content_out, size_t *size_out) {
    DARWIN_NODE(node);
    return resolve_file(container, path, &node) ?: darwin_node_load(&node, content_out, size_out);
}

int swipterm_darwin_read_range(darwin_container *container, const char *path, uint64_t offset, void *buffer,
                               size_t size, size_t *read_out) {
    DARWIN_NODE(node);
    int error = resolve_file(container, path, &node);
    if (error != 0) {
        return error;
    }
    ssize_t length = node.mount->ops->read_at(&node, buffer, size, (off_t)offset);
    if (length < 0) {
        return errno;
    }
    *read_out = (size_t)length;
    return 0;
}

int swipterm_darwin_write_file(darwin_container *container, const char *path, const void *content, size_t size,
                               mode_t mode) {
    DARWIN_NODE(node);
    int error = resolve(container, path, true, true, &node);
    if (error != 0) {
        return error;
    }
    darwin_attr attr = darwin_node_inherited(&node, S_IFREG | (mode & ALLPERMS));
    return darwin_node_store(&node, &attr, content, size);
}

int swipterm_darwin_make_directory(darwin_container *container, const char *path, mode_t mode, bool ancestors) {
    if (ancestors) {
        if (path[0] != '/') {
            return EINVAL;
        }
        darwin_mounts *mounts = darwin_mounts_acquire(container);
        int error = darwin_directories_make(mounts, path, mode);
        darwin_mounts_release(mounts);
        return error;
    }
    DARWIN_NODE(node);
    int error = resolve(container, path, true, false, &node);
    if (error != 0) {
        return error;
    }
    if (node.exists) {
        return EEXIST;
    }
    if ((node.mount->options.flags & MNT_RDONLY) != 0) {
        return EROFS;
    }
    darwin_attr attr = darwin_node_inherited(&node, S_IFDIR | (mode & ALLPERMS));
    return node.mount->ops->make(&node, &attr) == 0 ? 0 : errno;
}

int swipterm_darwin_rename(darwin_container *container, const char *from_path, const char *to_path,
                           unsigned int flags) {
    DARWIN_NODE(from);
    DARWIN_NODE(to);
    int error =
        resolve_existing(container, from_path, false, true, &from) ?: resolve(container, to_path, false, true, &to);
    if (error != 0) {
        return error;
    }
    if (darwin_node_is_mount_point(&from) || darwin_node_is_mount_point(&to)) {
        return EBUSY;
    }
    if (from.mount->ops != to.mount->ops || from.mount->options.image != to.mount->options.image) {
        return EXDEV;
    }
    return from.mount->ops->rename(&from, &to, flags) == 0 ? 0 : errno;
}

int swipterm_darwin_unlink(darwin_container *container, const char *path, bool recursive) {
    DARWIN_NODE(node);
    int error = resolve_existing(container, path, false, true, &node);
    if (error != 0) {
        return error;
    }
    if (recursive) {
        return darwin_node_remove_tree(&node);
    }
    if (darwin_node_is_mount_point(&node)) {
        return EBUSY;
    }
    return node.mount->ops->remove(&node, S_ISDIR(node.host.st_mode)) == 0 ? 0 : errno;
}

int swipterm_darwin_list_directory(darwin_container *container, const char *path, void *context,
                                   swipterm_darwin_dirent_handler handler) {
    DARWIN_NODE(node);
    int error = resolve_existing(container, path, true, false, &node);
    if (error != 0) {
        return error;
    }
    if (!S_ISDIR(node.host.st_mode)) {
        return ENOTDIR;
    }
    return node.mount->ops->list(&node, ^(const char *name, uint8_t type) { return handler(context, name, type); }) == 0
               ? 0
               : errno;
}

int swipterm_darwin_resolve_path(darwin_container *container, const char *path, bool follow, char guest_out[PATH_MAX]) {
    DARWIN_NODE(node);
    int error = resolve_existing(container, path, follow, false, &node);
    if (error == 0) {
        strlcpy(guest_out, guest_display(node.guest), PATH_MAX);
    }
    return error;
}

static int copy_content(const darwin_node *node, int fd) {
    void *buffer = malloc(COPY_CHUNK_SIZE);
    if (buffer == nullptr) {
        return ENOMEM;
    }
    int error = 0;
    ssize_t length;
    for (off_t offset = 0; error == 0; offset += length) {
        length = node->mount->ops->read_at(node, buffer, COPY_CHUNK_SIZE, offset);
        if (length <= 0) {
            error = length < 0 ? errno : 0;
            break;
        }
        error = darwin_write_all(fd, buffer, (size_t)length);
    }
    free(buffer);
    return error;
}

int swipterm_darwin_copy_to_host(darwin_container *container, const char *guest_path, const char *host_path) {
    DARWIN_NODE(node);
    int error = resolve_file(container, guest_path, &node);
    if (error != 0) {
        return error;
    }
    char source[PATH_MAX];
    if (node.mount->ops->host_path(&node, source) == 0 && clonefile(source, host_path, 0) == 0) {
        return 0;
    }
    int fd = open(host_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return errno;
    }
    error = copy_content(&node, fd);
    if (close(fd) != 0 && error == 0) {
        error = errno;
    }
    if (error != 0) {
        unlink(host_path);
    }
    return error;
}

int swipterm_darwin_copy_from_host(darwin_container *container, const char *host_path, const char *guest_path,
                                   mode_t mode) {
    DARWIN_NODE(node);
    int error = resolve(container, guest_path, false, true, &node);
    if (error != 0) {
        return error;
    }
    darwin_attr attr = darwin_node_inherited(&node, S_IFREG | (mode & ALLPERMS));
    return darwin_node_import(&node, &attr, host_path);
}

int swipterm_darwin_find_user(darwin_container *container, const char *name, char home_out[PATH_MAX],
                              char shell_out[PATH_MAX]) {
    const struct darwin_directory *directory = darwin_directory_lock(container);
    const user_entry *user = darwin_user_by_name(directory, name);
    if (user != nullptr) {
        strlcpy(home_out, user->home ?: "", PATH_MAX);
        strlcpy(shell_out, user->shell ?: "", PATH_MAX);
    }
    int error = user != nullptr ? 0 : directory->error ?: ENOENT;
    darwin_directory_unlock(container);
    return error;
}
