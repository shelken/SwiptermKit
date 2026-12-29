#include "shared/utmpx/utmpx.h"

#include "control/data.h"
#include "control/files.h"
#include "control/server.h"
#include "shared/container.h"
#include "shared/log.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static const char utmpx_path[] = "/private" _PATH_UTMPX;
static const char wtmpx_path[] = "/private" DARWIN_WTMPX;

static int database_create(const darwin_data *data, const char *path) {
    struct utmpx32 signature = {.ut_type = SIGNATURE};
    memcpy(signature.ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION));
    return darwin_data_store(data, path, 0644, &signature, sizeof(signature));
}

static int history_append(const darwin_data *data, const struct utmpx32 *slot) {
    DARWIN_NODE(node);
    struct stat info;
    if (!darwin_data_resolve(data, wtmpx_path, &node) || node.mount->ops->stat(&node, -1, &info) != 0) {
        return errno;
    }
    return !S_ISREG(info.st_mode)                                                          ? EINVAL
           : node.mount->ops->append(&node, slot, sizeof(*slot)) == (ssize_t)sizeof(*slot) ? 0
                                                                                           : errno;
}

// Where in the database the record belongs, or -1 when it is a new one.
static int slot_find(const void *content, size_t size, const struct utmpx *record, const struct utmpx *entry,
                     off_t *offset) {
    const struct utmpx32 *signature = content;
    if (size < sizeof(*signature) || signature->ut_type != SIGNATURE ||
        memcmp(signature->ut_user, DARWIN_UTMPX_VERSION, sizeof(DARWIN_UTMPX_VERSION)) != 0) {
        return EINVAL;
    }
    struct _utmpx db = {.fp = fmemopen((void *)content, size, "r")};
    if (db.fp == nullptr) {
        return errno;
    }
    darwin_setutxent(&db);
    const struct utmpx *found = darwin_getutxid(&db, entry);
    int error = 0;
    if (entry->ut_type == DEAD_PROCESS) {
        // The PTY may already have been assigned to a new session.
        bool other = found != nullptr && found->ut_pid != entry->ut_pid;
        bool ended = found == nullptr || found->ut_type != USER_PROCESS;
        error = other || (ended && (record->ut_type & UTMPX_DEAD_IF_CORRESPONDING_MASK) != 0) ? EINVAL : 0;
    }
    *offset = found != nullptr ? ftello(db.fp) - (off_t)sizeof(struct utmpx32) : -1;
    darwin_endutxent(&db);
    return error;
}

int darwin_utmpx_write(darwin_container *container, struct utmpx *record) {
    struct utmpx filled;
    const struct utmpx *entry = darwin_utmpx_working_copy(record, &filled, 0);
    if (entry == nullptr) {
        return errno ?: EINVAL;
    }
    DARWIN_NODE(node);
    void *content;
    size_t size;
    int error =
        darwin_data_resolve(container->data, utmpx_path, &node) ? darwin_node_load(&node, &content, &size) : errno;
    if (error != 0) {
        return error;
    }
    off_t offset;
    error = slot_find(content, size, record, entry, &offset);
    free(content);
    struct utmpx32 slot;
    darwin_utmpx_encode(entry, &slot);
    if (error == 0 && offset >= 0) {
        error = darwin_node_write(&node, &slot, sizeof(slot), offset);
    } else if (error == 0) {
        const darwin_volume_ops *ops = node.mount->ops;
        const darwin_node *file = &node;
        const struct utmpx32 *added = &slot;
        __block ssize_t written = 0;
        // Programs take the same lock, and then write at what they still consider to be the end.
        int locked = ops->lock(file, (off_t)size, ^{ written = ops->append(file, added, sizeof(*added)); });
        error = locked == 0 && written == (ssize_t)sizeof(slot) ? 0 : errno;
    }
    if (error != 0) {
        return error;
    }
    *record = *entry;
    error = history_append(container->data, &slot);
    if (error != 0) {
        darwin_log("wtmpx: %s\n", strerror(error));
    }
    darwin_utmpx_notify(container);
    return 0;
}

int darwin_utmpx_boot(darwin_container *container, char **error_message) {
    const darwin_data *data = container->data;
    int error = darwin_error(error_message, "prepare", utmpx_path, database_create(data, utmpx_path));
    if (error != 0) {
        return error;
    }
    bool kept;
    {
        DARWIN_NODE(node);
        struct stat info;
        kept = darwin_data_resolve(data, wtmpx_path, &node) && node.exists &&
               node.mount->ops->stat(&node, -1, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0;
    }
    error = kept ? 0 : darwin_error(error_message, "prepare", wtmpx_path, database_create(data, wtmpx_path));
    if (error != 0) {
        return error;
    }
    struct utmpx boot = {.ut_type = BOOT_TIME};
    TIMESPEC_TO_TIMEVAL(&boot.ut_tv, &container->registry->boot_time);
    return darwin_error(error_message, "write", utmpx_path, darwin_utmpx_write(container, &boot));
}
