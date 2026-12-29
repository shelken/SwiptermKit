#include "shared/volume.h"

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>

void darwin_image_found(darwin_node *node, const apfs_stat *stat) {
    node->exists = true;
    node->ino = stat->ino;
    darwin_image_stat(stat, node->mount->options.image_device, &node->host);
}

uint32_t darwin_image_times(const struct timespec times[2], apfs_stat *stat) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    struct timespec access = times == nullptr || times[0].tv_nsec == UTIME_NOW ? now : times[0];
    struct timespec modification = times == nullptr || times[1].tv_nsec == UTIME_NOW ? now : times[1];
    stat->access_ns = darwin_image_time(access);
    stat->mod_ns = darwin_image_time(modification);
    return (access.tv_nsec == UTIME_OMIT ? 0 : APFS_SETATTR_ATIME) |
           (modification.tv_nsec == UTIME_OMIT ? 0 : APFS_SETATTR_MTIME);
}

uint32_t darwin_image_rename_flags(unsigned flags) {
    return ((flags & RENAME_EXCL) != 0 ? APFS_RENAME_EXCL : 0) | ((flags & RENAME_SWAP) != 0 ? APFS_RENAME_SWAP : 0);
}

int darwin_image_find(darwin_node *node, darwin_walk *walk, const darwin_image_reader *reader) {
    void *image = node->mount->options.image;
    apfs_ino_t directory = walk->from_parent ? node->ino : node->mount->root_ino;
    const char *cursor = walk->from_parent ? darwin_node_name(node) : node->rel;
    node->ino = 0;
    node->parent_ino = 0;
    apfs_stat stat = {.ino = 0};
    if (!walk->from_parent && strcmp(node->rel, node->mount->leaf) == 0) {
        int error = reader->getattr(image, directory, &stat);
        if (error != 0) {
            errno = -error;
            return error == -ENOENT ? 0 : -1;
        }
        node->parent_ino = stat.parent_ino;
        darwin_image_found(node, &stat);
        walk->link = S_ISLNK(stat.mode);
        return 0;
    }
    for (;;) {
        const char *end = cursor + strcspn(cursor, "/");
        size_t length = (size_t)(end - cursor);
        bool last = *end == '\0';
        if (length > APFS_NAME_MAX) {
            errno = ENAMETOOLONG;
            return -1;
        }
        if (last) {
            node->parent_ino = directory;
            if (walk->creating && (node->mount->options.flags & MNT_RDONLY) == 0) {
                return 0;
            }
        }
        apfs_ino_t ino = 0;
        uint8_t type = 0;
        int error = reader->lookup(image, directory, cursor, length, &ino, &type, last ? &stat : nullptr);
        if (error == 0 && last && stat.ino != ino) {
            error = reader->getattr(image, ino, &stat);
        }
        if (error != 0) {
            errno = -error;
            return error == -ENOENT ? 0 : -1;
        }
        if (last) {
            darwin_image_found(node, &stat);
            walk->link = S_ISLNK(stat.mode);
            return 0;
        }
        directory = ino;
        cursor = end + 1;
    }
}
