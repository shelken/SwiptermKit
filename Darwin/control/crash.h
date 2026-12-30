#pragma once

#include "shared/container.h"
#include "shared/ipc.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>

dispatch_source_t darwin_crash_receiver(pid_t owner, mach_port_t *port);

// Writes a report about the process, which sent the contents of an IPC_CRASH.
void darwin_crash_received(darwin_container *container, pid_t pid, ipc_packet *packet);
