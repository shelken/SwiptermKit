#pragma once

#include <mach/clock_types.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

// Until when to wait, over several calls of the system that take the time that is left.
typedef struct {
    bool infinite;
    uint64_t deadline;
} wait_limit;

static inline wait_limit limit_after(const struct timespec *timeout) {
    if (!timeout) {
        return (wait_limit){.infinite = true};
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), delay;
    if (__builtin_mul_overflow((uint64_t)timeout->tv_sec, NSEC_PER_SEC, &delay) ||
        __builtin_add_overflow(delay, now + (uint64_t)timeout->tv_nsec, &delay)) {
        return (wait_limit){.infinite = true};
    }
    return (wait_limit){.deadline = delay};
}

static inline const struct timespec *limit_remaining(const wait_limit *limit, struct timespec *storage) {
    if (limit->infinite) {
        return nullptr;
    }
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t left = limit->deadline > now ? limit->deadline - now : 0;
    *storage = (struct timespec){.tv_sec = (time_t)(left / NSEC_PER_SEC), .tv_nsec = (long)(left % NSEC_PER_SEC)};
    return storage;
}
