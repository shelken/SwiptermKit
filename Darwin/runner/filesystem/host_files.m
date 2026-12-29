#include "runner/filesystem/filesystem.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <stdio.h>

static dispatch_io_t shim_dispatch_io_create_with_path(dispatch_io_type_t type, const char *path, int flags,
                                                       mode_t mode, dispatch_queue_t queue, void (^cleanup)(int error))
    __attribute__((ns_returns_retained)) {
    if (path[0] != '/') {
        return nil;
    }
    int fd = darwin_open_at(AT_FDCWD, path, flags | O_NONBLOCK, mode);
    if (fd < 0) {
        char missing[DARWIN_PATH_MAX];
        snprintf(missing, sizeof(missing), "%s/missing", darwin_runtime.run_path);
        return dispatch_io_create_with_path(type, missing, 0, 0, queue, cleanup);
    }
    dispatch_io_t channel = dispatch_io_create(type, fd, queue, ^(int error) {
        shim_close(fd);
        cleanup(error);
    });
    if (channel == nil) {
        shim_close(fd);
    }
    return channel;
}
DARWIN_SHIM(dispatch_io_create_with_path)

static dispatch_io_t shim_dispatch_io_create_with_path_f(dispatch_io_type_t type, const char *path, int flags,
                                                         mode_t mode, dispatch_queue_t queue, void *context,
                                                         void (*cleanup)(void *context, int error))
    __attribute__((ns_returns_retained)) {
    return shim_dispatch_io_create_with_path(type, path, flags, mode, queue, ^(int error) {
        if (cleanup != nullptr) {
            cleanup(context, error);
        }
    });
}
DARWIN_SHIM(dispatch_io_create_with_path_f)
