#include "runner/filesystem/host_files.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/vfd.h"
#include "runner/runtime.h"
#include "runner/shim.h"

#include <aio.h>
#include <execinfo.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern int fileport_makeport(int fd, mach_port_t *port);

// MARK: - Dispatch

void darwin_host_file_source(dispatch_source_type_t type, uintptr_t handle) {
    if (type == DISPATCH_SOURCE_TYPE_READ || type == DISPATCH_SOURCE_TYPE_WRITE || type == DISPATCH_SOURCE_TYPE_VNODE) {
        darwin_vfd_use_host((int)handle);
    }
}

#ifndef DARWIN_WORKER
static dispatch_source_t shim_dispatch_source_create(dispatch_source_type_t type, uintptr_t handle, uintptr_t mask,
                                                     dispatch_queue_t queue) __attribute__((ns_returns_retained)) {
    darwin_host_file_source(type, handle);
    return dispatch_source_create(type, handle, mask, queue);
}
DARWIN_SHIM(dispatch_source_create)
#endif

static dispatch_io_t shim_dispatch_io_create(dispatch_io_type_t type, dispatch_fd_t fd, dispatch_queue_t queue,
                                             void (^cleanup)(int error)) __attribute__((ns_returns_retained)) {
    darwin_vfd_use_host(fd);
    return dispatch_io_create(type, fd, queue, cleanup);
}
DARWIN_SHIM(dispatch_io_create)

static dispatch_io_t shim_dispatch_io_create_f(dispatch_io_type_t type, dispatch_fd_t fd, dispatch_queue_t queue,
                                               void *context, void (*cleanup)(void *context, int error))
    __attribute__((ns_returns_retained)) {
    darwin_vfd_use_host(fd);
    return dispatch_io_create(type, fd, queue, ^(int error) {
        if (cleanup != nullptr) {
            cleanup(context, error);
        }
    });
}
DARWIN_SHIM(dispatch_io_create_f)

static void shim_dispatch_read(dispatch_fd_t fd, size_t length, dispatch_queue_t queue,
                               void (^handler)(dispatch_data_t data, int error)) {
    darwin_vfd_use_host(fd);
    dispatch_read(fd, length, queue, handler);
}
DARWIN_SHIM(dispatch_read)

static void shim_dispatch_read_f(dispatch_fd_t fd, size_t length, dispatch_queue_t queue, void *context,
                                 void (*handler)(void *context, dispatch_data_t data, int error)) {
    darwin_vfd_use_host(fd);
    dispatch_read(fd, length, queue, ^(dispatch_data_t data, int error) {
        if (handler != nullptr) {
            handler(context, data, error);
        }
    });
}
DARWIN_SHIM(dispatch_read_f)

static void shim_dispatch_write(dispatch_fd_t fd, dispatch_data_t data, dispatch_queue_t queue,
                                void (^handler)(dispatch_data_t data, int error)) {
    darwin_vfd_use_host(fd);
    dispatch_write(fd, data, queue, handler);
}
DARWIN_SHIM(dispatch_write)

static void shim_dispatch_write_f(dispatch_fd_t fd, dispatch_data_t data, dispatch_queue_t queue, void *context,
                                  void (*handler)(void *context, dispatch_data_t data, int error)) {
    darwin_vfd_use_host(fd);
    dispatch_write(fd, data, queue, ^(dispatch_data_t remaining, int error) {
        if (handler != nullptr) {
            handler(context, remaining, error);
        }
    });
}
DARWIN_SHIM(dispatch_write_f)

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
    darwin_vfd_use_host(fd);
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

// MARK: - Kernel & XPC descriptor handoff

static int shim_aio_read(struct aiocb *request) {
    darwin_vfd_use_host(request->aio_fildes);
    return aio_read(request);
}
DARWIN_SHIM(aio_read)

static int shim_aio_write(struct aiocb *request) {
    darwin_vfd_use_host(request->aio_fildes);
    return aio_write(request);
}
DARWIN_SHIM(aio_write)

static int shim_aio_fsync(int operation, struct aiocb *request) {
    darwin_vfd_use_host(request->aio_fildes);
    return aio_fsync(operation, request);
}
DARWIN_SHIM(aio_fsync)

static int shim_lio_listio(int mode, struct aiocb *const list[], int count, struct sigevent *event) {
    for (int i = 0; i < count; ++i) {
        if (list[i] != nullptr) {
            darwin_vfd_use_host(list[i]->aio_fildes);
        }
    }
    return lio_listio(mode, list, count, event);
}
DARWIN_SHIM(lio_listio)

static xpc_object_t shim_xpc_fd_create(int fd) __attribute__((ns_returns_retained)) {
    darwin_vfd_use_host(fd);
    return xpc_fd_create(fd);
}
DARWIN_SHIM(xpc_fd_create)

static void shim_xpc_array_set_fd(xpc_object_t array, size_t index, int fd) {
    darwin_vfd_use_host(fd);
    xpc_array_set_fd(array, index, fd);
}
DARWIN_SHIM(xpc_array_set_fd)

static void shim_xpc_dictionary_set_fd(xpc_object_t dictionary, const char *key, int fd) {
    darwin_vfd_use_host(fd);
    xpc_dictionary_set_fd(dictionary, key, fd);
}
DARWIN_SHIM(xpc_dictionary_set_fd)

static int shim_fileport_makeport(int fd, mach_port_t *port) {
    darwin_vfd_use_host(fd);
    return fileport_makeport(fd, port);
}
DARWIN_SHIM(fileport_makeport)

static int shim_sendfile(int fd, int s, off_t offset, off_t *len, struct sf_hdtr *hdtr, int flags) {
    darwin_vfd_use_host(fd);
    return sendfile(fd, s, offset, len, hdtr, flags);
}
DARWIN_SHIM(sendfile)

static void shim_backtrace_symbols_fd(void *const *buffer, int size, int fd) {
    darwin_vfd_use_host(fd);
    backtrace_symbols_fd(buffer, size, fd);
}
DARWIN_SHIM(backtrace_symbols_fd)
