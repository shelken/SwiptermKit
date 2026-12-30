#include "runner/filesystem/descriptors.h"

#include "runner/filesystem/filesystem.h"
#include "runner/filesystem/kqueue.h"
#include "runner/filesystem/vfd.h"
#include "runner/process/limits.h"
#include "runner/runtime.h"
#include "runner/shim.h"
#include "runner/system/ports.h"
#include "shared/files.h"
#include "shared/metadata.h"
#include "shared/volume.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/param.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef DARWIN_WORKER
#include "worker/control.h"
#include "worker/process.h"
#include "worker/program.h"
#include "worker/terminal.h"

enum : int { GUEST_FD_FLOOR = 64 };
#endif

static int reserve_start;
static _Atomic int soft_limit;
static struct rlimit full_limit;
static struct rlimit host_limit;
static bool host_limit_known;
static unsigned unlimited_depth;
static size_t main_stack_size;

static _Atomic uint8_t udp_flags[DARWIN_MAX_FILES];
static uint16_t udp_next[DARWIN_MAX_FILES];

uint8_t darwin_udp_flags(int fd) {
    return (unsigned)fd < DARWIN_MAX_FILES ? atomic_load_explicit(&udp_flags[fd], memory_order_relaxed) : 0;
}

void darwin_udp_mark(int fd, uint8_t flags) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || (darwin_udp_flags(fd) & flags) == flags) {
        return;
    }
    pthread_mutex_lock(&darwin_locks.ports);
    int current = fd;
    do {
        udp_flags[current] |= flags;
        current = udp_next[current] - 1;
    } while (current >= 0 && current != fd);
    pthread_mutex_unlock(&darwin_locks.ports);
}

static void udp_replace(int fd, int source) {
    if ((unsigned)fd >= DARWIN_MAX_FILES || fd == source || (!darwin_udp_flags(fd) && !darwin_udp_flags(source))) {
        return;
    }
    pthread_mutex_lock(&darwin_locks.ports);
    if (udp_next[fd]) {
        int previous = udp_next[fd] - 1;
        while (udp_next[previous] != fd + 1) {
            previous = udp_next[previous] - 1;
        }
        udp_next[previous] = udp_next[fd] == previous + 1 ? 0 : udp_next[fd];
        udp_next[fd] = 0;
    }
    udp_flags[fd] = darwin_udp_flags(source);
    if (udp_flags[fd]) {
        udp_next[fd] = udp_next[source] ?: source + 1;
        udp_next[source] = fd + 1;
    }
    pthread_mutex_unlock(&darwin_locks.ports);
}

int darwin_fd_init(void) {
#ifdef DARWIN_WORKER
    main_stack_size = 8 << 20;
#else
    main_stack_size = pthread_get_stacksize_np(pthread_self());
#endif
    struct rlimit inherited;
    if (getrlimit(RLIMIT_NOFILE, &inherited)) {
        return errno;
    }
    rlim_t maximum = darwin_runtime.registry->max_files + DARWIN_RESERVED_FDS;
#ifdef DARWIN_WORKER
    // The system may give an extension less than the app that hosts the container.
    maximum = MIN(maximum, inherited.rlim_max);
    if (maximum <= DARWIN_RESERVED_FDS) {
        return EMFILE;
    }
    if (darwin_self) {
        darwin_self->max_files = MIN(darwin_self->max_files, (int)maximum - DARWIN_RESERVED_FDS);
    }
#endif
    reserve_start = (int)maximum - DARWIN_RESERVED_FDS;
    soft_limit = darwin_guest.prepared ? (int)MIN(inherited.rlim_cur, (rlim_t)reserve_start) : reserve_start;
    full_limit = (struct rlimit){maximum, maximum};
    if (setrlimit(RLIMIT_NOFILE, &full_limit)) {
        return errno;
    }
    host_limit = full_limit;
    host_limit_known = true;
    return 0;
}

int darwin_fd_enter(void) {
    struct rlimit limit = {soft_limit, full_limit.rlim_max};
    if (setrlimit(RLIMIT_NOFILE, &limit)) {
        return errno;
    }
    host_limit = limit;
    host_limit_known = true;
    return 0;
}

