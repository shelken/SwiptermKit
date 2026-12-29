#include "control/data.h"
#include "control/files.h"
#include "control/system.h"
#include "shared/log.h"
#include "shared/metadata.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEMPLATE_PATH "/System/Library/Templates/Data"

static const char template_state_path[] = "/.swipterm-template";

typedef char sha256_digest[2 * CC_SHA256_DIGEST_LENGTH + 1];

typedef struct {
    FILE *file;
    char *line;
    size_t capacity;
    const char *path;
} template_state;

typedef struct {
    darwin_data *data;
    darwin_data *system;
    template_state previous;
    FILE *next;
    darwin_progress progress;
    double fraction;
    char **error_message;
} template_merge;

typedef struct {
    char **paths;
    size_t count;
    size_t capacity;
} path_list;

static int path_list_add(path_list *list, const char *path) {
    if (list->count == list->capacity) {
        size_t next = list->capacity == 0 ? 64 : list->capacity * 2;
        char **grown = realloc(list->paths, next * sizeof(*grown));
        if (grown == nullptr) {
            return ENOMEM;
        }
        list->paths = grown;
        list->capacity = next;
    }
    list->paths[list->count] = strdup(path);
    return list->paths[list->count++] != nullptr ? 0 : ENOMEM;
}

static void path_list_free(path_list *list) {
    darwin_names_free(list->paths, list->count);
    *list = (path_list){};
}

static int compare_path(const void *left, const void *right) {
    return strcmp(*(char *const *)left, *(char *const *)right);
}

static int collect_entries(const darwin_node *directory, const char *prefix, path_list *list) {
    char **names = nullptr;
    size_t count = 0;
    int error = darwin_node_names(directory, &names, &count);
    if (error != 0) {
        return error;
    }
    darwin_node *child = count == 0 ? nullptr : calloc(1, sizeof(*child));
    if (count != 0 && child == nullptr) {
        error = ENOMEM;
    }
    for (size_t i = 0; error == 0 && i < count; ++i) {
        char relative[DARWIN_PATH_MAX];
        if (snprintf(relative, sizeof(relative), "%s/%s", prefix, names[i]) >= (int)sizeof(relative)) {
            error = ENAMETOOLONG;
            break;
        }
        if (!darwin_node_child(directory, names[i], child)) {
            error = errno;
            break;
        }
        if (!child->exists) {
            continue;
        }
        error = path_list_add(list, relative);
        if (error == 0 && S_ISDIR(child->host.st_mode)) {
            error = collect_entries(child, relative, list);
        }
    }
    if (child != nullptr) {
        darwin_node_release(child);
        free(child);
    }
    darwin_names_free(names, count);
    return error;
}

static const char *state_find(template_state *state, const char *relative) {
    if (state->file == nullptr) {
        return nullptr;
    }
    while (state->path == nullptr || strcmp(state->path, relative) < 0) {
        ssize_t length = getline(&state->line, &state->capacity, state->file);
        if (length < 0) {
            return nullptr;
        }
        if (length <= (ssize_t)sizeof(sha256_digest) || state->line[sizeof(sha256_digest) - 1] != ' ') {
            state->path = nullptr;
            continue;
        }
        if (state->line[length - 1] == '\n') {
            state->line[length - 1] = '\0';
        }
        state->line[sizeof(sha256_digest) - 1] = '\0';
        state->path = state->line + sizeof(sha256_digest);
    }
    return !strcmp(state->path, relative) ? state->line : nullptr;
}

static int report(template_merge *merge) {
    return darwin_progress_report(&merge->progress, merge->fraction, merge->error_message);
}

