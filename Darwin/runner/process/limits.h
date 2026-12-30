#pragma once

#include <sys/resource.h>

// RLIMIT_NPROC. XNU would count all processes of the user of the host, so the registry has the limits of the container.
int darwin_process_limit_get(struct rlimit *limit);
int darwin_process_limit_set(const struct rlimit *limit);
// Returns EAGAIN when the user may not have another process.
int darwin_process_limit_check(void);