void darwin_fd_limit_updated(const struct rlimit *limit) {
    pthread_mutex_lock(&darwin_locks.fd);
    host_limit = *limit;
    host_limit_known = true;
    pthread_mutex_unlock(&darwin_locks.fd);
}

static int reserve_fd(int fd) {
    // XNU checks the soft limit for F_DUPFD and dup2, including already-open targets.
    if (!host_limit_known) {
        if (getrlimit(RLIMIT_NOFILE, &host_limit)) {
            return -1;
        }
        host_limit_known = true;
    }
    struct rlimit previous = host_limit;
    bool raise = unlimited_depth == 0 && previous.rlim_cur < full_limit.rlim_cur;
    if (raise && setrlimit(RLIMIT_NOFILE, &full_limit)) {
        return -1;
    }
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, reserve_start);
    if (copy < 0 && !raise && unlimited_depth == 0 && (errno == EINVAL || errno == EMFILE)) {
        if (getrlimit(RLIMIT_NOFILE, &previous) == 0 && previous.rlim_cur < full_limit.rlim_cur &&
            setrlimit(RLIMIT_NOFILE, &full_limit) == 0) {
            host_limit = previous;
            raise = true;
            copy = fcntl(fd, F_DUPFD_CLOEXEC, reserve_start);
        }
    }
    if (raise && setrlimit(RLIMIT_NOFILE, &previous)) {
        abort();
    }
    return copy;
}

int darwin_fd_reserve(int fd) {
    pthread_mutex_lock(&darwin_locks.fd);
    int copy = reserve_fd(fd);
    pthread_mutex_unlock(&darwin_locks.fd);
    return copy;
}

int darwin_fd_replace(int source_fd, int target_fd) {
    pthread_mutex_lock(&darwin_locks.fd);
    int result = (dup2)(source_fd, target_fd);
    int saved = errno;
    pthread_mutex_unlock(&darwin_locks.fd);
    (close)(source_fd);
    errno = saved;
    return result;
}

void darwin_fd_unlimited_enter(void) {
    pthread_mutex_lock(&darwin_locks.fd);
    if (unlimited_depth++ == 0 && host_limit_known && host_limit.rlim_cur < full_limit.rlim_cur) {
        setrlimit(RLIMIT_NOFILE, &full_limit);
    }
    pthread_mutex_unlock(&darwin_locks.fd);
}

void darwin_fd_unlimited_leave(void) {
    pthread_mutex_lock(&darwin_locks.fd);
    if (unlimited_depth > 0 && --unlimited_depth == 0 && host_limit_known &&
        host_limit.rlim_cur < full_limit.rlim_cur) {
        setrlimit(RLIMIT_NOFILE, &host_limit);
    }
    pthread_mutex_unlock(&darwin_locks.fd);
}

#ifdef DARWIN_WORKER
void darwin_fd_unlimited_restored(void) {
    unlimited_depth = 0;
}
#endif

