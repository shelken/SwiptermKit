#pragma once

#include "shared/common.h"

#include <mach/port.h>

int events_watch_process(pid_t process, uint32_t flags, mach_port_t port, uint64_t *watch_id);

typedef enum {
    TERMINAL_OTHER,
    TERMINAL_IDLE,
    TERMINAL_READABLE,
} terminal_input;

// Checks what the kernel reported as readable. Returns TERMINAL_OTHER for a descriptor that is no terminal.
terminal_input events_confirm_terminal(int fd, int64_t *size, bool *ended);
