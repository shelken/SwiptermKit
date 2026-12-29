#include "LibSwiptermDarwin.h"
#include "apfs/apfs.h"
#include "control/fs_server.h"
#include "control/fs_volume.h"
#include "shared/fs_client.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <removefile.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "FAIL %s:%d: %s (errno=%d %s)\n", __FILE__, __LINE__, #condition, errno, strerror(errno)); \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

#define CHECK_OK(expr, err_ptr)                                                                                        \
    do {                                                                                                               \
        int _code = (expr);                                                                                            \
        if (_code != 0) {                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s -> %d (%s)\n", __FILE__, __LINE__, #expr, _code,                           \
                    (err_ptr) ? (err_ptr) : strerror(_code));                                                          \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static char test_dir[PATH_MAX];

static void make_path(char out[PATH_MAX], const char *rel) {
    CHECK(snprintf(out, PATH_MAX, "%s/%s", test_dir, rel) < PATH_MAX);
}

static void noop_failed(void *, int) {}

static int create_apfs_image(const char *path, uint64_t size_bytes, const uint8_t uuid[16]) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    apfs_format_options opts = {
        .volume_size_bytes = size_bytes,
        .volume_name = "TestVol",
        .case_sensitive = false,
        .timestamp_ns = 1700000000000000000ULL,
    };
    if (uuid != nullptr) {
        memcpy(opts.container_uuid, uuid, 16);
        memcpy(opts.volume_uuid, uuid, 16);
        opts.volume_uuid[0] ^= 0xff;
    }
    CHECK(apfs_format(fd, &opts) == 0);
    return fd;
}

static apfs_ino_t apfs_mkdir_p(apfs_volume *vol, apfs_ino_t parent, const char *name, uint16_t mode) {
    apfs_ino_t ino = 0;
    uint8_t dtype = 0;
    if (apfs_lookup(vol, parent, name, strlen(name), &ino, &dtype) == 0) {
        return ino;
    }
    apfs_stat st = {};
    CHECK(apfs_mkdir(vol, parent, name, strlen(name), (uint16_t)(S_IFDIR | (mode & 07777)), 0, 0, &st) == 0);
    return st.ino;
}

static void apfs_write_file(apfs_volume *vol, apfs_ino_t parent, const char *name, uint16_t mode, const void *data,
                            size_t size) {
    apfs_stat st = {};
    CHECK(apfs_create(vol, parent, name, strlen(name), (uint16_t)(S_IFREG | (mode & 07777)), 0, 0, &st) == 0);
    if (size > 0) {
        CHECK(apfs_pwrite(vol, st.ino, data, size, 0, nullptr) == (ssize_t)size);
    }
}

static void build_base_system_image(const char *path, const uint8_t uuid[16], const char *digest,
                                    const char *marker_text, const char *motd_text, const char *custom_text) {
    int fd = create_apfs_image(path, 4u << 20, uuid);
    apfs_volume *vol = nullptr;
    CHECK(apfs_open(fd, &(apfs_open_options){.max_size_bytes = 8u << 20}, &vol) == 0);

    apfs_write_file(vol, APFS_ROOT_INO, "digest", 0644, digest, strlen(digest));

    apfs_ino_t d_sys = apfs_mkdir_p(vol, APFS_ROOT_INO, "System", 0755);
    apfs_ino_t d_sys_lib = apfs_mkdir_p(vol, d_sys, "Library", 0755);
    apfs_ino_t d_cs = apfs_mkdir_p(vol, d_sys_lib, "CoreServices", 0755);
    apfs_write_file(vol, d_cs, "SystemVersion.plist", 0644, "", 0);
    apfs_write_file(vol, d_cs, "SystemVersionCompat.plist", 0644, "", 0);
    apfs_ino_t d_sys_vols = apfs_mkdir_p(vol, d_sys, "Volumes", 0755);
    apfs_mkdir_p(vol, d_sys_vols, "Data", 0755);

    apfs_ino_t d_tpl = apfs_mkdir_p(vol, d_sys_lib, "Templates", 0755);
    apfs_ino_t d_tpl_data = apfs_mkdir_p(vol, d_tpl, "Data", 0755);
    apfs_mkdir_p(vol, d_tpl_data, "Users", 0755);
    apfs_ino_t d_tpl_priv = apfs_mkdir_p(vol, d_tpl_data, "private", 0755);
    apfs_ino_t d_tpl_etc = apfs_mkdir_p(vol, d_tpl_priv, "etc", 0755);
    apfs_mkdir_p(vol, d_tpl_priv, "tmp", 01777);
    apfs_ino_t d_tpl_var = apfs_mkdir_p(vol, d_tpl_priv, "var", 0755);
    apfs_mkdir_p(vol, d_tpl_var, "run", 0775);
    apfs_mkdir_p(vol, d_tpl_var, "log", 0755);
    apfs_write_file(vol, d_tpl_etc, "motd", 0644, motd_text, strlen(motd_text));
    apfs_write_file(vol, d_tpl_etc, "custom", 0644, custom_text, strlen(custom_text));

    apfs_ino_t d_usr = apfs_mkdir_p(vol, APFS_ROOT_INO, "usr", 0755);
    apfs_ino_t d_usr_bin = apfs_mkdir_p(vol, d_usr, "bin", 0755);
    apfs_ino_t d_usr_share = apfs_mkdir_p(vol, d_usr, "share", 0755);
    apfs_write_file(vol, d_usr_bin, "marker", 0755, marker_text, strlen(marker_text));
    static const char firmlinks[] = "/System/Volumes/Data\t\n/Users\tUsers\n/private\tprivate\n";
    apfs_write_file(vol, d_usr_share, "firmlinks", 0644, firmlinks, sizeof(firmlinks) - 1);

    apfs_mkdir_p(vol, APFS_ROOT_INO, "dev", 0755);
    apfs_mkdir_p(vol, APFS_ROOT_INO, "Users", 0755);
    apfs_mkdir_p(vol, APFS_ROOT_INO, "private", 0755);

    apfs_stat st = {};
    CHECK(apfs_symlink(vol, APFS_ROOT_INO, "etc", 3, "/private/etc", 12, 0777, 0, 0, &st) == 0);
    CHECK(apfs_symlink(vol, APFS_ROOT_INO, "tmp", 3, "/private/tmp", 12, 0777, 0, 0, &st) == 0);
    CHECK(apfs_symlink(vol, APFS_ROOT_INO, "var", 3, "/private/var", 12, 0777, 0, 0, &st) == 0);

    CHECK(apfs_commit(vol, true) == 0);
    CHECK(apfs_close(vol) == 0);
    close(fd);
}

static void check_file_contents(swipterm_darwin_container *container, const char *path, const char *expected) {
    void *content = nullptr;
    size_t size = 0;
    CHECK(swipterm_darwin_read_file(container, path, &content, &size) == 0);
    CHECK(size == strlen(expected) && memcmp(content, expected, size) == 0);
    free(content);
}

static void test_server_volume_operations(void) {
    puts("server_volume_operations");
    char img[PATH_MAX], run_dir[PATH_MAX];
    make_path(img, "server_rw.apfs");
    make_path(run_dir, "server_rw.run");
    CHECK(mkdir(run_dir, 0700) == 0);

    static const uint8_t uuid[16] = {0x10, 0x20, 0x30, 0x40, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    int fd = create_apfs_image(img, 4u << 20, uuid);
    darwin_fs_server *srv = nullptr;
    CHECK(darwin_fs_server_create(&(darwin_fs_server_options){.run_path = run_dir, .failed = noop_failed}, fd, &srv) ==
          0);
    dev_t dev = darwin_fs_volume_device(darwin_fs_server_volume(srv));

    uint8_t got_uuid[16] = {};
    darwin_fs_volume_uuid(darwin_fs_server_volume(srv), got_uuid);
    CHECK(got_uuid[0] == (uuid[0] ^ 0xff) && memcmp(got_uuid + 1, uuid + 1, 15) == 0);

    fs_clients_init(run_dir, nullptr);
    fs_client *cli = fs_client_of(dev);
    CHECK(cli != nullptr);
    CHECK(fs_clients_begin(getpid(), (fs_transfer_ref){}, nullptr) == 0);

    apfs_stat dir_st = {};
    CHECK(fs_client_mkdir(cli, APFS_ROOT_INO, "sub", 3, 0755, 0, 0, &dir_st) == 0);
    CHECK(!fs_client_read_only(cli));

    uint32_t ofd = 0;
    apfs_stat file_st = {};
    CHECK(fs_client_create(cli, dir_st.ino, "hello.txt", 9, 0644, O_RDWR | O_CREAT, 0, 0, &ofd, &file_st) == 0);
    static const char payload[] = "hello-apfs-server";
    uint64_t new_size = 0;
    CHECK(fs_client_pwrite(cli, file_st.ino, ofd, payload, sizeof(payload) - 1, 0, &new_size) ==
          (ssize_t)(sizeof(payload) - 1));
    CHECK(new_size == sizeof(payload) - 1);

    char buf[64] = {};
    CHECK(fs_client_pread(cli, file_st.ino, ofd, buf, sizeof(buf), 0) == (ssize_t)(sizeof(payload) - 1));
    CHECK(strcmp(buf, payload) == 0);

    CHECK(fs_client_setxattr(cli, file_st.ino, "user.tag", "v1", 2, 0, 0) == 0);
    char xbuf[16] = {};
    CHECK(fs_client_getxattr(cli, file_st.ino, "user.tag", xbuf, sizeof(xbuf), 0) == 2);
    CHECK(memcmp(xbuf, "v1", 2) == 0);

    apfs_stat sym_st = {};
    CHECK(fs_client_symlink(cli, APFS_ROOT_INO, "link", 4, "sub/hello.txt", 13, 0777, 0, 0, &sym_st) == 0);
    char target[64] = {};
    CHECK(fs_client_readlink(cli, sym_st.ino, target, sizeof(target)) == 13);
    CHECK(memcmp(target, "sub/hello.txt", 13) == 0);

    CHECK(fs_client_link(cli, file_st.ino, APFS_ROOT_INO, "hard", 4) == 0);
    CHECK(fs_client_rename(cli, APFS_ROOT_INO, "hard", 4, dir_st.ino, "moved", 5, 0) == 0);

    CHECK(fs_client_unlink(cli, dir_st.ino, "moved", 5) == 0);
    CHECK(fs_client_unlink(cli, dir_st.ino, "hello.txt", 9) == 0);
    memset(buf, 0, sizeof(buf));
    CHECK(fs_client_pread(cli, file_st.ino, ofd, buf, sizeof(buf), 0) == (ssize_t)(sizeof(payload) - 1));
    CHECK(strcmp(buf, payload) == 0);
    CHECK(fs_client_close(cli, ofd) == 0);

    CHECK(fs_client_create(cli, APFS_ROOT_INO, "ro.txt", 6, 0644, O_RDWR | O_CREAT, 0, 0, &ofd, &file_st) == 0);
    CHECK(fs_client_pwrite(cli, file_st.ino, ofd, "immutable", 9, 0, &new_size) == 9);
    CHECK(fs_client_fsync(cli, file_st.ino, true) == 0);
    CHECK(fs_client_close(cli, ofd) == 0);

    fs_clients_end();
    CHECK(darwin_fs_server_destroy(srv) == 0);

    char ro_img[PATH_MAX], ro_run[PATH_MAX];
    make_path(ro_img, "server_ro.apfs");
    make_path(ro_run, "server_ro.run");
    CHECK(mkdir(ro_run, 0700) == 0);
    static const uint8_t ro_uuid[16] = {0x50, 0x60, 0x70, 0x80, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    int seed_fd = create_apfs_image(ro_img, 4u << 20, ro_uuid);
    apfs_volume *seed_vol = nullptr;
    CHECK(apfs_open(seed_fd, &(apfs_open_options){.max_size_bytes = 8u << 20}, &seed_vol) == 0);
    apfs_write_file(seed_vol, APFS_ROOT_INO, "ro.txt", 0644, "immutable", 9);
    CHECK(apfs_commit(seed_vol, true) == 0);
    CHECK(apfs_close(seed_vol) == 0);
    close(seed_fd);

    int ro_fd = open(ro_img, O_RDONLY | O_CLOEXEC);
    CHECK(ro_fd >= 0);
    CHECK(darwin_fs_server_create(
              &(darwin_fs_server_options){.run_path = ro_run, .read_only = true, .failed = noop_failed}, ro_fd, &srv) ==
          0);
    dev_t ro_dev = darwin_fs_volume_device(darwin_fs_server_volume(srv));

    fs_clients_init(ro_run, nullptr);
    fs_client *ro_cli = fs_client_of(ro_dev);
    CHECK(ro_cli != nullptr);
    CHECK(fs_clients_begin(getpid(), (fs_transfer_ref){}, nullptr) == 0);

    apfs_ino_t ro_ino = 0;
    uint8_t dtype = 0;
    apfs_stat ro_st = {};
    CHECK(fs_client_lookup(ro_cli, APFS_ROOT_INO, "ro.txt", 6, &ro_ino, &dtype, &ro_st) == 0);
    CHECK(fs_client_read_only(ro_cli));
    memset(buf, 0, sizeof(buf));
    CHECK(fs_client_pread(ro_cli, ro_ino, 0, buf, sizeof(buf), 0) == 9 && strcmp(buf, "immutable") == 0);

    uint32_t bad_ofd = 0;
    CHECK(fs_client_create(ro_cli, APFS_ROOT_INO, "nope", 4, 0644, O_RDWR | O_CREAT, 0, 0, &bad_ofd, nullptr) ==
          -EROFS);
    CHECK(fs_client_mkdir(ro_cli, APFS_ROOT_INO, "nope", 4, 0755, 0, 0, nullptr) == -EROFS);
    CHECK(fs_client_unlink(ro_cli, APFS_ROOT_INO, "ro.txt", 6) == -EROFS);
    CHECK(fs_client_truncate(ro_cli, ro_ino, 0) == -EROFS);
    CHECK(fs_client_setxattr(ro_cli, ro_ino, "user.x", "1", 1, 0, 0) == -EROFS);

    fs_clients_end();
    CHECK(darwin_fs_server_destroy(srv) == 0);
}

typedef struct {
    fs_locks *locks;
    apfs_ino_t ino;
    pthread_mutex_t *mutex;
    int result;
    _Atomic bool acquired;
} lock_waiter_args;

static void *lock_waiter_thread(void *raw) {
    lock_waiter_args *args = raw;
    fs_lock req = {
        .owner = {.kind = FS_LOCK_FLOCK, .id = 200},
        .ino = args->ino,
        .start = 0,
        .end = INT64_MAX,
        .exclusive = true,
    };
    pthread_mutex_lock(args->mutex);
    uint64_t wait_id = 0;
    int err = fs_locks_acquire(args->locks, &req, nullptr, &wait_id);
    if (err == 0 && wait_id != 0) {
        err = fs_locks_await(args->locks, args->mutex, wait_id);
    }
    args->result = err;
    atomic_store(&args->acquired, err == 0);
    if (err == 0) {
        fs_locks_release(args->locks, &req);
    }
    pthread_mutex_unlock(args->mutex);
    return nullptr;
}

static void test_advisory_locks(void) {
    puts("advisory_locks");
    char lock_dir[PATH_MAX];
    make_path(lock_dir, "locks_test");
    CHECK(mkdir(lock_dir, 0700) == 0);
    char waits_dir[PATH_MAX];
    snprintf(waits_dir, sizeof(waits_dir), "%s/waits", lock_dir);
    CHECK(mkdir(waits_dir, 0700) == 0);

    fs_locks *locks = fs_locks_create(lock_dir);
    CHECK(locks != nullptr);

    fs_lock p1_low = {
        .owner = {.kind = FS_LOCK_PROCESS, .id = 10}, .ino = 42, .start = 0, .end = 99, .exclusive = true};
    fs_lock p2_high = {
        .owner = {.kind = FS_LOCK_PROCESS, .id = 20}, .ino = 42, .start = 100, .end = 199, .exclusive = true};
    fs_lock p2_overlap = {
        .owner = {.kind = FS_LOCK_PROCESS, .id = 20}, .ino = 42, .start = 50, .end = 150, .exclusive = true};
    CHECK(fs_locks_acquire(locks, &p1_low, nullptr, nullptr) == 0);
    CHECK(fs_locks_acquire(locks, &p2_high, nullptr, nullptr) == 0);
    CHECK(fs_locks_acquire(locks, &p2_overlap, nullptr, nullptr) == -EAGAIN);

    fs_lock conflict = {};
    CHECK(fs_locks_conflict(locks, &p2_overlap, &conflict));
    CHECK(conflict.ino == 42 && conflict.owner.kind == FS_LOCK_PROCESS && conflict.owner.id == 10 &&
          conflict.start == 0 && conflict.end == 99 && conflict.exclusive);

    fs_lock sh1 = {
        .owner = {.kind = FS_LOCK_OPEN_FILE, .id = 1}, .ino = 77, .start = 0, .end = 50, .exclusive = false};
    fs_lock sh2 = {
        .owner = {.kind = FS_LOCK_OPEN_FILE, .id = 2}, .ino = 77, .start = 25, .end = 75, .exclusive = false};
    fs_lock ex3 = {
        .owner = {.kind = FS_LOCK_OPEN_FILE, .id = 3}, .ino = 77, .start = 0, .end = 75, .exclusive = true};
    CHECK(fs_locks_acquire(locks, &sh1, nullptr, nullptr) == 0);
    CHECK(fs_locks_acquire(locks, &sh2, nullptr, nullptr) == 0);
    CHECK(fs_locks_acquire(locks, &ex3, nullptr, nullptr) == -EAGAIN);
    CHECK(fs_locks_release(locks, &sh1) == 0);
    CHECK(fs_locks_acquire(locks, &ex3, nullptr, nullptr) == -EAGAIN);
    CHECK(fs_locks_release(locks, &sh2) == 0);
    CHECK(fs_locks_acquire(locks, &ex3, nullptr, nullptr) == 0);
    CHECK(fs_locks_release(locks, &ex3) == 0);

    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
    fs_lock hold = {
        .owner = {.kind = FS_LOCK_FLOCK, .id = 100}, .ino = 99, .start = 0, .end = INT64_MAX, .exclusive = true};
    pthread_mutex_lock(&mutex);
    CHECK(fs_locks_acquire(locks, &hold, nullptr, nullptr) == 0);
    pthread_mutex_unlock(&mutex);

    lock_waiter_args args = {.locks = locks, .ino = 99, .mutex = &mutex};
    pthread_t waiter;
    CHECK(pthread_create(&waiter, nullptr, lock_waiter_thread, &args) == 0);
    usleep(30000);
    CHECK(!atomic_load(&args.acquired));

    pthread_mutex_lock(&mutex);
    CHECK(fs_locks_release(locks, &hold) == 0);
    pthread_mutex_unlock(&mutex);

    CHECK(pthread_join(waiter, nullptr) == 0);
    CHECK(args.result == 0 && atomic_load(&args.acquired));
    fs_locks_destroy(locks);
}

static void read_image_file_exact(const char *image_path, const char *name, void *out, size_t *size_out, size_t cap) {
    int fd = open(image_path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    apfs_volume *vol = nullptr;
    CHECK(apfs_open(fd, &(apfs_open_options){.read_only = true}, &vol) == 0);
    apfs_ino_t ino = 0;
    uint8_t dtype = 0;
    CHECK(apfs_lookup(vol, APFS_ROOT_INO, name, strlen(name), &ino, &dtype) == 0);
    apfs_stat st = {};
    CHECK(apfs_getattr(vol, ino, &st) == 0);
    CHECK(st.size <= cap);
    *size_out = (size_t)st.size;
    if (st.size > 0) {
        CHECK(apfs_pread(vol, ino, out, (size_t)st.size, 0) == (ssize_t)st.size);
    }
    CHECK(apfs_close(vol) == 0);
    close(fd);
}

static bool buffer_is_uniform(const uint8_t *buf, size_t size, uint8_t byte) {
    for (size_t i = 0; i < size; ++i) {
        if (buf[i] != byte) {
            return false;
        }
    }
    return true;
}

static void test_suspend_resume_durability(void) {
    puts("suspend_resume_durability");
    enum : size_t { FILE_SIZE = 256u << 10 };

    char img[PATH_MAX], run_dir[PATH_MAX];
    make_path(img, "durability.apfs");
    make_path(run_dir, "durability.run");
    CHECK(mkdir(run_dir, 0700) == 0);

    int fd = create_apfs_image(img, 4u << 20, nullptr);
    darwin_fs_volume *vol = nullptr;
    CHECK(darwin_fs_volume_open(fd, &(darwin_fs_volume_options){.run_path = run_dir}, &vol) == 0);

    apfs_stat st_a = {}, st_b = {};
    char path_a[PATH_MAX], path_b[PATH_MAX];
    uint64_t size_a = 0, size_b = 0;
    CHECK(darwin_fs_volume_lock(vol));
    CHECK(darwin_fs_create(vol, APFS_ROOT_INO, "a.bin", 5, 0644, 0, 0, &st_a) == 0);
    CHECK(darwin_fs_create(vol, APFS_ROOT_INO, "b.bin", 5, 0644, 0, 0, &st_b) == 0);
    CHECK(darwin_fs_materialize(vol, st_a.ino, true, path_a, &size_a) == 0);
    CHECK(darwin_fs_materialize(vol, st_b.ino, true, path_b, &size_b) == 0);
    darwin_fs_volume_unlock(vol);

    uint8_t *buf = malloc(FILE_SIZE);
    CHECK(buf != nullptr);

    int fa = open(path_a, O_RDWR | O_CLOEXEC);
    int fb = open(path_b, O_RDWR | O_CLOEXEC);
    CHECK(fa >= 0 && fb >= 0);
    memset(buf, 0xAA, FILE_SIZE);
    CHECK(pwrite(fa, buf, FILE_SIZE, 0) == FILE_SIZE && fsync(fa) == 0);
    memset(buf, 0xBB, FILE_SIZE);
    CHECK(pwrite(fb, buf, FILE_SIZE, 0) == FILE_SIZE && fsync(fb) == 0);

    CHECK(darwin_fs_volume_suspend(vol, UINT64_MAX) == 0);

    size_t read_sz = 0;
    read_image_file_exact(img, "a.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && buffer_is_uniform(buf, FILE_SIZE, 0xAA));
    read_image_file_exact(img, "b.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && buffer_is_uniform(buf, FILE_SIZE, 0xBB));

    CHECK(darwin_fs_volume_resume(vol) == 0);

    memset(buf, 0xCC, FILE_SIZE);
    CHECK(pwrite(fa, buf, FILE_SIZE, 0) == FILE_SIZE && fsync(fa) == 0);
    memset(buf, 0xDD, FILE_SIZE);
    CHECK(pwrite(fb, buf, FILE_SIZE, 0) == FILE_SIZE && fsync(fb) == 0);

    CHECK(darwin_fs_volume_suspend(vol, now_ns()) == 0);

    read_image_file_exact(img, "a.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && (buffer_is_uniform(buf, FILE_SIZE, 0xAA) || buffer_is_uniform(buf, FILE_SIZE, 0xCC)));
    read_image_file_exact(img, "b.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && (buffer_is_uniform(buf, FILE_SIZE, 0xBB) || buffer_is_uniform(buf, FILE_SIZE, 0xDD)));

    CHECK(darwin_fs_volume_resume(vol) == 0);
    CHECK(darwin_fs_volume_suspend(vol, UINT64_MAX) == 0);

    read_image_file_exact(img, "a.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && buffer_is_uniform(buf, FILE_SIZE, 0xCC));
    read_image_file_exact(img, "b.bin", buf, &read_sz, FILE_SIZE);
    CHECK(read_sz == FILE_SIZE && buffer_is_uniform(buf, FILE_SIZE, 0xDD));

    int ext_fd = open(img, O_RDWR | O_CLOEXEC);
    CHECK(ext_fd >= 0);
    apfs_volume *ext_vol = nullptr;
    CHECK(apfs_open(ext_fd, &(apfs_open_options){.max_size_bytes = 4u << 20}, &ext_vol) == 0);
    apfs_stat st_c = {};
    CHECK(apfs_create(ext_vol, APFS_ROOT_INO, "ext.txt", 7, S_IFREG | 0644, 0, 0, &st_c) == 0);
    CHECK(apfs_commit(ext_vol, true) == 0);
    CHECK(apfs_close(ext_vol) == 0);
    close(ext_fd);

    CHECK(darwin_fs_volume_resume(vol) == -ESTALE);

    close(fa);
    close(fb);
    free(buf);
    CHECK(darwin_fs_volume_close(vol) == 0);
}

static void verify_base_system_lifecycle(const char *label, swipterm_darwin_data_format format, const char *sys_v1,
                                         const char *sys_v2, const char *runner_stub) {
    char data_path[PATH_MAX], run1[PATH_MAX], run2[PATH_MAX], run3[PATH_MAX];
    char rel[128];
    snprintf(rel, sizeof(rel), "data_%s", label);
    make_path(data_path, rel);
    snprintf(rel, sizeof(rel), "run1_%s", label);
    make_path(run1, rel);
    snprintf(rel, sizeof(rel), "run2_%s", label);
    make_path(run2, rel);
    snprintf(rel, sizeof(rel), "run3_%s", label);
    make_path(run3, rel);

    char *err = nullptr;
    CHECK_OK(swipterm_darwin_data_create(data_path, format, &err), err);
    CHECK_OK(swipterm_darwin_data_prepare(sys_v1, data_path, nullptr, nullptr, &err), err);

    swipterm_darwin_options opts1 = {
        .runner_path = runner_stub,
        .system_path = sys_v1,
        .data_path = data_path,
        .run_path = run1,
        .hostname = "test-v1",
    };
    swipterm_darwin_container *c1 = nullptr;
    CHECK_OK(swipterm_darwin_create(&opts1, &c1, &err), err);

    check_file_contents(c1, "/usr/bin/marker", "bin-v1");
    check_file_contents(c1, "/etc/motd", "motd-v1");
    check_file_contents(c1, "/private/etc/custom", "orig-v1");
    struct stat st = {};
    CHECK(swipterm_darwin_stat(c1, "/digest", false, &st) == ENOENT);
    void *plist = nullptr;
    size_t plist_sz = 0;
    CHECK(swipterm_darwin_read_file(c1, "/System/Library/CoreServices/SystemVersion.plist", &plist, &plist_sz) == 0);
    CHECK(strstr(plist, "ProductName") != nullptr);
    free(plist);

    CHECK(swipterm_darwin_write_file(c1, "/usr/bin/ro_write", "x", 1, 0644) == EROFS);
    CHECK(swipterm_darwin_make_directory(c1, "/usr/ro_dir", 0755, false) == EROFS);
    CHECK(swipterm_darwin_unlink(c1, "/usr/bin/marker", false) == EROFS);
    CHECK(swipterm_darwin_write_file(c1, "/System/ro_file", "x", 1, 0644) == EROFS);

    CHECK(swipterm_darwin_make_directory(c1, "/Users/alice", 0755, true) == 0);
    CHECK(swipterm_darwin_write_file(c1, "/Users/alice/notes.txt", "keep-me", 7, 0644) == 0);
    CHECK(swipterm_darwin_write_file(c1, "/private/etc/custom", "user-edited", 11, 0644) == 0);

    CHECK_OK(swipterm_darwin_suspend(c1, &err), err);
    CHECK_OK(swipterm_darwin_resume(c1, &err), err);
    check_file_contents(c1, "/Users/alice/notes.txt", "keep-me");
    check_file_contents(c1, "/usr/bin/marker", "bin-v1");

    swipterm_darwin_destroy(c1);

    CHECK_OK(swipterm_darwin_data_prepare(sys_v2, data_path, nullptr, nullptr, &err), err);
    swipterm_darwin_options opts2 = {
        .runner_path = runner_stub,
        .system_path = sys_v2,
        .data_path = data_path,
        .run_path = run2,
        .hostname = "test-v2",
    };
    swipterm_darwin_container *c2 = nullptr;
    CHECK_OK(swipterm_darwin_create(&opts2, &c2, &err), err);

    check_file_contents(c2, "/usr/bin/marker", "bin-v2");
    check_file_contents(c2, "/etc/motd", "motd-v2");
    check_file_contents(c2, "/private/etc/custom", "user-edited");
    check_file_contents(c2, "/Users/alice/notes.txt", "keep-me");
    CHECK(swipterm_darwin_write_file(c2, "/usr/bin/ro_write", "x", 1, 0644) == EROFS);

    char data_path2[PATH_MAX];
    snprintf(rel, sizeof(rel), "data2_%s", label);
    make_path(data_path2, rel);
    CHECK_OK(swipterm_darwin_data_create(data_path2, format, &err), err);
    CHECK_OK(swipterm_darwin_data_prepare(sys_v2, data_path2, nullptr, nullptr, &err), err);
    swipterm_darwin_options opts3 = {
        .runner_path = runner_stub,
        .system_path = sys_v2,
        .data_path = data_path2,
        .run_path = run3,
        .hostname = "test-v2-peer",
    };
    swipterm_darwin_container *c3 = nullptr;
    CHECK_OK(swipterm_darwin_create(&opts3, &c3, &err), err);
    check_file_contents(c3, "/usr/bin/marker", "bin-v2");

    swipterm_darwin_destroy(c3);
    swipterm_darwin_destroy(c2);
}

static void test_ro_base_system_mounts(void) {
    puts("ro_base_system_mounts");
    char sys_v1[PATH_MAX], sys_v2[PATH_MAX], runner_stub[PATH_MAX];
    make_path(sys_v1, "sys_v1.apfs");
    make_path(sys_v2, "sys_v2.apfs");
    make_path(runner_stub, "runner_stub");
    int stub_fd = open(runner_stub, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    CHECK(stub_fd >= 0);
    close(stub_fd);

    static const uint8_t uuid_v1[16] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    static const uint8_t uuid_v2[16] = {2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2};
    build_base_system_image(sys_v1, uuid_v1, "1111111111111111111111111111111111111111111111111111111111111111",
                            "bin-v1", "motd-v1", "orig-v1");
    build_base_system_image(sys_v2, uuid_v2, "2222222222222222222222222222222222222222222222222222222222222222",
                            "bin-v2", "motd-v2", "orig-v2");

    verify_base_system_lifecycle("fakefs", SWIPTERM_DARWIN_DATA_FAKEFS, sys_v1, sys_v2, runner_stub);
    verify_base_system_lifecycle("apfs", SWIPTERM_DARWIN_DATA_APFS, sys_v1, sys_v2, runner_stub);

    char bogus_dir[PATH_MAX], bogus_data[PATH_MAX];
    make_path(bogus_dir, "not_an_image_dir");
    make_path(bogus_data, "bogus_data");
    CHECK(mkdir(bogus_dir, 0755) == 0);
    char *err = nullptr;
    CHECK(swipterm_darwin_data_create(bogus_data, SWIPTERM_DARWIN_DATA_FAKEFS, &err) == 0);
    CHECK(swipterm_darwin_data_prepare(bogus_dir, bogus_data, nullptr, nullptr, &err) == EISDIR);
    free(err);
}

int main(void) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const char *base = getenv("TMPDIR");
    if (base == nullptr || *base == '\0') {
        base = "/Volumes/Solidigm/tmp";
    }
    mkdir(base, 0755);
    snprintf(test_dir, sizeof(test_dir), "%s/fs_volume_test.XXXXXX", base);
    CHECK(mkdtemp(test_dir) != nullptr);

    test_server_volume_operations();
    test_advisory_locks();
    test_suspend_resume_durability();
    test_ro_base_system_mounts();

    removefile(test_dir, nullptr, REMOVEFILE_RECURSIVE);
    puts("ok");
    return 0;
}