int darwin_fd_unlimited(int (^operation)(void)) {
    pthread_mutex_lock(&darwin_locks.fd);
    int result = -1;
    if (host_limit_known || getrlimit(RLIMIT_NOFILE, &host_limit) == 0) {
        host_limit_known = true;
        struct rlimit previous = host_limit;
        bool raise = unlimited_depth == 0 && previous.rlim_cur < full_limit.rlim_cur;
        if (!raise || setrlimit(RLIMIT_NOFILE, &full_limit) == 0) {
            result = operation();
            int saved = errno;
            if (raise && setrlimit(RLIMIT_NOFILE, &previous)) {
                abort();
            }
            errno = saved;
        }
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result;
}

int darwin_fd_private(int fd) {
    if (fd < 0 || fd >= reserve_start) {
        return fd;
    }
    int copy = darwin_fd_reserve(fd);
    int saved = errno;
    (close)(fd);
    errno = saved;
    return copy;
}

bool darwin_fd_public(int fd) {
    return (unsigned)fd < (unsigned)reserve_start;
}

static int lift_fd(int fd) {
#ifdef DARWIN_WORKER
    if (fd > STDERR_FILENO && fd < GUEST_FD_FLOOR && soft_limit > GUEST_FD_FLOOR) {
        int saved = errno;
        int flags = fcntl(fd, F_GETFD);
        if (flags >= 0) {
            int command = (flags & FD_CLOEXEC) ? F_DUPFD_CLOEXEC : F_DUPFD;
            int lifted = fcntl(fd, command, GUEST_FD_FLOOR);
            if (lifted >= 0) {
                if (lifted < soft_limit) {
                    if (flags & FD_CLOFORK) {
                        fcntl(lifted, F_SETFD, flags);
                    }
                    (close)(fd);
                    errno = saved;
                    return lifted;
                }
                (close)(lifted);
            }
        }
        errno = saved;
    }
#endif
    return fd;
}

int darwin_fd_lift(int fd) {
    if (fd < 0) {
        return -1;
    }
    fd = lift_fd(fd);
    if (fd >= soft_limit) {
        (close)(fd);
        errno = EMFILE;
        return -1;
    }
    return fd;
}

static int prepare_fd(int fd) {
    fd = darwin_fd_lift(fd);
    if (fd < 0) {
        return -1;
    }
    darwin_vfd_replaced(fd);
    udp_replace(fd, -1);
    return fd;
}

int darwin_fd_created(int fd) {
    fd = prepare_fd(fd);
#ifdef DARWIN_WORKER
    if (fd >= 0) {
        terminal_mark_non_terminal(fd);
        stdio_reopened(fd);
    }
#endif
    return fd;
}

int darwin_fd_received(int fd) {
    fd = prepare_fd(fd);
#ifdef DARWIN_WORKER
    if (fd >= 0) {
        terminal_forget(fd);
        stdio_reopened(fd);
    }
#endif
    return fd;
}

int darwin_fd_created_from(int fd, int source, bool allow_lift) {
    if (fd < 0) {
        return -1;
    }
    if (allow_lift) {
        fd = lift_fd(fd);
    }
    if (fd < 0) {
        return -1;
    }
    darwin_vfd_replaced(fd);
    if (fd >= soft_limit) {
        (close)(fd);
        errno = EMFILE;
        return -1;
    }
    udp_replace(fd, source);
    darwin_kqueue_copied(source, fd);
#ifdef DARWIN_WORKER
    terminal_inherit(source, fd);
    stdio_reopened(fd);
#endif
    return fd;
}

static int finish_fd_pair(const int pair[2], int out[2]) {
    int first = darwin_fd_created(pair[0]);
    if (first < 0) {
        int saved = errno;
        (close)(pair[1]);
        errno = saved;
        return -1;
    }
    int second = darwin_fd_created(pair[1]);
    if (second < 0) {
        int saved = errno;
        close(first);
        errno = saved;
        return -1;
    }
    out[0] = first;
    out[1] = second;
    return 0;
}

bool darwin_fd_visible(int fd) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        return true;
    }
    bool visible = darwin_fd_public(fd);
#ifdef DARWIN_WORKER
    visible = visible && (terminal_known_fd(fd) || (!program_host_file(fd) && !program_guarded_fd(fd)));
#endif
    if (!visible) {
        errno = EBADF;
    }
    return visible;
}

int shim_close(int fd) {
    bool listener = darwin_ports_tracked(fd);
    udp_replace(fd, -1);
#ifdef DARWIN_WORKER
    int result = darwin_fd_public(fd) ? guest_close(fd) : shim_fail(EBADF);
#else
    int result = 1;
    if (darwin_fd_public(fd)) {
        result = darwin_vfd_close(fd);
    }
    if (result == 1) {
        result = darwin_fd_visible(fd) ? close(fd) : -1;
    }
#endif
    if (listener) {
        darwin_ports_update();
    }
    return result;
}
DARWIN_SHIM(close)

int shim_dup(int fd) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_dup(fd, 0, false, false);
    }
    return darwin_fd_created_from(dup(fd), fd, true);
}
DARWIN_SHIM(dup)

static int duplicate(int source, int target, bool cloexec) {
    bool listener = source != target && darwin_ports_tracked(target);
    if (!darwin_fd_visible(source) || !darwin_fd_visible(target)) {
        return -1;
    }
    int result = darwin_vfd_dup2(source, target, cloexec);
    if (result == -2) {
        if (source != target) {
            if (fcntl(source, F_GETFD) < 0) {
                return -1;
            }
            darwin_kqueue_forget(target);
        }
        pthread_mutex_lock(&darwin_locks.fd);
        result = dup2(source, target);
        if (result >= 0 && cloexec && fcntl(target, F_SETFD, FD_CLOEXEC) < 0) {
            darwin_close(target);
            result = -1;
        }
        pthread_mutex_unlock(&darwin_locks.fd);
        if (result >= 0) {
            darwin_kqueue_copied(source, target);
        }
    }
    if (result >= 0) {
        udp_replace(target, source);
    }
    if (listener) {
        darwin_ports_update();
    }
    return result;
}

