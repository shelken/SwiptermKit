#pragma once

#include "shared/descriptors.h"
#include "shared/proc_info.h"

#include <sys/resource.h>

enum : uint8_t {
    DARWIN_UDP_SOCKET = 1,
    DARWIN_UDP_JOINED = 2,
    DARWIN_UDP_SENT_MULTICAST = 4,
    DARWIN_UDP_NATIVE = 8,
};

uint8_t darwin_udp_flags(int fd);
void darwin_udp_mark(int fd, uint8_t flags);

int darwin_fd_init(void);
int darwin_fd_enter(void);
void darwin_fd_limit_updated(const struct rlimit *limit);
bool darwin_fd_public(int fd);
int darwin_fd_lift(int fd);
int darwin_fd_received(int fd);
int darwin_fd_created_from(int fd, int source, bool allow_lift);
// Copies the descriptor to a number that the program does not see.
int darwin_fd_reserve(int fd);
int darwin_fd_replace(int source_fd, int target_fd);
void darwin_fd_unlimited_enter(void);
void darwin_fd_unlimited_leave(void);
void darwin_fd_unlimited_restored(void);
// Runs what the limit of the program would not permit for such a number, and returns its result.
int darwin_fd_unlimited(int (^operation)(void));
int darwin_fd_list(darwin_fd_info **out);

int shim_getdtablesize(void);
int shim_getrlimit(int resource, struct rlimit *limit);
int shim_setrlimit(int resource, const struct rlimit *limit);
