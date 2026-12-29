#include "control/fs_locks.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/param.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <unistd.h>

enum : size_t {
    BUCKETS = 256,
    DEADLOCK_DEPTH = 32,
};

typedef struct held_lock {
    LIST_ENTRY(held_lock) entries;
    fs_lock lock;
} held_lock;

typedef struct lock_wait {
    TAILQ_ENTRY(lock_wait) entries;
    uint64_t id;
    const void *client;
    fs_lock wanted;
    // The end that programs do not have, or -1.
    int pipe;
    bool ended;
    int error;
} lock_wait;

struct fs_locks {
    const char *directory;
    uint64_t next_id;
    LIST_HEAD(, held_lock) held[BUCKETS];
    TAILQ_HEAD(, lock_wait) waits;
    pthread_cond_t ended;
};

fs_locks *fs_locks_create(const char *directory) {
    fs_locks *locks = calloc(1, sizeof(*locks));
    if (locks == nullptr) {
        return nullptr;
    }
    locks->directory = directory;
    TAILQ_INIT(&locks->waits);
    pthread_cond_init(&locks->ended, nullptr);
    return locks;
}

static bool same_owner(fs_lock_owner left, fs_lock_owner right) {
    return left.kind == right.kind && left.id == right.id;
}

static bool conflicting(const fs_lock *held, const fs_lock *wanted) {
    return held->ino == wanted->ino && !same_owner(held->owner, wanted->owner) && held->start <= wanted->end &&
           wanted->start <= held->end && (held->exclusive || wanted->exclusive);
}

static const fs_lock *find_conflict(const fs_locks *locks, const fs_lock *wanted) {
    const held_lock *held;
    LIST_FOREACH(held, &locks->held[fs_hash_u64(wanted->ino) % BUCKETS], entries) {
        if (conflicting(&held->lock, wanted)) {
            return &held->lock;
        }
    }
    return nullptr;
}

bool fs_locks_conflict(const fs_locks *locks, const fs_lock *wanted, fs_lock *conflict) {
    const fs_lock *found = find_conflict(locks, wanted);
    if (found != nullptr) {
        *conflict = *found;
    }
    return found != nullptr;
}

static void end_wait(fs_locks *locks, lock_wait *wait, int error) {
    wait->ended = true;
    wait->error = error;
    if (wait->pipe >= 0) {
        // A reader that opens the pipe while it is closed can miss the end of it.
        write(wait->pipe, "", 1);
        close(wait->pipe);
        wait->pipe = -1;
    }
    pthread_cond_broadcast(&locks->ended);
}

static void remove_wait(fs_locks *locks, lock_wait *wait) {
    TAILQ_REMOVE(&locks->waits, wait, entries);
    if (wait->client != nullptr) {
        char path[PATH_MAX];
        fs_wait_path(locks->directory, wait->id, path);
        unlink(path);
    }
    if (wait->pipe >= 0) {
        close(wait->pipe);
    }
    free(wait);
}

// Replaces what the owner has in the range, by nothing without `take`.
static int change(fs_locks *locks, const fs_lock *range, bool take) {
    held_lock *rest = malloc(sizeof(*rest));
    held_lock *taken = take ? malloc(sizeof(*taken)) : nullptr;
    if (rest == nullptr || (take && taken == nullptr)) {
        free(rest);
        free(taken);
        return -ENOLCK;
    }
    fs_lock result = *range;
    typeof(locks->held[0]) *bucket = &locks->held[fs_hash_u64(range->ino) % BUCKETS];
    held_lock *held, *next;
    LIST_FOREACH_SAFE(held, bucket, entries, next) {
        fs_lock *lock = &held->lock;
        if (lock->ino != range->ino || !same_owner(lock->owner, range->owner)) {
            continue;
        }
        if (take && lock->exclusive == range->exclusive && (result.end == INT64_MAX || lock->start <= result.end + 1) &&
            (lock->end == INT64_MAX || result.start <= lock->end + 1)) {
            result.start = MIN(result.start, lock->start);
            result.end = MAX(result.end, lock->end);
            LIST_REMOVE(held, entries);
            free(held);
            continue;
        }
        if (lock->start > range->end || lock->end < range->start) {
            continue;
        }
        bool before = lock->start<range->start, after = lock->end> range->end;
        if (before && after) {
            rest->lock = *lock;
            rest->lock.start = range->end + 1;
            LIST_INSERT_HEAD(bucket, rest, entries);
            rest = nullptr;
        }
        if (before) {
            lock->end = range->start - 1;
        } else if (after) {
            lock->start = range->end + 1;
        } else {
            LIST_REMOVE(held, entries);
            free(held);
        }
    }
    free(rest);
    if (take) {
        taken->lock = result;
        LIST_INSERT_HEAD(bucket, taken, entries);
    }
    return 0;
}

static void grant_waits(fs_locks *locks, apfs_ino_t ino) {
    lock_wait *wait;
    TAILQ_FOREACH(wait, &locks->waits, entries) {
        if (!wait->ended && wait->wanted.ino == ino && find_conflict(locks, &wait->wanted) == nullptr) {
            end_wait(locks, wait, change(locks, &wait->wanted, true));
        }
    }
}