int shim_dup2(int fd, int target) {
    return duplicate(fd, target, false);
}
DARWIN_SHIM(dup2)

static int shim_dup3(int source, int target, int flags) {
    if (source == target || (flags & ~O_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }
    return duplicate(source, target, flags & O_CLOEXEC);
}
DARWIN_SHIM(dup3)

static int shim_pipe(int fds[2]) {
    int pair[2];
    pthread_mutex_lock(&darwin_locks.fd);
    int result = pipe(pair);
    pthread_mutex_unlock(&darwin_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_SHIM(pipe)

static int shim_pipe2(int fds[2], int flags) {
    if (flags & ~(O_CLOEXEC | O_NONBLOCK)) {
        errno = EINVAL;
        return -1;
    }
    int pair[2];
    pthread_mutex_lock(&darwin_locks.fd);
    int result = pipe(pair);
    if (!result) {
        for (unsigned i = 0; i < 2; ++i) {
            if (((flags & O_CLOEXEC) && fcntl(pair[i], F_SETFD, FD_CLOEXEC) < 0) ||
                ((flags & O_NONBLOCK) && fcntl(pair[i], F_SETFL, O_NONBLOCK) < 0)) {
                int saved = errno;
                (close)(pair[0]);
                (close)(pair[1]);
                errno = saved;
                result = -1;
                break;
            }
        }
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return result == 0 ? finish_fd_pair(pair, fds) : -1;
}
DARWIN_SHIM(pipe2)

static int shim_socket(int domain, int type, int protocol) {
    int fd = darwin_fd_created(socket(domain, type, protocol));
    if ((domain == AF_INET || domain == AF_INET6) && type == SOCK_DGRAM) {
        darwin_udp_mark(fd, DARWIN_UDP_SOCKET);
    }
    return fd;
}
DARWIN_SHIM(socket)

static int shim_socketpair(int domain, int type, int protocol, int fds[2]) {
    int pair[2];
    if (socketpair(domain, type, protocol, pair) != 0) {
        return -1;
    }
    return finish_fd_pair(pair, fds);
}
DARWIN_SHIM(socketpair)

int shim_kqueue(void) {
    return darwin_kqueue_created(darwin_fd_created(kqueue()));
}
DARWIN_SHIM(kqueue)

int shim_getrlimit(int resource, struct rlimit *limit) {
    if (resource == RLIMIT_STACK) {
        // The host reports the limit of its own programs, while the runner is linked with a stack of the size that
        // macOS gives to programs, which XNU then keeps fixed.
        *limit = (struct rlimit){main_stack_size, main_stack_size};
        return 0;
    }
    if (resource == RLIMIT_NPROC) {
        return darwin_process_limit_get(limit);
    }
    if (resource != RLIMIT_NOFILE) {
        return getrlimit(resource, limit);
    }
    pthread_mutex_lock(&darwin_locks.fd);
    *limit = (struct rlimit){soft_limit, darwin_self->max_files};
    pthread_mutex_unlock(&darwin_locks.fd);
    return 0;
}
DARWIN_SHIM(getrlimit)

int shim_getdtablesize(void) {
    return soft_limit;
}
DARWIN_SHIM(getdtablesize)

int shim_setrlimit(int resource, const struct rlimit *limit) {
    if (resource == RLIMIT_NPROC) {
        return darwin_process_limit_set(limit);
    }
#ifdef DARWIN_WORKER
    struct rlimit current;
    if (resource != RLIMIT_NOFILE && getrlimit(resource, &current) == 0 && limit->rlim_max < current.rlim_max) {
        worker_taint();
    }
#endif
    if (resource != RLIMIT_NOFILE) {
        int status = setrlimit(resource, limit);
#ifdef DARWIN_WORKER
        if (status == 0) {
            program_limit_changed(resource, limit);
        }
#endif
        return status;
    }
    if (limit->rlim_cur > limit->rlim_max) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&darwin_locks.fd);
    if (limit->rlim_max > (rlim_t)darwin_self->max_files) {
        pthread_mutex_unlock(&darwin_locks.fd);
        errno = EPERM;
        return -1;
    }
    struct rlimit host = {limit->rlim_cur, full_limit.rlim_max};
    int status = unlimited_depth > 0 ? 0 : setrlimit(RLIMIT_NOFILE, &host);
    if (!status) {
        soft_limit = (int)limit->rlim_cur;
        darwin_self->max_files = (int)limit->rlim_max;
        host_limit = host;
        host_limit_known = true;
#ifdef DARWIN_WORKER
        program_limit_changed(RLIMIT_NOFILE, &host);
#endif
    }
    pthread_mutex_unlock(&darwin_locks.fd);
    return status;
}
DARWIN_SHIM(setrlimit)

void shim_closefrom(int first) {
    darwin_fd_info *files;
    int count = darwin_fd_list(&files);
    for (int i = 0; i < count; ++i) {
        if (files[i].fd >= first) {
            shim_close(files[i].fd);
        }
    }
    free(files);
    darwin_ports_start();
}
DARWIN_SHIM(closefrom)

int shim_fcntl(int fd, int command, ...) {
    if (!darwin_fd_visible(fd)) {
        return -1;
    }
    va_list arguments;
    va_start(arguments, command);
    intptr_t argument = va_arg(arguments, intptr_t);
    va_end(arguments);
    if (darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fcntl(fd, command, argument);
    }
    switch (command) {
    case F_DUPFD:
    case F_DUPFD_CLOEXEC:
    case F_DUPFD_CLOFORK: {
        int minimum = (int)argument;
        pthread_mutex_lock(&darwin_locks.fd);
        int copy = fcntl(fd, command, minimum);
        pthread_mutex_unlock(&darwin_locks.fd);
        return darwin_fd_created_from(copy, fd, minimum <= STDERR_FILENO);
    }
    case F_GETPATH:
    case F_GETPATH_MTMINFO:
    case F_GETPATH_NOFIRMLINK: {
        char host[PATH_MAX];
        if (fcntl(fd, command, host) != 0) {
            return -1;
        }
        char guest[DARWIN_PATH_MAX];
        bool mapped = darwin_path_to_guest(host, guest);
        if (!mapped && command == F_GETPATH_NOFIRMLINK) {
            char logical[PATH_MAX];
            mapped = fcntl(fd, F_GETPATH, logical) == 0 && darwin_path_to_guest(logical, guest);
        }
        strlcpy((char *)argument, mapped ? guest : host, PATH_MAX);
        return 0;
    }
#ifdef DARWIN_WORKER
    case F_GETLK:
    case F_OFD_GETLK: {
        struct flock *range = (struct flock *)argument;
        int result = fcntl(fd, command, range);
        if (result == 0 && range->l_type != F_UNLCK && range->l_pid > 0) {
            darwin_client_process_of_worker(worker_process.broker, range->l_pid, &range->l_pid);
        }
        return result;
    }
#endif
    }
    return fcntl(fd, command, argument);
}
DARWIN_SHIM(fcntl)

int shim_fstat(int fd, struct stat *info) {
    if (darwin_fd_public(fd) && darwin_vfd_is_virtual(fd)) {
        return darwin_vfd_fstat(fd, info);
    }
    if (!darwin_fd_visible(fd) || fstat(fd, info) != 0) {
        return -1;
    }
    int saved = errno;
#ifdef DARWIN_WORKER
    terminal_stat(fd, info);
#endif
    DARWIN_NODE(node);
    if (darwin_fd_resolve(fd, &node, true)) {
        if (node.mount->ops->host_files) {
            darwin_meta_stat(node.mount, fd, node.rel, info);
        } else {
            *info = node.host;
        }
    } else {
        const darwin_cred *cred = darwin_cred_current();
        info->st_uid = cred->uid;
        info->st_gid = cred->groups[0];
    }
    errno = saved;
    return 0;
}
DARWIN_SHIM(fstat)
DARWIN_SHIM_AS(fstat64, shim_fstat)
