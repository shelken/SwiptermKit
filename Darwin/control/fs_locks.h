#pragma once

#include "shared/fs_protocol.h"

#include <pthread.h>
#include <sys/types.h>

// The advisory locks on the files of a volume. The functions need the lock of the volume.
typedef struct fs_locks fs_locks;

// `directory` is where the pipes of those who wait go, and can only be NULL without clients.
fs_locks *fs_locks_create(const char *directory);
void fs_locks_destroy(fs_locks *locks);

// Fails with -EAGAIN while there is a conflicting lock, unless `wait` is set. It then becomes the identifier of a wait,
// or 0 if there was no need for one. The wait takes the lock as soon as possible, which the end of its pipe, see
// fs_wait_path, tells the client. The caller has to end every wait.
int fs_locks_acquire(fs_locks *locks, const fs_lock *wanted, const void *client, uint64_t *wait);
// Returns -EINTR if the lock is still not there.
int fs_locks_end_wait(fs_locks *locks, const void *client, uint64_t wait);
// Lets the wait end with -ETIMEDOUT if it is still there without the lock.
void fs_locks_time_out(fs_locks *locks, uint64_t wait);
// Does the same for a wait without a client, but not before its result is there.
int fs_locks_await(fs_locks *locks, pthread_mutex_t *lock, uint64_t wait);
// Only the range and the owner count.
int fs_locks_release(fs_locks *locks, const fs_lock *range);
// Keeps those on the files that `keep`, which can be NULL, returns true for.
void fs_locks_release_all(fs_locks *locks, fs_lock_owner owner, bool (^keep)(apfs_ino_t ino));
bool fs_locks_conflict(const fs_locks *locks, const fs_lock *wanted, fs_lock *conflict);

void fs_locks_forget_client(fs_locks *locks, const void *client);
// Lets all waits end with the error. Locks that were taken stay.
void fs_locks_fail(fs_locks *locks, int error);