// Whether a process that holds what is `wanted` waits for `owner`, maybe through others.
static bool deadlocks(const fs_locks *locks, const fs_lock *wanted, fs_lock_owner owner, size_t depth) {
    const held_lock *held;
    LIST_FOREACH(held, &locks->held[fs_hash_u64(wanted->ino) % BUCKETS], entries) {
        if (held->lock.owner.kind != FS_LOCK_PROCESS || !conflicting(&held->lock, wanted)) {
            continue;
        }
        if (same_owner(held->lock.owner, owner)) {
            return true;
        }
        const lock_wait *wait;
        TAILQ_FOREACH(wait, &locks->waits, entries) {
            if (!wait->ended && same_owner(wait->wanted.owner, held->lock.owner) && depth < DEADLOCK_DEPTH &&
                deadlocks(locks, &wait->wanted, owner, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

int fs_locks_acquire(fs_locks *locks, const fs_lock *wanted, const void *client, uint64_t *wait) {
    if (wait != nullptr) {
        *wait = 0;
    }
    if (find_conflict(locks, wanted) == nullptr) {
        int err = change(locks, wanted, true);
        // It can be weaker than the one before.
        grant_waits(locks, wanted->ino);
        return err;
    }
    if (wait == nullptr) {
        return -EAGAIN;
    }
    if (wanted->owner.kind == FS_LOCK_PROCESS && deadlocks(locks, wanted, wanted->owner, 0)) {
        return -EDEADLK;
    }
    lock_wait *added = malloc(sizeof(*added));
    if (added == nullptr) {
        return -ENOLCK;
    }
    *added = (lock_wait){.id = ++locks->next_id, .client = client, .wanted = *wanted, .pipe = -1};
    if (client != nullptr) {
        char path[PATH_MAX];
        fs_wait_path(locks->directory, added->id, path);
        if (mkfifo(path, 0600) != 0 || (added->pipe = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0) {
            int err = -errno;
            unlink(path);
            free(added);
            return err;
        }
    }
    // Two that wait to turn a shared lock into an exclusive one would wait for each other.
    if (wanted->owner.kind == FS_LOCK_FLOCK) {
        fs_locks_release(locks, wanted);
    }
    TAILQ_INSERT_TAIL(&locks->waits, added, entries);
    *wait = added->id;
    return 0;
}

static lock_wait *find_wait(const fs_locks *locks, const void *client, uint64_t id) {
    lock_wait *wait;
    TAILQ_FOREACH(wait, &locks->waits, entries) {
        if (wait->id == id && wait->client == client) {
            return wait;
        }
    }
    return nullptr;
}

int fs_locks_end_wait(fs_locks *locks, const void *client, uint64_t id) {
    lock_wait *wait = find_wait(locks, client, id);
    if (wait == nullptr) {
        return -EINVAL;
    }
    int err = wait->ended ? wait->error : -EINTR;
    remove_wait(locks, wait);
    return err;
}

void fs_locks_time_out(fs_locks *locks, uint64_t id) {
    lock_wait *wait;
    TAILQ_FOREACH(wait, &locks->waits, entries) {
        if (wait->id == id && !wait->ended) {
            end_wait(locks, wait, -ETIMEDOUT);
        }
    }
}

int fs_locks_await(fs_locks *locks, pthread_mutex_t *lock, uint64_t id) {
    const lock_wait *wait = find_wait(locks, nullptr, id);
    while (!wait->ended) {
        pthread_cond_wait(&locks->ended, lock);
    }
    return fs_locks_end_wait(locks, nullptr, id);
}

int fs_locks_release(fs_locks *locks, const fs_lock *range) {
    const held_lock *held;
    LIST_FOREACH(held, &locks->held[fs_hash_u64(range->ino) % BUCKETS], entries) {
        if (held->lock.ino == range->ino && same_owner(held->lock.owner, range->owner)) {
            int err = change(locks, range, false);
            grant_waits(locks, range->ino);
            return err;
        }
    }
    return 0;
}

void fs_locks_release_all(fs_locks *locks, fs_lock_owner owner, bool (^keep)(apfs_ino_t ino)) {
    for (size_t i = 0; i < BUCKETS; ++i) {
        held_lock *held, *next;
        LIST_HEAD(, held_lock) released = LIST_HEAD_INITIALIZER(released);
        LIST_FOREACH_SAFE(held, &locks->held[i], entries, next) {
            if (same_owner(held->lock.owner, owner) && (keep == nullptr || !keep(held->lock.ino))) {
                LIST_REMOVE(held, entries);
                LIST_INSERT_HEAD(&released, held, entries);
            }
        }
        LIST_FOREACH_SAFE(held, &released, entries, next) {
            grant_waits(locks, held->lock.ino);
            free(held);
        }
    }
}

void fs_locks_forget_client(fs_locks *locks, const void *client) {
    lock_wait *wait, *next;
    TAILQ_FOREACH_SAFE(wait, &locks->waits, entries, next) {
        if (wait->client == client) {
            remove_wait(locks, wait);
        }
    }
}

void fs_locks_fail(fs_locks *locks, int error) {
    lock_wait *wait;
    TAILQ_FOREACH(wait, &locks->waits, entries) {
        if (!wait->ended) {
            end_wait(locks, wait, -error);
        }
    }
}

void fs_locks_destroy(fs_locks *locks) {
    while (!TAILQ_EMPTY(&locks->waits)) {
        remove_wait(locks, TAILQ_FIRST(&locks->waits));
    }
    for (size_t i = 0; i < BUCKETS; ++i) {
        held_lock *held, *next;
        LIST_FOREACH_SAFE(held, &locks->held[i], entries, next) {
            free(held);
        }
    }
    pthread_cond_destroy(&locks->ended);
    free(locks);
}
