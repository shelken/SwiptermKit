#pragma once

#include "shared/common.h"

// Tells the host which sockets of this process receive connections or datagrams.
void darwin_ports_update(void);
bool darwin_ports_tracked(int fd);
// Reports the sockets that the program was started with.
void darwin_ports_start(void);
void darwin_ports_forked(void);
void darwin_ports_reset(void);
