#include "worker/process.h"

#include "runner/process/credentials.h"
#include "runner/process/process.h"
#include "runner/runtime.h"
#include "worker/control.h"
#include "worker/shim.h"
#include "worker/terminal.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <unistd.h>

enum : pid_t { PROCESS_INIT = 1 };

worker_process_state worker_process;

void process_attach(const darwin_assignment *assignment) {
    worker_process = (worker_process_state){
        .id = assignment->process,
        .parent = assignment->parent,
        .group = assignment->group,
        .session = assignment->session,
        .pty = assignment->pty,
        .broker = assignment->broker,
    };
    getrusage(RUSAGE_SELF, &worker_process.unrelated);
}

static int describe(pid_t process, darwin_process_info *info) {
    return darwin_client_process_info(worker_process.broker, process, info);
}

void process_refresh(void) {
    darwin_process_info info;
    if (describe(0, &info) == 0) {
        worker_process.parent = info.parent;
        worker_process.group = info.group;
        worker_process.session = info.session;
        worker_process.pty = info.pty;
    }
}

// MARK: - Identity

pid_t guest_getpid(void) {
    return worker_process.id;
}
WORKER_SHIM_AS(getpid, guest_getpid)

pid_t guest_getppid(void) {
    return worker_process.parent;
}
WORKER_SHIM_AS(getppid, guest_getppid)

pid_t guest_getpgrp(void) {
    return worker_process.group;
}
WORKER_SHIM_AS(getpgrp, guest_getpgrp)

pid_t guest_getpgid(pid_t process) {
    if (!process || process == worker_process.id) {
        return worker_process.group;
    }
    darwin_process_info info;
    int error = describe(process, &info);
    return error ? shim_fail(error) : info.group;
}
WORKER_SHIM_AS(getpgid, guest_getpgid)

pid_t guest_getsid(pid_t process) {
    if (!process || process == worker_process.id) {
        return worker_process.session;
    }
    darwin_process_info info;
    int error = describe(process, &info);
    return error ? shim_fail(error) : info.session;
}
WORKER_SHIM_AS(getsid, guest_getsid)

int guest_setpgid(pid_t process, pid_t group) {
    int error = darwin_client_set_group(worker_process.broker, process, group);
    if (error) {
        return shim_fail(error);
    }
    if (!process || process == worker_process.id) {
        worker_process.group = group ?: worker_process.id;
    }
    return 0;
}
WORKER_SHIM_AS(setpgid, guest_setpgid)

static int shim_setpgrp(void) {
    return guest_setpgid(0, 0);
}
WORKER_SHIM(setpgrp)

pid_t guest_setsid(void) {
    pid_t session;
    int error = darwin_client_set_session(worker_process.broker, &session);
    if (error) {
        return shim_fail(error);
    }
    worker_process.group = worker_process.session = session;
    worker_process.pty = 0;
    return session;
}
WORKER_SHIM_AS(setsid, guest_setsid)

// MARK: - Signals

int guest_kill(pid_t process, int signal) {
    if (signal < 0 || signal >= NSIG) {
        return shim_fail(EINVAL);
    }
    if (process == INT_MIN) {
        return shim_fail(ESRCH);
    }
    if (process == worker_process.id && !signals_blocked(signal) && signal != SIGKILL && signal != SIGSTOP &&
        signal != SIGCONT) {
        return signal ? signals_send(signal) : 0;
    }
    const darwin_cred *sender = darwin_cred_current();
    if (process > 0 && sender->uid) {
        darwin_cred target;
        if (darwin_pid_cred(process, &target) && !darwin_cred_can_signal(sender, &target) &&
            !(signal == SIGCONT && guest_getsid(process) == worker_process.session)) {
            return shim_fail(EPERM);
        }
    }
    int error = darwin_client_kill(worker_process.broker, process, signal);
    if (error) {
        return shim_fail(error);
    }
    if (signal) {
        // A signal that reaches the caller is delivered before kill(2) returns.
        signals_settle();
    }
    return 0;
}
WORKER_SHIM_AS(kill, guest_kill)

static int shim_worker_killpg(pid_t group, int signal) {
    if (group < 0 || group == PROCESS_INIT) {
        return shim_fail(ESRCH);
    }
    return guest_kill(-group, signal);
}
WORKER_SHIM_AS(killpg, shim_worker_killpg)

// MARK: - Children

// Takes the options of waitid(2).
static pid_t wait_child(pid_t process, int *status, int options, struct rusage *usage) {
    for (;;) {
        uint64_t interruptions = signals_interruptions();
        pid_t found;
        int value;
        int error = darwin_client_wait(worker_process.broker, process, options, &found, &value, usage);
        if (error == EINTR && interruptions == signals_interruptions()) {
            continue;
        }
        if (error) {
            return shim_fail(error);
        }
        if (found) {
            // The SIGCHLD of the child must not come later than this.
            signals_settle();
        }
        if (found && status) {
            *status = value;
        }
        return found;
    }
}

