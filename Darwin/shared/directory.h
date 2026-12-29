#pragma once

#include "shared/account/password.h"
#include "shared/credentials.h"

#include <time.h>

#define DARWIN_DIRECTORY_PATH "/private/var/db/dslocal/nodes/Default"

typedef struct {
    char *name;
    // All of its names.
    char *names;
    char *gecos;
    char *home;
    char *shell;
    char *uuid;
    char *password;
    uid_t uid;
    gid_t gid;
} user_entry;

typedef struct {
    char *name;
    char *names;
    char *uuid;
    gid_t gid;
    char *members;
    char *member_uuids;
} group_entry;

// Which directory held the records, and in what state.
typedef struct {
    dev_t device;
    ino_t inode;
    struct timespec modified;
} record_stamp;

struct darwin_directory {
    // Why the records are incomplete, or 0.
    int error;
    dev_t device;
    record_stamp users_stamp;
    record_stamp groups_stamp;
    user_entry *users;
    size_t user_count;
    group_entry *groups;
    size_t group_count;
};

struct darwin_directory *darwin_directory_lock(darwin_container *container);
void darwin_directory_unlock(darwin_container *container);
const user_entry *darwin_user_by_name(const struct darwin_directory *directory, const char *name);
const user_entry *darwin_user_by_uid(const struct darwin_directory *directory, uid_t uid);
const group_entry *darwin_group_by_name(const struct darwin_directory *directory, const char *name);
const group_entry *darwin_group_by_gid(const struct darwin_directory *directory, gid_t gid);
bool darwin_group_has_user(const group_entry *group, const char *name, const char *uuid);
int darwin_memberships_locked(const struct darwin_directory *directory, const char *name, gid_t base, gid_t *groups,
                              int capacity);
void darwin_hex_append(char *out, const uint8_t *bytes, size_t size);

void darwin_users_init(darwin_container *container);
void darwin_users_free(darwin_container *container);
// These return an error code, which is ENOENT when there is no such user.
int darwin_users_login(darwin_container *container, const char *name, darwin_cred *cred);
int darwin_users_name(darwin_container *container, uid_t uid, char *name, size_t size);
int darwin_users_home(darwin_container *container, uid_t uid, char home[DARWIN_PATH_MAX], char shell[DARWIN_PATH_MAX]);
