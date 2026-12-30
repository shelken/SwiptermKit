#include "LibSwiptermDarwin.h"
#include "shared/container.h"
#include "shared/ipc.h"
#include "shared/namespace.h"
#include "shared/socket_address.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

int swipterm_darwin_device_listen(swipterm_darwin_container *container) {
    if (!container) {
        errno = EINVAL;
        return -1;
    }
    unlinkat(container->run_lock, "device.sock", 0);
    return ipc_socket(container, "device.sock", true);
}

int swipterm_darwin_usbmux_connect(swipterm_darwin_container *container) {
    if (!container) {
        errno = EINVAL;
        return -1;
    }
    DARWIN_NODE(node);
    if (!darwin_namespace_resolve(container, "/var/run/usbmuxd", true, &node)) {
        return -1;
    }
    if (!node.exists) {
        errno = ENOENT;
        return -1;
    }
    if (!S_ISSOCK(node.host.st_mode)) {
        errno = ENOTSOCK;
        return -1;
    }
    char host[PATH_MAX];
    if (node.mount->ops->endpoint(&node, host) != 0) {
        return -1;
    }
    darwin_socket_address address;
    int error = darwin_socket_address_set(container->registry->socket_dir, host, &address);
    if (error != 0) {
        errno = error;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int enabled = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (!darwin_socket_address_enter(&address)) {
        error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    int result = connect(fd, (const struct sockaddr *)&address.storage, address.length);
    error = errno;
    darwin_socket_address_leave(&address);
    if (result != 0) {
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}