static pid_t shim_wait4(pid_t process, int *status, int options, struct rusage *usage) {
    if (options & ~(WNOHANG | WUNTRACED | WCONTINUED)) {
        return shim_fail(EINVAL);
    }
    return wait_child(process, status,
                      WEXITED | (options & (WNOHANG | WCONTINUED)) | (options & WUNTRACED ? WSTOPPED : 0), usage);
}
WORKER_SHIM(wait4)

pid_t guest_waitpid(pid_t process, int *status, int options) {
    return shim_wait4(process, status, options, nullptr);
}
WORKER_SHIM_AS(waitpid, guest_waitpid)

static pid_t shim_wait3(int *status, int options, struct rusage *usage) {
    return shim_wait4(-1, status, options, usage);
}
WORKER_SHIM(wait3)

static pid_t shim_wait(int *status) {
    return guest_waitpid(-1, status, 0);
}
WORKER_SHIM(wait)

static int shim_waitid(idtype_t type, id_t id, siginfo_t *info, int options) {
    int events = WEXITED | WSTOPPED | WCONTINUED;
    if (!(options & events) || (options & ~(events | WNOHANG | WNOWAIT)) || type > P_PGID ||
        (type != P_ALL && (pid_t)id < 0)) {
        return shim_fail(EINVAL);
    }
    if (type != P_ALL && id <= PROCESS_INIT) {
        return shim_fail(ECHILD);
    }
    pid_t process = type == P_ALL ? -1 : type == P_PID ? (pid_t)id : -(pid_t)id;
    int status = 0;
    pid_t found = wait_child(process, &status, options, nullptr);
    if (found < 0) {
        return -1;
    }
    *info = (siginfo_t){};
    if (!found) {
        return 0;
    }
    info->si_signo = SIGCHLD;
    info->si_pid = found;
    if (WIFEXITED(status)) {
        info->si_code = CLD_EXITED;
        info->si_status = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        info->si_code = WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED;
        info->si_status = WTERMSIG(status);
    } else {
        info->si_code = WIFCONTINUED(status) ? CLD_CONTINUED : CLD_STOPPED;
        info->si_status = WSTOPSIG(status);
    }
    return 0;
}
WORKER_SHIM(waitid)

// MARK: - Usage

void process_usage(struct rusage *usage) {
    const struct rusage *unrelated = &worker_process.unrelated, *previous = &worker_process.previous;
    getrusage(RUSAGE_SELF, usage);
    timersub(&usage->ru_utime, &unrelated->ru_utime, &usage->ru_utime);
    timeradd(&usage->ru_utime, &previous->ru_utime, &usage->ru_utime);
    timersub(&usage->ru_stime, &unrelated->ru_stime, &usage->ru_stime);
    timeradd(&usage->ru_stime, &previous->ru_stime, &usage->ru_stime);
    usage->ru_maxrss = MAX(usage->ru_maxrss, previous->ru_maxrss);
    for (ptrdiff_t index = 0; index <= &usage->ru_last - &usage->ru_first; ++index) {
        (&usage->ru_first)[index] += (&previous->ru_first)[index] - (&unrelated->ru_first)[index];
    }
}

static int shim_getrusage(int who, struct rusage *usage) {
    if (who == RUSAGE_SELF) {
        process_usage(usage);
        return 0;
    }
    if (who != RUSAGE_CHILDREN) {
        return shim_fail(EINVAL);
    }
    int error = darwin_client_child_usage(worker_process.broker, usage);
    return error ? shim_fail(error) : 0;
}
WORKER_SHIM(getrusage)

static clock_t clock_ticks(const struct timeval *time) {
    return (clock_t)((uint64_t)time->tv_sec * CLK_TCK + (uint64_t)time->tv_usec * CLK_TCK / USEC_PER_SEC);
}

static clock_t shim_times(struct tms *times) {
    struct rusage usage, children;
    if (shim_getrusage(RUSAGE_SELF, &usage) != 0 || shim_getrusage(RUSAGE_CHILDREN, &children) != 0) {
        return (clock_t)-1;
    }
    *times = (struct tms){
        .tms_utime = clock_ticks(&usage.ru_utime),
        .tms_stime = clock_ticks(&usage.ru_stime),
        .tms_cutime = clock_ticks(&children.ru_utime),
        .tms_cstime = clock_ticks(&children.ru_stime),
    };
    struct timeval now;
    gettimeofday(&now, nullptr);
    return clock_ticks(&now);
}
WORKER_SHIM(times)

static clock_t shim_clock(void) {
    struct rusage usage;
    process_usage(&usage);
    struct timeval total;
    timeradd(&usage.ru_utime, &usage.ru_stime, &total);
    return (clock_t)(total.tv_sec * CLOCKS_PER_SEC + total.tv_usec);
}
WORKER_SHIM(clock)