static int node_digest(template_merge *merge, const darwin_node *node, mode_t mode, sha256_digest digest) {
    if (!node->exists) {
        return ENOENT;
    }
    if ((node->host.st_mode & S_IFMT) != (mode & S_IFMT)) {
        return EEXIST;
    }
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    if (S_ISLNK(mode)) {
        char target[PATH_MAX];
        ssize_t length = darwin_node_ops(node)->readlink(node, -1, target, sizeof(target));
        if (length < 0) {
            return errno;
        }
        CC_SHA256_Update(&context, target, (CC_LONG)length);
    } else {
        uint8_t buffer[65536];
        ssize_t length;
        for (off_t offset = 0; (length = darwin_node_ops(node)->read_at(node, buffer, sizeof(buffer), offset)) != 0;
             offset += length) {
            int error = length < 0 ? errno : report(merge);
            if (error != 0) {
                return error;
            }
            CC_SHA256_Update(&context, buffer, (CC_LONG)length);
        }
    }
    uint8_t bytes[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(bytes, &context);
    for (size_t index = 0; index < sizeof(bytes); ++index) {
        snprintf(digest + 2 * index, 3, "%02x", bytes[index]);
    }
    return 0;
}

static int install(template_merge *merge, const darwin_attr *attr, const darwin_node *from, const darwin_node *to) {
    if (S_ISLNK(attr->mode)) {
        char target[PATH_MAX];
        ssize_t length = darwin_node_ops(from)->readlink(from, -1, target, sizeof(target) - 1);
        if (length < 0) {
            return errno;
        }
        target[length] = '\0';
        const char *link = target;
        return darwin_node_replace(to, ^(darwin_node *temporary) {
            return darwin_node_ops(temporary)->symlink(temporary, link, attr) == 0 ? 0 : errno;
        });
    }
    return darwin_node_replace(to, ^(darwin_node *temporary) {
        return darwin_node_ops(temporary)->make(temporary, attr) != 0
                   ? errno
                   : darwin_node_copy(from, temporary, ^(size_t) { return report(merge); });
    });
}

static int merge_entry(template_merge *merge, const darwin_attr *attr, const darwin_node *source, const char *path) {
    DARWIN_NODE(target);
    if (!darwin_data_resolve(merge->data, path, &target)) {
        return errno;
    }
    if (S_ISDIR(attr->mode)) {
        return target.exists                                        ? S_ISDIR(target.host.st_mode) ? 0 : ENOTDIR
               : darwin_node_ops(&target)->make(&target, attr) == 0 ? 0
                                                                    : errno;
    }
    sha256_digest wanted;
    int error = node_digest(merge, source, attr->mode, wanted);
    if (error != 0) {
        return error;
    }
    const char *record = state_find(&merge->previous, path + 1);
    sha256_digest current;
    int found = node_digest(merge, &target, attr->mode, current);
    if (found == 0 && !strcmp(current, wanted)) {
        record = wanted;
    } else if (record == nullptr ? found == ENOENT : found == 0 && !strcmp(current, record)) {
        error = install(merge, attr, source, &target);
        if (error != 0) {
            return error;
        }
        record = wanted;
    } else if (found != 0 && found != ENOENT && found != EEXIST) {
        return found;
    }
    return record != nullptr && fprintf(merge->next, "%s %s\n", record, path + 1) < 0 ? errno : 0;
}

static int merge_entries(template_merge *merge) {
    DARWIN_NODE(root);
    if (!darwin_data_resolve(merge->system, TEMPLATE_PATH, &root)) {
        return darwin_error(merge->error_message, "open", TEMPLATE_PATH, errno);
    }
    if (!root.exists) {
        return darwin_error(merge->error_message, "open", TEMPLATE_PATH, ENOENT);
    }
    path_list entries = {};
    int error = collect_entries(&root, "", &entries);
    if (error != 0) {
        path_list_free(&entries);
        return darwin_error(merge->error_message, "read", TEMPLATE_PATH, error);
    }
    if (entries.count > 1) {
        qsort(entries.paths, entries.count, sizeof(*entries.paths), compare_path);
    }
    for (size_t i = 0; i < entries.count; ++i) {
        const char *path = entries.paths[i];
        char source_path[DARWIN_PATH_MAX];
        if (snprintf(source_path, sizeof(source_path), TEMPLATE_PATH "%s", path) >= (int)sizeof(source_path)) {
            error = darwin_error(merge->error_message, "install", path, ENAMETOOLONG);
            break;
        }
        DARWIN_NODE(source);
        if (!darwin_data_resolve(merge->system, source_path, &source) || !source.exists) {
            error = darwin_error(merge->error_message, "install", path, source.exists ? errno : ENOENT);
            break;
        }
        darwin_attr attr;
        darwin_node_attr(&source, &attr);
        merge->fraction = (double)i / (double)entries.count;
        error = merge_entry(merge, &attr, &source, path) ?: report(merge);
        if (error != 0) {
            error = darwin_error(merge->error_message, "install", path, error);
            break;
        }
    }
    path_list_free(&entries);
    return error;
}

static int merge_template(template_merge *merge, const char *digest) {
    char *content = nullptr;
    size_t size = 0;
    merge->next = open_memstream(&content, &size);
    int error = merge->next == nullptr || fprintf(merge->next, "%s\n", digest) < 0 ? errno : 0;
    error = darwin_error(merge->error_message, "record", TEMPLATE_PATH, error) ?: merge_entries(merge);
    if (merge->next != nullptr && fclose(merge->next) != 0 && error == 0) {
        error = darwin_error(merge->error_message, "record", TEMPLATE_PATH, errno);
    }
    if (error == 0) {
        error = darwin_error(merge->error_message, "write", template_state_path,
                             darwin_data_store(merge->data, template_state_path, 0644, content, size));
    }
    free(content);
    return error;
}

static bool state_is_current(template_state *state, const char *digest) {
    ssize_t length = getline(&state->line, &state->capacity, state->file);
    size_t digest_length = strlen(digest);
    bool current = length == (ssize_t)digest_length + 1 && state->line[digest_length] == '\n' &&
                   memcmp(state->line, digest, digest_length) == 0;
    rewind(state->file);
    return current;
}

static int prepare(template_merge *merge, const char *system_path) {
    char digest[DARWIN_SYSTEM_DIGEST_SIZE];
    int error = darwin_system_digest_of(merge->system, digest);
    if (error != 0) {
        return darwin_error(merge->error_message, "read the digest of", system_path, error);
    }
    DARWIN_NODE(node);
    void *content = nullptr;
    size_t size = 0;
    error =
        darwin_data_resolve(merge->data, template_state_path, &node) ? darwin_node_load(&node, &content, &size) : errno;
    if (error == 0 && size > 0) {
        merge->previous.file = fmemopen(content, size, "r");
        error = merge->previous.file == nullptr ? errno : 0;
    }
    if (error != 0 && error != ENOENT) {
        darwin_error(merge->error_message, "read", template_state_path, error);
    } else if (merge->previous.file == nullptr || !state_is_current(&merge->previous, digest)) {
        error = merge_template(merge, digest);
    }
    if (merge->previous.file != nullptr) {
        fclose(merge->previous.file);
    }
    free(merge->previous.line);
    free(content);
    return error;
}

int swipterm_darwin_data_prepare(const char *system_path, const char *data_path,
                                 swipterm_darwin_progress_handler progress, void *context, char **error_message) {
    template_merge merge = {.error_message = error_message};
    int error = darwin_data_open(data_path, &(darwin_data_options){}, &merge.data, error_message);
    if (error != 0) {
        return error;
    }
    merge.progress = (darwin_progress){.data = merge.data, .handler = progress, .context = context};
    error = darwin_data_open(system_path, &(darwin_data_options){.read_only = true, .immutable = true}, &merge.system,
                             error_message);
    if (error == 0) {
        error = prepare(&merge, system_path);
        darwin_data_close(merge.system, nullptr);
    }
    int failed = darwin_data_close(merge.data, error == 0 ? error_message : nullptr);
    return error ?: failed;
}
