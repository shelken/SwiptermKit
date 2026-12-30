#include "runner/filesystem/descriptors.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "shared/ipc.h"
#ifdef DARWIN_WORKER
#include "worker/control.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

static int connect_device(void) {
#ifdef DARWIN_WORKER
    worker_taint();
#endif
    int fd = ipc_socket(&darwin_runtime, "device.sock", false);
    if (fd < 0) {
        return -1;
    }
    int guest_fd = darwin_fd_created((fcntl)(fd, F_DUPFD_CLOEXEC, 3));
    int saved = errno;
    (close)(fd);
    errno = saved;
    return guest_fd;
}
DARWIN_SHIM_AS(swipterm_device_connect, connect_device)