// MARK: - Timers

static uint64_t microseconds(const struct timeval *time) {
    return (uint64_t)time->tv_sec * USEC_PER_SEC + (uint64_t)time->tv_usec;
}

static struct timeval timeval_of(uint64_t microseconds) {
    return (struct timeval){.tv_sec = (time_t)(microseconds / USEC_PER_SEC),
                            .tv_usec = (suseconds_t)(microseconds % USEC_PER_SEC)};
}

static int shim_setitimer(int which, const struct itimerval *value, struct itimerval *old) {
    if (which != ITIMER_REAL) {
        return setitimer(which, value, old);
    }
    if (!value || value->it_value.tv_usec < 0 || value->it_value.tv_usec >= (int)USEC_PER_SEC ||
        value->it_interval.tv_usec < 0 || value->it_interval.tv_usec >= (int)USEC_PER_SEC ||
        value->it_value.tv_sec < 0 || value->it_interval.tv_sec < 0) {
        return shim_fail(EINVAL);
    }
    uint64_t remaining, interval;
    int error = darwin_client_set_timer(worker_process.broker, microseconds(&value->it_value),
                                        microseconds(&value->it_interval), &remaining, &interval);
    if (error) {
        return shim_fail(error);
    }
    if (old) {
        *old = (struct itimerval){.it_value = timeval_of(remaining), .it_interval = timeval_of(interval)};
    }
    return 0;
}
WORKER_SHIM(setitimer)

static int shim_getitimer(int which, struct itimerval *value) {
    if (which != ITIMER_REAL) {
        return getitimer(which, value);
    }
    struct itimerval none = {};
    if (shim_setitimer(which, &none, value) != 0) {
        return -1;
    }
    return value->it_value.tv_sec || value->it_value.tv_usec ? shim_setitimer(which, value, nullptr) : 0;
}
WORKER_SHIM(getitimer)

static unsigned shim_alarm(unsigned seconds) {
    struct itimerval next = {.it_value.tv_sec = (time_t)seconds}, old;
    if (shim_setitimer(ITIMER_REAL, &next, &old) != 0) {
        return 0;
    }
    return (unsigned)old.it_value.tv_sec + (old.it_value.tv_usec != 0);
}
WORKER_SHIM(alarm)

static useconds_t shim_ualarm(useconds_t microseconds_, useconds_t interval) {
    struct itimerval next = {.it_value = timeval_of(microseconds_), .it_interval = timeval_of(interval)}, old;
    if (shim_setitimer(ITIMER_REAL, &next, &old) != 0) {
        return (useconds_t)-1;
    }
    return (useconds_t)microseconds(&old.it_value);
}
WORKER_SHIM(ualarm)

// MARK: - Functions of libc that end the process

static void print_message(int error, const char *format, va_list arguments) {
    fprintf(__stderrp, "%s: ", getprogname());
    if (format) {
        vfprintf(__stderrp, format, arguments);
        if (error >= 0) {
            fputs(": ", __stderrp);
        }
    }
    fprintf(__stderrp, "%s\n", error >= 0 ? strerror(error) : "");
}

[[noreturn]] static void shim_verrc(int status, int code, const char *format, va_list arguments) {
    print_message(code, format, arguments);
    guest_exit(status);
}
WORKER_SHIM(verrc)

[[noreturn]] static void shim_verr(int status, const char *format, va_list arguments) {
    shim_verrc(status, errno, format, arguments);
}
WORKER_SHIM(verr)

[[noreturn]] static void shim_verrx(int status, const char *format, va_list arguments) {
    print_message(-1, format, arguments);
    guest_exit(status);
}
WORKER_SHIM(verrx)

[[noreturn]] static void shim_errc(int status, int code, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrc(status, code, format, arguments);
}
WORKER_SHIM(errc)

[[noreturn]] static void shim_err(int status, const char *format, ...) {
    int code = errno;
    va_list arguments;
    va_start(arguments, format);
    shim_verrc(status, code, format, arguments);
}
WORKER_SHIM(err)

[[noreturn]] static void shim_errx(int status, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    shim_verrx(status, format, arguments);
}
WORKER_SHIM(errx)

[[noreturn]] static void shim___assert_rtn(const char *function, const char *file, int line, const char *expression) {
    if (function == (const char *)-1) {
        fprintf(__stderrp, "Assertion failed: %s, file %s, line %d.\n", expression, file, line);
    } else {
        fprintf(__stderrp, "Assertion failed: (%s), function %s, file %s, line %d.\n", expression, function, file,
                line);
    }
    signals_abort();
}
WORKER_SHIM(__assert_rtn)

[[noreturn]] static void shim___stack_chk_fail(void) {
    signals_abort();
}
WORKER_SHIM(__stack_chk_fail)
