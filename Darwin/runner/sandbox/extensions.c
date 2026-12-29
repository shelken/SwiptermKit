#include "runner/filesystem/nodes.h"

#include "runner/shim.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_types.h>
#include <stdlib.h>

extern int sandbox_query_approval_policy_for_path(const char *, const char *, char **);
extern char *sandbox_extension_issue_file(const char *, const char *, uint32_t);
extern char *sandbox_extension_issue_file_to_process(const char *, const char *, uint32_t, const audit_token_t *);

// The path that host code gets for the file as well, and for which it needs the extension.
static bool extension_path(const char *path, char host[PATH_MAX]) {
    DARWIN_NODE(node);
    return darwin_node_resolve_at(AT_FDCWD, path, true, &node) && darwin_node_translate(&node, "", host);
}

static int shim_sandbox_query_approval_policy_for_path(const char *operation, const char *path, char **category) {
    char host[PATH_MAX];
    int saved = errno;
    DARWIN_NODE(node);
    bool resolved = darwin_node_resolve_at(AT_FDCWD, path, true, &node) &&
                    darwin_node_ops(&node)->host_path(&node, host) == 0;
    errno = saved;
    if (!resolved) {
        // An unresolved path has no approval category. This query leaves errno alone.
        if (category) {
            *category = nullptr;
        }
        return 1;
    }
    return sandbox_query_approval_policy_for_path(operation, host, category);
}
DARWIN_SHIM(sandbox_query_approval_policy_for_path)

static char *shim_sandbox_extension_issue_file(const char *extension, const char *path, uint32_t flags) {
    char host[PATH_MAX];
    if (!extension_path(path, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file(extension, host, flags);
}
DARWIN_SHIM(sandbox_extension_issue_file)

static char *shim_sandbox_extension_issue_file_to_process(const char *extension, const char *path, uint32_t flags,
                                                          const audit_token_t *process) {
    char host[PATH_MAX];
    if (!extension_path(path, host)) {
        return nullptr;
    }
    return sandbox_extension_issue_file_to_process(extension, host, flags, process);
}
DARWIN_SHIM(sandbox_extension_issue_file_to_process)
