#pragma once

#include "shared/fs_protocol.h"

#include <sys/event.h>

struct fs_client;

int shim_kevent(int fd, const struct kevent *changes, int change_count, struct kevent *events, int event_count,
                const struct timespec *timeout);

// Drops what a descriptor that is about to be closed watches, or how it is watched.
void darwin_kqueue_forget(int fd);
// Tells that the program changed the offset in a file.
void darwin_kqueue_moved(const struct fs_client *client, apfs_ino_t ino);
#ifdef DARWIN_WORKER
void darwin_kqueue_reset(void);
// Keep other threads from using the queues.
void darwin_kqueue_lock(void);
void darwin_kqueue_unlock(void);
#else
void darwin_kqueue_fork_child(void);
#endif
