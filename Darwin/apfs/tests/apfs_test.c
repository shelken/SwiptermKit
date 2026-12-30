#include "apfs/apfs.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

static const char *k_tmp_dir = "/Volumes/Solidigm/tmp/apfs_test_run";

#define CHECK(cond)                                                                                       \
    do {                                                                                                  \
        if (!(cond)) {                                                                                    \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                               \
            exit(1);                                                                                      \
        }                                                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                                    \
    do {                                                                                                  \
        long long _a = (long long)(a);                                                                    \
        long long _b = (long long)(b);                                                                    \
        if (_a != _b) {                                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _a, #b, _b);  \
            exit(1);                                                                                      \
        }                                                                                                 \
    } while (0)

static const apfs_open_options k_default_open = {};
static apfs_xid_t g_committed_xid;

static void note_commit(void *ctx, apfs_xid_t xid) {
    (void)ctx;
    g_committed_xid = xid;
}

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void run_fsck(const char *path) {
    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "/sbin/fsck_apfs -n -W -s '%s' >/Volumes/Solidigm/tmp/apfs_test_run/fsck.log 2>&1", path);
    int rc = system(cmd);
    if (rc != 0) {
        fprintf(stderr, "fsck_apfs FAILED (rc=%d) on %s:\n", rc, path);
        FILE *f = fopen("/Volumes/Solidigm/tmp/apfs_test_run/fsck.log", "r");
        if (f) {
            char line[512];
            while (fgets(line, sizeof(line), f)) {
                fputs(line, stderr);
            }
            fclose(f);
        }
        exit(1);
    }
}

static int open_img(const char *path, bool create) {
    int flags = O_RDWR | (create ? (O_CREAT | O_TRUNC) : 0);
    int fd = open(path, flags, 0644);
    CHECK(fd >= 0);
    return fd;
}

static void test_format_and_sparse(void) {
    char p32[256], p64[256], pcs[256];
    snprintf(p32, sizeof(p32), "%s/fmt32.img", k_tmp_dir);
    snprintf(p64, sizeof(p64), "%s/fmt64g.img", k_tmp_dir);
    snprintf(pcs, sizeof(pcs), "%s/fmtcs.img", k_tmp_dir);

    int fd = open_img(p32, true);
    apfs_format_options fopts = {.volume_size_bytes = 32ULL * 1024 * 1024, .volume_name = "Test32"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);
    close(fd);
    run_fsck(p32);

    fd = open_img(p64, true);
    apfs_format_options f64 = {.volume_size_bytes = 64ULL * 1024 * 1024 * 1024, .volume_name = "Data64G"};
    CHECK_EQ(apfs_format(fd, &f64), 0);
    struct stat st;
    CHECK_EQ(fstat(fd, &st), 0);
    CHECK_EQ(st.st_size, (off_t)(64ULL * 1024 * 1024 * 1024));
    CHECK(st.st_blocks * 512 < 1024 * 1024);
    close(fd);
    run_fsck(p64);
    char smcmd[512];
    snprintf(smcmd, sizeof(smcmd), "/System/Library/Filesystems/apfs.fs/Contents/Resources/sm_stats '%s' >/dev/null 2>&1",
             p64);
    CHECK_EQ(system(smcmd), 0);

    fd = open_img(pcs, true);
    apfs_format_options fcs = {
        .volume_size_bytes = 32ULL * 1024 * 1024,
        .volume_name = "CSVol",
        .case_sensitive = true,
    };
    CHECK_EQ(apfs_format(fd, &fcs), 0);
    close(fd);
    run_fsck(pcs);

    unlink(p32);
    unlink(p64);
    unlink(pcs);
    printf("[PASS] test_format_and_sparse (64 GiB sparse image < 1 MiB on disk)\n");
}

static void test_posix_ops(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/posix.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 64ULL * 1024 * 1024, .volume_name = "PosixVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.cache_slots = 512};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    apfs_stat st_dir, st_f, st_sym, st_sock, st_chr;
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "dirA", 4, 0755, 501, 20, &st_dir), 0);
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "dirA", 4, 0755, 501, 20, nullptr), -EEXIST);
    CHECK_EQ(apfs_create(vol, st_dir.ino, "hello.txt", 9, 0644, 501, 20, &st_f), 0);
    CHECK_EQ(apfs_pwrite(vol, st_f.ino, "hello world!", 12, 0, nullptr), 12);

    char rbuf[64] = {0};
    CHECK_EQ(apfs_pread(vol, st_f.ino, rbuf, sizeof(rbuf), 0), 12);
    CHECK_EQ(memcmp(rbuf, "hello world!", 12), 0);

    // Partial overwrite inside same tx (tests in-place dirty tx block optimization).
    CHECK_EQ(apfs_pwrite(vol, st_f.ino, "APFS!", 5, 6, nullptr), 5);
    CHECK_EQ(apfs_pread(vol, st_f.ino, rbuf, sizeof(rbuf), 0), 12);
    CHECK_EQ(memcmp(rbuf, "hello APFS!!", 12), 0);

    // Symlink & readlink.
    CHECK_EQ(apfs_symlink(vol, APFS_ROOT_INO, "link.txt", 8, "dirA/hello.txt", 14, S_IFLNK | 0755, 501, 20, &st_sym), 0);
    char symbuf[64] = {0};
    CHECK_EQ(apfs_readlink(vol, st_sym.ino, symbuf, sizeof(symbuf)), 14);
    CHECK_EQ(memcmp(symbuf, "dirA/hello.txt", 14), 0);

    // mknod for socket & char dev (with rdev).
    CHECK_EQ(apfs_mknod(vol, APFS_ROOT_INO, "s.sock", 6, S_IFSOCK | 0755, 501, 20, 0, &st_sock), 0);
    apfs_stat st_check;
    CHECK_EQ(apfs_getattr(vol, st_sock.ino, &st_check), 0);
    CHECK_EQ(S_ISSOCK(st_check.mode), true);
    CHECK_EQ(apfs_listxattr(vol, st_sock.ino, nullptr, 0), 0);

    CHECK_EQ(apfs_mknod(vol, APFS_ROOT_INO, "null_dev", 8, S_IFCHR | 0666, 0, 0, 0x03000002u, &st_chr), 0);
    CHECK_EQ(apfs_getattr(vol, st_chr.ino, &st_check), 0);
    CHECK_EQ(st_check.rdev, 0x03000002u);

    // setattr & get_name.
    apfs_stat sattr = {.mode = 0600, .uid = 1000, .gid = 100, .bsd_flags = 0x10};
    CHECK_EQ(apfs_setattr(vol, st_f.ino, APFS_SETATTR_MODE | APFS_SETATTR_UID | APFS_SETATTR_GID | APFS_SETATTR_BSD_FLAGS,
                          &sattr),
             0);
    CHECK_EQ(apfs_getattr(vol, st_f.ino, &st_check), 0);
    CHECK_EQ(st_check.mode & 07777, 0600);
    CHECK_EQ(st_check.uid, 1000);
    CHECK_EQ(st_check.gid, 100);
    CHECK_EQ(st_check.bsd_flags, 0x10);

    char nbuf[64] = {0};
    apfs_ino_t par = 0;
    CHECK_EQ(apfs_get_name(vol, st_f.ino, nbuf, sizeof(nbuf), &par), 0);
    CHECK_EQ(par, st_dir.ino);
    CHECK_EQ(strcmp(nbuf, "hello.txt"), 0);

    // Rename: same-dir, case-only, cross-dir, RENAME_EXCL, RENAME_SWAP, descendant check.
    apfs_stat st_dir2, st_f2;
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "dirB", 4, 0755, 501, 20, &st_dir2), 0);
    CHECK_EQ(apfs_create(vol, st_dir2.ino, "other.txt", 9, 0644, 501, 20, &st_f2), 0);
    CHECK_EQ(apfs_pwrite(vol, st_f2.ino, "OTHER", 5, 0, nullptr), 5);
    CHECK_EQ(apfs_rename(vol, st_dir.ino, "hello.txt", 9, st_dir.ino, "HELLO.TXT", 9, 0), 0);
    CHECK_EQ(apfs_rename(vol, st_dir.ino, "HELLO.TXT", 9, st_dir2.ino, "other.txt", 9, APFS_RENAME_EXCL), -EEXIST);
    CHECK_EQ(apfs_rename(vol, st_dir.ino, "HELLO.TXT", 9, st_dir2.ino, "other.txt", 9, APFS_RENAME_SWAP), 0);
    apfs_ino_t lu = 0;
    CHECK_EQ(apfs_lookup(vol, st_dir.ino, "HELLO.TXT", 9, &lu, nullptr), 0);
    CHECK_EQ(lu, st_f2.ino);
    CHECK_EQ(apfs_lookup(vol, st_dir2.ino, "other.txt", 9, &lu, nullptr), 0);
    CHECK_EQ(lu, st_f.ino);

    // rmdir non-empty fails; empty succeeds.
    CHECK_EQ(apfs_rmdir(vol, APFS_ROOT_INO, "dirA", 4), -ENOTEMPTY);
    CHECK_EQ(apfs_unlink(vol, st_dir.ino, "HELLO.TXT", 9, nullptr), 0);
    CHECK_EQ(apfs_rmdir(vol, APFS_ROOT_INO, "dirA", 4), 0);

    // Cookie readdir (1 entry at a time).
    uint64_t cookie = 0;
    size_t total_entries = 0;
    while (cookie != UINT64_MAX) {
        apfs_dirent ent;
        size_t got = 0;
        CHECK_EQ(apfs_readdir(vol, APFS_ROOT_INO, &cookie, &ent, 1, &got), 0);
        total_entries += got;
    }
    CHECK_EQ(total_entries, 4); // link.txt, s.sock, null_dev, dirB

    // statfs.
    apfs_statfs_info sfs;
    CHECK_EQ(apfs_statfs(vol, &sfs), 0);
    CHECK_EQ(sfs.block_size, 4096);
    CHECK_EQ(sfs.num_files, 1);
    CHECK_EQ(sfs.num_dirs, 1);
    CHECK_EQ(sfs.num_symlinks, 1);
    CHECK_EQ(sfs.num_other, 2);

    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_posix_ops\n");
}

static void test_hardlinks_xattrs_sparse_clone(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/features.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 64ULL * 1024 * 1024, .volume_name = "FeatVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    // Back cache with anonymous mmap to test apfs_cache_shm_read & apfs_shrink_cache.
    uint32_t slots = 1024;
    size_t shm_sz = apfs_cache_shm_size(slots);
    void *shm = mmap(nullptr, shm_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(shm != MAP_FAILED);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {
        .cache_shm = shm,
        .cache_shm_size = shm_sz,
        .cache_slots = slots,
    };
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    // 1. Hardlinks across directories.
    apfs_stat d1, f1, st;
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "sub", 3, 0755, 501, 20, &d1), 0);
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "hl_0", 4, 0644, 501, 20, &f1), 0);
    CHECK_EQ(apfs_pwrite(vol, f1.ino, "hardlink-data", 13, 0, nullptr), 13);
    CHECK_EQ(apfs_link(vol, f1.ino, APFS_ROOT_INO, "hl_1", 4), 0);
    CHECK_EQ(apfs_link(vol, f1.ino, d1.ino, "hl_2", 4), 0);
    CHECK_EQ(apfs_getattr(vol, f1.ino, &st), 0);
    CHECK_EQ(st.nlink, 3);
    CHECK_EQ(apfs_commit(vol, false), 0);

    // Unlink original name, verify primary name moves to surviving sibling.
    CHECK_EQ(apfs_unlink(vol, APFS_ROOT_INO, "hl_0", 4, nullptr), 0);
    CHECK_EQ(apfs_getattr(vol, f1.ino, &st), 0);
    CHECK_EQ(st.nlink, 2);
    char gname[64];
    apfs_ino_t gpar = 0;
    CHECK_EQ(apfs_get_name(vol, f1.ino, gname, sizeof(gname), &gpar), 0);
    CHECK(strcmp(gname, "hl_1") == 0 || strcmp(gname, "hl_2") == 0);

    // 2. Small inline + large stream-backed xattrs.
    CHECK_EQ(apfs_setxattr(vol, f1.ino, "user.small", "abc", 3, 0, APFS_XATTR_CREATE), 0);
    CHECK_EQ(apfs_setxattr(vol, f1.ino, "user.small", "def", 3, 0, APFS_XATTR_CREATE), -EEXIST);
    CHECK_EQ(apfs_setxattr(vol, f1.ino, "user.small", "defg", 4, 0, APFS_XATTR_REPLACE), 0);
    uint8_t big_xa[20000];
    for (size_t i = 0; i < sizeof(big_xa); i++) big_xa[i] = (uint8_t)(i * 37u + 11u);
    CHECK_EQ(apfs_setxattr(vol, f1.ino, "user.big", big_xa, sizeof(big_xa), 0, 0), 0);
    uint8_t big_out[20000];
    CHECK_EQ(apfs_getxattr(vol, f1.ino, "user.big", big_out, sizeof(big_out), 0), (ssize_t)sizeof(big_xa));
    CHECK_EQ(memcmp(big_xa, big_out, sizeof(big_xa)), 0);
    char xlist[128] = {0};
    ssize_t xl = apfs_listxattr(vol, f1.ino, xlist, sizeof(xlist));
    CHECK(xl > 0);

    // 3. Large 128 KiB file: verify 16 KiB extent alignment + lock-free SHM block cache read.
    apfs_stat fbig;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "big.bin", 7, 0644, 501, 20, &fbig), 0);
    uint8_t *buf128 = malloc(128 * 1024);
    for (size_t i = 0; i < 128 * 1024; i++) buf128[i] = (uint8_t)(i ^ (i >> 8));
    CHECK_EQ(apfs_pwrite(vol, fbig.ino, buf128, 128 * 1024, 0, nullptr), 128 * 1024);
    apfs_extent exts[16];
    size_t ecnt = 0;
    CHECK_EQ(apfs_get_extents(vol, fbig.ino, 0, exts, 16, &ecnt), 0);
    CHECK(ecnt >= 1);
    CHECK_EQ(exts[0].phys_block % 4u, 0u); // 16 KiB aligned!
    uint8_t shm_blk[4096];
    CHECK(apfs_cache_shm_read((const apfs_cache_shm_header *)shm, exts[0].phys_block, 0, shm_blk, 4096));
    CHECK_EQ(memcmp(shm_blk, buf128, 4096), 0);

    // 4. CoW Clone + partial overwrite + unshare.
    apfs_statfs_info sfs_before, sfs_after;
    CHECK_EQ(apfs_statfs(vol, &sfs_before), 0);
    apfs_stat fclone;
    CHECK_EQ(apfs_clone(vol, fbig.ino, APFS_ROOT_INO, "big_clone.bin", 13,
                        &(apfs_clone_options){.uid = 501, .gid = 20, .mode = 0644}, &fclone), 0);
    CHECK_EQ(apfs_statfs(vol, &sfs_after), 0);
    // Cloning 128 KiB must NOT allocate 32 data blocks!
    CHECK(sfs_after.used_blocks <= sfs_before.used_blocks + 2);

    // Overwrite 8 KiB in middle of clone, verify original unchanged!
    uint8_t patch[8192];
    memset(patch, 0xAA, sizeof(patch));
    CHECK_EQ(apfs_pwrite(vol, fclone.ino, patch, sizeof(patch), 32768, nullptr), (ssize_t)sizeof(patch));
    uint8_t *check_orig = malloc(128 * 1024);
    uint8_t *check_clone = malloc(128 * 1024);
    CHECK_EQ(apfs_pread(vol, fbig.ino, check_orig, 128 * 1024, 0), 128 * 1024);
    CHECK_EQ(memcmp(check_orig, buf128, 128 * 1024), 0);
    CHECK_EQ(apfs_pread(vol, fclone.ino, check_clone, 128 * 1024, 0), 128 * 1024);
    CHECK_EQ(memcmp(check_clone, buf128, 32768), 0);
    CHECK_EQ(memcmp(check_clone + 32768, patch, 8192), 0);
    CHECK_EQ(memcmp(check_clone + 40960, buf128 + 40960, 128 * 1024 - 40960), 0);

    // Delete original; clone must still read intact after commit.
    CHECK_EQ(apfs_unlink(vol, APFS_ROOT_INO, "big.bin", 7, nullptr), 0);
    CHECK_EQ(apfs_commit(vol, false), 0);
    CHECK_EQ(apfs_pread(vol, fclone.ino, check_clone, 128 * 1024, 0), 128 * 1024);
    CHECK_EQ(memcmp(check_clone + 32768, patch, 8192), 0);

    // 5. Sparse file + SEEK_DATA / SEEK_HOLE + truncate.
    apfs_stat fsp;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "sparse.bin", 10, 0644, 501, 20, &fsp), 0);
    CHECK_EQ(apfs_pwrite(vol, fsp.ino, "HEAD", 4, 0, nullptr), 4);
    CHECK_EQ(apfs_pwrite(vol, fsp.ino, "TAIL", 4, 1024 * 1024, nullptr), 4);
    uint64_t off_out = 0;
    CHECK_EQ(apfs_seek_data_hole(vol, fsp.ino, 0, true, &off_out), 0);
    CHECK_EQ(off_out, 4096);
    CHECK_EQ(apfs_seek_data_hole(vol, fsp.ino, 4096, false, &off_out), 0);
    CHECK_EQ(off_out, 1024 * 1024);
    uint8_t zbuf[4096];
    CHECK_EQ(apfs_pread(vol, fsp.ino, zbuf, 4096, 65536), 4096);
    for (size_t i = 0; i < 4096; i++) CHECK_EQ(zbuf[i], 0);
    CHECK_EQ(apfs_setattr(vol, fsp.ino, APFS_SETATTR_SIZE, &(apfs_stat){.size = 8192}), 0);
    CHECK_EQ(apfs_getattr(vol, fsp.ino, &st), 0);
    CHECK_EQ(st.size, 8192);
    CHECK_EQ(st.alloced_size, 4096);

    // 6. Shrink cache test.
    CHECK_EQ(apfs_commit(vol, false), 0);
    size_t shrunk = apfs_shrink_cache(vol, 16);
    CHECK(shrunk > 0);

    free(buf128);
    free(check_orig);
    free(check_clone);
    CHECK_EQ(apfs_close(vol), 0);
    munmap(shm, shm_sz);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_hardlinks_xattrs_sparse_clone\n");
}

typedef struct {
    apfs_ino_t pinned_open_ino;
} orphan_hook_ctx;

static bool hook_is_open(void *vctx, apfs_ino_t ino) {
    return ((orphan_hook_ctx *)vctx)->pinned_open_ino == ino;
}

static void test_orphans_and_extent_pin(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/orphan_pin.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 32ULL * 1024 * 1024, .volume_name = "OrphanVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    orphan_hook_ctx hctx = {.pinned_open_ino = 0};
    apfs_open_options oopts = {
        .cache_slots = 256,
        .hooks = {.is_inode_open = hook_is_open},
        .hooks_ctx = &hctx,
    };
    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    // Create file, mark open, unlink -> moved to private-dir.
    apfs_stat f1, st;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "open_del.txt", 12, 0644, 501, 20, &f1), 0);
    CHECK_EQ(apfs_pwrite(vol, f1.ino, "still-alive!", 12, 0, nullptr), 12);
    hctx.pinned_open_ino = f1.ino;
    CHECK_EQ(apfs_unlink(vol, APFS_ROOT_INO, "open_del.txt", 12, nullptr), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "open_del.txt", 12, nullptr, nullptr), -ENOENT);
    CHECK_EQ(apfs_getattr(vol, f1.ino, &st), 0);
    CHECK_EQ(st.nlink, 0);
    CHECK((st.flags & APFS_STAT_ORPHAN) != 0);
    char buf[32] = {0};
    CHECK_EQ(apfs_pread(vol, f1.ino, buf, sizeof(buf), 0), 12);
    CHECK_EQ(memcmp(buf, "still-alive!", 12), 0);

    // Extent pin test: create 64 KiB file, commit, pin extent, delete file, commit 3x -> raw disk blocks preserved!
    apfs_stat fpin;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "pinned.bin", 10, 0644, 501, 20, &fpin), 0);
    uint8_t pat[65536];
    memset(pat, 0x5A, sizeof(pat));
    CHECK_EQ(apfs_pwrite(vol, fpin.ino, pat, sizeof(pat), 0, nullptr), (ssize_t)sizeof(pat));
    CHECK_EQ(apfs_commit(vol, false), 0);

    apfs_extent exts[4];
    size_t ecnt = 0;
    CHECK_EQ(apfs_get_extents(vol, fpin.ino, 0, exts, 4, &ecnt), 0);
    CHECK(ecnt >= 1);
    uint64_t pinned_paddr = exts[0].phys_block;
    uint64_t pinned_blks = exts[0].length / APFS_BLOCK_SIZE;
    CHECK_EQ(apfs_extent_pin(vol, pinned_paddr, pinned_blks), 0);
    CHECK_EQ(apfs_unlink(vol, APFS_ROOT_INO, "pinned.bin", 10, nullptr), 0);

    // Create dummy churn across 3 commits.
    for (int i = 0; i < 3; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "churn_%d", i);
        apfs_stat cs;
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, nm, strlen(nm), 0644, 501, 20, &cs), 0);
        uint8_t dummy[8192];
        memset(dummy, 0xCC, sizeof(dummy));
        CHECK_EQ(apfs_pwrite(vol, cs.ino, dummy, sizeof(dummy), 0, nullptr), (ssize_t)sizeof(dummy));
        CHECK_EQ(apfs_commit(vol, false), 0);
    }
    // Verify pinned extent still contains 0x5A directly on disk!
    uint8_t raw_blk[4096];
    CHECK_EQ(pread(fd, raw_blk, 4096, (off_t)(pinned_paddr * 4096)), 4096);
    CHECK_EQ(raw_blk[0], 0x5A);
    CHECK_EQ(raw_blk[4095], 0x5A);

    CHECK_EQ(apfs_extent_unpin(vol, pinned_paddr, pinned_blks), 0);
    // Close WITH f1 still in private-dir; fsck must pass, and next open must sweep f1!
    CHECK_EQ(apfs_close(vol), 0);
    run_fsck(path);

    hctx.pinned_open_ino = 0;
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);
    CHECK(apfs_reap_pending(vol));
    while (apfs_reap_pending(vol)) {
        CHECK_EQ(apfs_reap_step(vol), 0);
    }
    CHECK_EQ(apfs_getattr(vol, f1.ino, &st), -ENOENT);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_orphans_and_extent_pin\n");
}

static void test_unicode_names(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/unicode.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 32ULL * 1024 * 1024, .volume_name = "UniVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fd, &k_default_open, &vol), 0);

    const char *create_names[] = {
        "caf\xc3\xa9",             // café (NFC)
        "Stra\303\237e",           // Straße
        "\xce\xa9mega",            // Ωmega
        "\xed\x95\x9c\xea\xb8\x80",// 한글 (NFC)
        "\xef\xac\x81le",          // ﬁle
        "a\xcc\xa3\xcc\x82",       // a + U+0323 + U+0302
        "A\xcc\x88",               // A + combining diaeresis
    };
    const char *lookup_names[] = {
        "CAFE\xcc\x81",
        "STRASSE",
        "\xcf\x89mega",
        "\xe1\x84\x92\xe1\x85\xa1\xe1\x86\xab\xe1\x84\x80\xe1\x85\xb3\xe1\x86\xaf", // Hangul NFD
        "FILE",
        "a\xcc\x82\xcc\xa3",
        "\xc3\xa4",                // ä (NFC)
    };
    apfs_ino_t inos[7];
    for (int i = 0; i < 7; i++) {
        apfs_stat st;
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, create_names[i], strlen(create_names[i]), 0644, 501, 20, &st), 0);
        inos[i] = st.ino;
    }
    for (int i = 0; i < 7; i++) {
        apfs_ino_t found = 0;
        CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, lookup_names[i], strlen(lookup_names[i]), &found, nullptr), 0);
        CHECK_EQ(found, inos[i]);
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, lookup_names[i], strlen(lookup_names[i]), 0644, 501, 20, nullptr),
                 -EEXIST);
    }

    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_unicode_names\n");
}

static void test_5000_files_stress_and_benchmark(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/stress5k.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 256ULL * 1024 * 1024, .volume_name = "Stress5K"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.cache_slots = 4096};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    double t0 = mono_ms();
    apfs_ino_t dirs[100];
    apfs_ino_t files[5000];
    uint8_t payload[512];
    for (int i = 0; i < 512; i++) payload[i] = (uint8_t)(i & 0xFF);

    for (int d = 0; d < 100; d++) {
        char dn[32];
        snprintf(dn, sizeof(dn), "dir_%03d", d);
        apfs_stat ds;
        CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, dn, strlen(dn), 0755, 501, 20, &ds), 0);
        dirs[d] = ds.ino;
    }
    for (int i = 0; i < 5000; i++) {
        char fn[32];
        snprintf(fn, sizeof(fn), "file_%05d.c", i);
        apfs_stat fs;
        CHECK_EQ(apfs_create(vol, dirs[i % 100], fn, strlen(fn), 0644, 501, 20, &fs), 0);
        files[i] = fs.ino;
        payload[0] = (uint8_t)(i & 0xFF);
        payload[1] = (uint8_t)((i >> 8) & 0xFF);
        CHECK_EQ(apfs_pwrite(vol, fs.ino, payload, sizeof(payload), 0, nullptr), (ssize_t)sizeof(payload));
    }
    for (int i = 0; i < 1000; i++) {
        char ln[32];
        snprintf(ln, sizeof(ln), "hard_%04d.c", i);
        CHECK_EQ(apfs_link(vol, files[i], dirs[(i + 50) % 100], ln, strlen(ln)), 0);
    }
    CHECK_EQ(apfs_commit(vol, true), 0);
    double t1 = mono_ms();
    printf("[BENCH] 100 dirs + 5,000 files (512B) + 1,000 hardlinks + full commit: %.1f ms\n", t1 - t0);

    CHECK_EQ(apfs_close(vol), 0);
    run_fsck(path);

    // Reopen, verify, then mass-delete 4,900 files + 1,000 hardlinks across >20 commits (cycles 16-slot IP ring!).
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);
    for (int i = 0; i < 5000; i += 250) {
        uint8_t chk[512];
        CHECK_EQ(apfs_pread(vol, files[i], chk, sizeof(chk), 0), (ssize_t)sizeof(chk));
        CHECK_EQ(chk[0], (uint8_t)(i & 0xFF));
        CHECK_EQ(chk[1], (uint8_t)((i >> 8) & 0xFF));
    }
    for (int i = 0; i < 1000; i++) {
        char ln[32];
        snprintf(ln, sizeof(ln), "hard_%04d.c", i);
        CHECK_EQ(apfs_unlink(vol, dirs[(i + 50) % 100], ln, strlen(ln), nullptr), 0);
        if ((i % 200) == 199) {
            CHECK_EQ(apfs_commit(vol, false), 0);
        }
    }
    for (int i = 0; i < 4900; i++) {
        char fn[32];
        snprintf(fn, sizeof(fn), "file_%05d.c", i);
        CHECK_EQ(apfs_unlink(vol, dirs[i % 100], fn, strlen(fn), nullptr), 0);
        if ((i % 250) == 249) {
            CHECK_EQ(apfs_commit(vol, false), 0);
        }
    }
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_5000_files_stress_and_benchmark (multi-level splits/merges + >20 IP ring commits)\n");
}

static void test_torn_write_crash_recovery(void) {
    char path[256], copy_path[256], cmd[1024];
    snprintf(path, sizeof(path), "%s/crash.img", k_tmp_dir);
    snprintf(copy_path, sizeof(copy_path), "%s/crash_torn.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 32ULL * 1024 * 1024, .volume_name = "CrashVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.hooks = {.on_commit = note_commit}};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);
    apfs_stat s1;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "committed.txt", 13, 0644, 501, 20, &s1), 0);
    CHECK_EQ(apfs_pwrite(vol, s1.ino, "checkpoint-A", 12, 0, nullptr), 12);
    CHECK_EQ(apfs_commit(vol, true), 0);
    apfs_xid_t good_xid = g_committed_xid;

    apfs_stat s2;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "torn.txt", 8, 0644, 501, 20, &s2), 0);
    CHECK_EQ(apfs_pwrite(vol, s2.ino, "checkpoint-B", 12, 0, nullptr), 12);
    CHECK_EQ(apfs_commit(vol, false), 0);
    apfs_xid_t torn_xid = g_committed_xid;
    CHECK_EQ(torn_xid, good_xid + 1);

    // Snapshot raw file BEFORE clean close (simulates sudden power/process death after commit(false)).
    snprintf(cmd, sizeof(cmd), "cp '%s' '%s'", path, copy_path);
    CHECK_EQ(system(cmd), 0);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);

    int cfd = open_img(copy_path, false);
    uint8_t blk[4096];
    for (uint64_t p = 1; p < 17; p++) {
        CHECK_EQ(pread(cfd, blk, 4096, (off_t)(p * 4096)), 4096);
        uint64_t xid = 0;
        memcpy(&xid, blk + 16, 8);
        if (xid == torn_xid) {
            blk[100] ^= 0xFFu;
            CHECK_EQ(pwrite(cfd, blk, 4096, (off_t)(p * 4096)), 4096);
        }
    }

    apfs_volume *rec = nullptr;
    CHECK_EQ(apfs_open(cfd, &k_default_open, &rec), 0);
    apfs_ino_t found = 0;
    CHECK_EQ(apfs_lookup(rec, APFS_ROOT_INO, "committed.txt", 13, &found, nullptr), 0);
    CHECK_EQ(apfs_lookup(rec, APFS_ROOT_INO, "torn.txt", 8, &found, nullptr), -ENOENT);
    char rbuf[32] = {0};
    CHECK_EQ(apfs_pread(rec, s1.ino, rbuf, sizeof(rbuf), 0), 12);
    CHECK_EQ(memcmp(rbuf, "checkpoint-A", 12), 0);
    apfs_stat s3;
    CHECK_EQ(apfs_create(rec, APFS_ROOT_INO, "after_rec.txt", 13, 0644, 501, 20, &s3), 0);
    CHECK_EQ(apfs_pwrite(rec, s3.ino, "recovered-ok", 12, 0, nullptr), 12);
    CHECK_EQ(apfs_close(rec), 0);
    close(cfd);

    run_fsck(copy_path);
    unlink(path);
    unlink(copy_path);
    printf("[PASS] test_torn_write_crash_recovery (rolled back xid %llu -> %llu cleanly)\n",
           (unsigned long long)torn_xid, (unsigned long long)good_xid);
}

static void test_macos_bidirectional_interop(void) {
    char img_a[256], img_b[256], mnt[256], cmd[4096];
    snprintf(img_a, sizeof(img_a), "%s/interop_ours.img", k_tmp_dir);
    snprintf(img_b, sizeof(img_b), "%s/interop_apple.img", k_tmp_dir);
    snprintf(mnt, sizeof(mnt), "%s/mnt", k_tmp_dir);
    mkdir(mnt, 0755);

    // Direction A: Our apfs_format + writes -> macOS mount_apfs reads & verifies!
    int fd = open_img(img_a, true);
    apfs_format_options fopts = {.volume_size_bytes = 32ULL * 1024 * 1024, .volume_name = "SwiptermInterop"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);
    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fd, &k_default_open, &vol), 0);
    apfs_stat f1, d1, fcl;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "hello.txt", 9, 0644, getuid(), getgid(), &f1), 0);
    CHECK_EQ(apfs_pwrite(vol, f1.ino, "from-swipterm-apfs", 18, 0, nullptr), 18);
    CHECK_EQ(apfs_link(vol, f1.ino, APFS_ROOT_INO, "hello_hard.txt", 14), 0);
    CHECK_EQ(apfs_symlink(vol, APFS_ROOT_INO, "hello_sym.txt", 13, "hello.txt", 9, S_IFLNK | 0755, getuid(), getgid(), nullptr), 0);
    CHECK_EQ(apfs_setxattr(vol, f1.ino, "user.tag", "ok42", 4, 0, 0), 0);
    {
        static const uint8_t everyone_guid[16] = {
            0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0xAB, 0xCD, 0xEF, 0x00, 0x00, 0x00, 0x0C,
        };
        acl_t acl = acl_init(1);
        CHECK(acl != nullptr);
        acl_entry_t entry = nullptr;
        CHECK_EQ(acl_create_entry(&acl, &entry), 0);
        CHECK_EQ(acl_set_tag_type(entry, ACL_EXTENDED_ALLOW), 0);
        CHECK_EQ(acl_set_qualifier(entry, everyone_guid), 0);
        acl_permset_t perms = nullptr;
        CHECK_EQ(acl_get_permset(entry, &perms), 0);
        CHECK_EQ(acl_add_perm(perms, ACL_READ_DATA), 0);
        CHECK_EQ(acl_set_permset(entry, perms), 0);
        uint8_t secbuf[256];
        ssize_t seclen = acl_copy_ext(secbuf, acl, sizeof(secbuf));
        CHECK(seclen > 0);
        CHECK_EQ(apfs_setxattr(vol, f1.ino, "com.apple.system.Security", secbuf, (size_t)seclen, 0, 0), 0);
        acl_free(acl);
    }
    CHECK_EQ(apfs_clone(vol, f1.ino, APFS_ROOT_INO, "hello_clone.txt", 15,
                        &(apfs_clone_options){.uid = getuid(), .gid = getgid(), .mode = 0644}, &fcl), 0);
    CHECK_EQ(apfs_getxattr(vol, fcl.ino, "com.apple.system.Security", nullptr, 0, 0), -ENOATTR);
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "caf\xc3\xa9", 5, 0755, getuid(), getgid(), &d1), 0);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(img_a);

    snprintf(cmd, sizeof(cmd),
             "OUT=$(diskutil image attach --noMount '%s' 2>&1) && "
             "RAW=$(echo \"$OUT\" | awk '/\\/dev\\/disk/ {print $1; exit}') && "
             "VOL=$(echo \"$OUT\" | awk '/Apple_APFS_Volume|disk[0-9]+s1/ {print $1}' | tail -n 1) && "
             "mount_apfs \"$VOL\" '%s' && "
             "test \"$(cat '%s/hello.txt')\" = 'from-swipterm-apfs' && "
             "test \"$(cat '%s/hello_hard.txt')\" = 'from-swipterm-apfs' && "
             "test \"$(cat '%s/hello_clone.txt')\" = 'from-swipterm-apfs' && "
             "test \"$(readlink '%s/hello_sym.txt')\" = 'hello.txt' && "
             "test \"$(xattr -p user.tag '%s/hello.txt')\" = 'ok42' && "
             "test \"$(xattr -p user.tag '%s/hello_clone.txt')\" = 'ok42' && "
             "ls -lde '%s/hello.txt' | grep -q 'everyone allow read' && "
             "test -z \"$(ls -lde '%s/hello_clone.txt' | sed 1d)\" && "
             "test -d '%s/CAFE\xcc\x81' && "
             "umount '%s' && diskutil eject \"$RAW\" >/dev/null 2>&1",
             img_a, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt);
    CHECK_EQ(system(cmd), 0);
    run_fsck(img_a);

    // Direction B: Apple newfs_apfs + mount_apfs writes -> our engine reads & mutates -> macOS fsck & mount verify!
    snprintf(cmd, sizeof(cmd),
             "truncate -s 32M '%s' && /sbin/newfs_apfs -v AppleCreated '%s' >/dev/null 2>&1 && "
             "OUT=$(diskutil image attach --noMount '%s' 2>&1) && "
             "RAW=$(echo \"$OUT\" | awk '/\\/dev\\/disk/ {print $1; exit}') && "
             "VOL=$(echo \"$OUT\" | awk '/Apple_APFS_Volume|disk[0-9]+s1/ {print $1}' | tail -n 1) && "
             "mount_apfs \"$VOL\" '%s' && "
             "printf 'apple-origin' > '%s/origin.txt' && "
             "ln '%s/origin.txt' '%s/origin_hl.txt' && "
             "ln -s origin.txt '%s/origin_sym.txt' && "
             "xattr -w user.apple yes '%s/origin.txt' && "
             "chmod +a 'everyone allow read' '%s/origin.txt' && "
             "cp -c '%s/origin.txt' '%s/origin_clone.txt' && "
             "umount '%s' && diskutil eject \"$RAW\" >/dev/null 2>&1",
             img_b, img_b, img_b, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt, mnt);
    CHECK_EQ(system(cmd), 0);

    fd = open_img(img_b, false);
    apfs_open_options ro_opts = {.read_only = true, .cache_slots = 128};
    CHECK_EQ(apfs_open(fd, &ro_opts, &vol), 0);
    apfs_ino_t ro_ino = 0;
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "origin.txt", 10, &ro_ino, nullptr), 0);
    char ro_buf[32] = {0};
    CHECK_EQ(apfs_pread(vol, ro_ino, ro_buf, sizeof(ro_buf), 0), 12);
    CHECK_EQ(memcmp(ro_buf, "apple-origin", 12), 0);
    CHECK_EQ(apfs_close(vol), 0);

    CHECK_EQ(apfs_open(fd, &k_default_open, &vol), 0);
    apfs_ino_t oino = 0, clino = 0, symino = 0;
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "origin.txt", 10, &oino, nullptr), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "origin_clone.txt", 16, &clino, nullptr), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "origin_sym.txt", 14, &symino, nullptr), 0);
    char buf[64] = {0};
    CHECK_EQ(apfs_pread(vol, oino, buf, sizeof(buf), 0), 12);
    CHECK_EQ(memcmp(buf, "apple-origin", 12), 0);
    CHECK_EQ(apfs_getxattr(vol, oino, "user.apple", buf, sizeof(buf), 0), 3);
    CHECK_EQ(memcmp(buf, "yes", 3), 0);
    {
        uint8_t secbuf[256];
        ssize_t seclen = apfs_getxattr(vol, oino, "com.apple.system.Security", secbuf, sizeof(secbuf), 0);
        CHECK(seclen > 0);
        acl_t acl = acl_copy_int(secbuf);
        CHECK(acl != nullptr);
        acl_entry_t entry = nullptr;
        CHECK_EQ(acl_get_entry(acl, ACL_FIRST_ENTRY, &entry), 0);
        acl_tag_t tag = ACL_UNDEFINED_TAG;
        CHECK_EQ(acl_get_tag_type(entry, &tag), 0);
        CHECK_EQ(tag, ACL_EXTENDED_ALLOW);
        acl_permset_t perms = nullptr;
        CHECK_EQ(acl_get_permset(entry, &perms), 0);
        CHECK_EQ(acl_get_perm_np(perms, ACL_READ_DATA), 1);
        acl_free(acl);
    }
    CHECK_EQ(apfs_readlink(vol, symino, buf, sizeof(buf)), 10);
    CHECK_EQ(memcmp(buf, "origin.txt", 10), 0);

    // Mutate Apple-created volume with our engine (CoW-modify Apple's clone + create new file).
    CHECK_EQ(apfs_pwrite(vol, clino, "mutated-by-us", 13, 0, nullptr), 13);
    apfs_stat nf;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "added.txt", 9, 0644, getuid(), getgid(), &nf), 0);
    CHECK_EQ(apfs_pwrite(vol, nf.ino, "added-content", 13, 0, nullptr), 13);
    {
        uint8_t secbuf[256];
        ssize_t seclen = apfs_getxattr(vol, oino, "com.apple.system.Security", secbuf, sizeof(secbuf), 0);
        CHECK(seclen > 0);
        CHECK_EQ(apfs_setxattr(vol, nf.ino, "com.apple.system.Security", secbuf, (size_t)seclen, 0, 0), 0);
        CHECK_EQ(apfs_removexattr(vol, nf.ino, "com.apple.system.Security"), 0);
        CHECK_EQ(apfs_getxattr(vol, nf.ino, "com.apple.system.Security", nullptr, 0, 0), -ENOATTR);
    }
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(img_b);

    snprintf(cmd, sizeof(cmd),
             "OUT=$(diskutil image attach --noMount '%s' 2>&1) && "
             "RAW=$(echo \"$OUT\" | awk '/\\/dev\\/disk/ {print $1; exit}') && "
             "VOL=$(echo \"$OUT\" | awk '/Apple_APFS_Volume|disk[0-9]+s1/ {print $1}' | tail -n 1) && "
             "mount_apfs \"$VOL\" '%s' && "
             "test \"$(cat '%s/origin.txt')\" = 'apple-origin' && "
             "test \"$(cat '%s/origin_clone.txt')\" = 'mutated-by-us' && "
             "test \"$(cat '%s/added.txt')\" = 'added-content' && "
             "umount '%s' && diskutil eject \"$RAW\" >/dev/null 2>&1",
             img_b, mnt, mnt, mnt, mnt, mnt);
    CHECK_EQ(system(cmd), 0);

    rmdir(mnt);
    unlink(img_a);
    unlink(img_b);
    printf("[PASS] test_macos_bidirectional_interop (our<->macOS apfs.kext + fsck_apfs)\n");
}

static uint32_t ref_apfs_name_hash_ascii(const char *s, size_t len, bool ci) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        uint32_t v = (uint8_t)s[i];
        if (ci && v >= 'A' && v <= 'Z') {
            v += 'a' - 'A';
        }
        for (int b = 0; b < 4; b++) {
            crc ^= (v >> (b * 8)) & 0xFFu;
            for (int k = 0; k < 8; k++) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0x82F63B78u) : (crc >> 1);
            }
        }
    }
    return crc & 0x3FFFFFu;
}

static void test_stat_flags_and_hash(void) {
    const char *samples[] = {"a", "Makefile", "README.md", "git-2.52.0", "file_01234.c", "XYZ_ABC_123"};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        size_t slen = strlen(samples[i]);
        CHECK_EQ(apfs_name_hash(samples[i], slen, false), ref_apfs_name_hash_ascii(samples[i], slen, false));
        CHECK_EQ(apfs_name_hash(samples[i], slen, true), ref_apfs_name_hash_ascii(samples[i], slen, true));
    }

    char path[256];
    snprintf(path, sizeof(path), "%s/ex_api.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 64ULL * 1024 * 1024, .volume_name = "ExApiVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.cache_slots = 512};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    apfs_stat st_f, st_w, st_g;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "ex.bin", 6, 0644, 501, 20, &st_f), 0);
    CHECK((st_f.flags & APFS_STAT_NO_XATTR) != 0);

    uint8_t data20k[20000];
    for (size_t i = 0; i < sizeof(data20k); i++) {
        data20k[i] = (uint8_t)(i * 17u + 3u);
    }
    CHECK_EQ(apfs_pwrite(vol, st_f.ino, data20k, sizeof(data20k), 0, &st_w), (ssize_t)sizeof(data20k));
    CHECK_EQ(st_w.size, sizeof(data20k));
    CHECK_EQ(st_w.alloced_size, 20480u);
    CHECK((st_w.flags & APFS_STAT_NO_XATTR) != 0);

    apfs_extent exts[4];
    size_t ecnt = 0;
    CHECK_EQ(apfs_get_extents(vol, st_f.ino, 0, exts, 4, &ecnt), 0);
    CHECK_EQ(ecnt, 1u);
    CHECK_EQ(exts[0].phys_block % 4u, 0u);

    CHECK_EQ(apfs_pwrite(vol, st_f.ino, "PATCH", 5, 100, &st_w), 5);
    CHECK_EQ(st_w.size, sizeof(data20k));

    CHECK_EQ(apfs_setxattr(vol, st_f.ino, "user.k", "v", 1, 0, 0), 0);
    CHECK_EQ(apfs_getattr(vol, st_f.ino, &st_g), 0);
    CHECK((st_g.flags & APFS_STAT_NO_XATTR) == 0);
    CHECK_EQ(apfs_removexattr(vol, st_f.ino, "user.k"), 0);
    CHECK_EQ(apfs_getattr(vol, st_f.ino, &st_g), 0);
    CHECK((st_g.flags & APFS_STAT_NO_XATTR) != 0);

    CHECK_EQ(apfs_close(vol), 0);

    uint8_t zeros[4096] = {0};
    CHECK_EQ(pwrite(fd, zeros, sizeof(zeros), 0), (ssize_t)sizeof(zeros));
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);
    uint8_t check[20000];
    CHECK_EQ(apfs_pread(vol, st_f.ino, check, sizeof(check), 0), (ssize_t)sizeof(check));
    CHECK_EQ(memcmp(check, data20k, 100), 0);
    CHECK_EQ(memcmp(check + 100, "PATCH", 5), 0);
    CHECK_EQ(memcmp(check + 105, data20k + 105, sizeof(data20k) - 105), 0);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_stat_flags_and_hash\n");
}

static void test_mass_delete_and_sparse_reclaim(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/reclaim20k.img", k_tmp_dir);
    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 2ULL * 1024 * 1024 * 1024, .volume_name = "ReclaimVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.cache_slots = 4096};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    uint8_t payload[6000];
    for (size_t i = 0; i < sizeof(payload); i++) {
        payload[i] = (uint8_t)(i ^ 0x5Au);
    }
    for (int round = 0; round < 3; round++) {
        apfs_stat rdir;
        char dname[32];
        snprintf(dname, sizeof(dname), "r_%d", round);
        CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, dname, strlen(dname), 0755, 501, 20, &rdir), 0);
        for (int i = 0; i < 2000; i++) {
            char fname[32];
            snprintf(fname, sizeof(fname), "f_%04d.dat", i);
            apfs_stat fst;
            CHECK_EQ(apfs_create(vol, rdir.ino, fname, strlen(fname), 0644, 501, 20, &fst), 0);
            size_t sz = (i % 4 == 0) ? sizeof(payload) : 1700u;
            CHECK_EQ(apfs_pwrite(vol, fst.ino, payload, sz, 0, nullptr), (ssize_t)sz);
        }
        CHECK_EQ(apfs_commit(vol, false), 0);
        for (int i = 0; i < 2000; i++) {
            char fname[32];
            snprintf(fname, sizeof(fname), "f_%04d.dat", i);
            CHECK_EQ(apfs_unlink(vol, rdir.ino, fname, strlen(fname), nullptr), 0);
        }
        CHECK_EQ(apfs_rmdir(vol, APFS_ROOT_INO, dname, strlen(dname)), 0);
        CHECK_EQ(apfs_commit(vol, false), 0);
    }

    apfs_stat mdir;
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "mass20k", 7, 0755, 501, 20, &mdir), 0);
    for (int i = 0; i < 20500; i++) {
        char fname[32];
        snprintf(fname, sizeof(fname), "m_%05d", i);
        apfs_stat fst;
        CHECK_EQ(apfs_create(vol, mdir.ino, fname, strlen(fname), 0644, 501, 20, &fst), 0);
        CHECK_EQ(apfs_pwrite(vol, fst.ino, payload, 128, 0, nullptr), 128);
    }
    CHECK_EQ(apfs_commit(vol, false), 0);
    for (int i = 0; i < 20500; i++) {
        char fname[32];
        snprintf(fname, sizeof(fname), "m_%05d", i);
        CHECK_EQ(apfs_unlink(vol, mdir.ino, fname, strlen(fname), nullptr), 0);
    }
    CHECK_EQ(apfs_rmdir(vol, APFS_ROOT_INO, "mass20k", 7), 0);
    CHECK_EQ(apfs_close(vol), 0);

    struct stat host_st;
    CHECK_EQ(fstat(fd, &host_st), 0);
    uint64_t host_bytes = (uint64_t)host_st.st_blocks * 512ULL;
    CHECK(host_bytes < 4ULL * 1024 * 1024);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_mass_delete_and_sparse_reclaim (20,500 files deleted; host disk %.2f MiB)\n",
           (double)host_bytes / (1024.0 * 1024.0));
}

static void test_large_data_writeback_and_cow(void) {
    char path[256], crash_path[256];
    snprintf(path, sizeof(path), "%s/writeback.img", k_tmp_dir);
    snprintf(crash_path, sizeof(crash_path), "%s/writeback_crash.img", k_tmp_dir);
    unlink(path);
    unlink(crash_path);

    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 128ULL * 1024 * 1024, .volume_name = "WritebackVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.cache_slots = 16384, .hooks = {.on_commit = note_commit}};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    apfs_stat base_st;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "base.txt", 8, 0644, getuid(), getgid(), &base_st), 0);
    CHECK_EQ(apfs_pwrite(vol, base_st.ino, "baseline-committed", 18, 0, nullptr), 18);
    CHECK_EQ(apfs_commit(vol, true), 0);

    apfs_xid_t xid0 = g_committed_xid;

    enum { FILE_COUNT = 20, FILE_SIZE = 1024 * 1024 };
    uint8_t *wbuf = malloc(FILE_SIZE);
    uint8_t *rbuf = malloc(FILE_SIZE);
    CHECK(wbuf != nullptr && rbuf != nullptr);

    apfs_ino_t inos[FILE_COUNT] = {0};
    for (int i = 0; i < FILE_COUNT; i++) {
        char name[32];
        int nlen = snprintf(name, sizeof(name), "wb_%02d.bin", i);
        apfs_stat fst;
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, name, (size_t)nlen, 0644, getuid(), getgid(), &fst), 0);
        inos[i] = fst.ino;
        for (size_t j = 0; j < FILE_SIZE; j++) {
            wbuf[j] = (uint8_t)((i * 31u + (j >> 8) * 17u + (j & 0xFFu)) & 0xFFu);
        }
        CHECK_EQ(apfs_pwrite(vol, fst.ino, wbuf, FILE_SIZE, 0, nullptr), FILE_SIZE);
    }

    CHECK_EQ(g_committed_xid, xid0);

    uint8_t patch_a[2048];
    uint8_t patch_b[5000];
    memset(patch_a, 0xA5, sizeof(patch_a));
    memset(patch_b, 0x5A, sizeof(patch_b));
    CHECK_EQ(apfs_pwrite(vol, inos[0], patch_a, sizeof(patch_a), 512, nullptr), (ssize_t)sizeof(patch_a));
    CHECK_EQ(apfs_pwrite(vol, inos[0], patch_b, sizeof(patch_b), 4000, nullptr), (ssize_t)sizeof(patch_b));

    for (size_t j = 0; j < FILE_SIZE; j++) {
        wbuf[j] = (uint8_t)(((j >> 8) * 17u + (j & 0xFFu)) & 0xFFu);
    }
    memcpy(wbuf + 512, patch_a, sizeof(patch_a));
    memcpy(wbuf + 4000, patch_b, sizeof(patch_b));
    CHECK_EQ(apfs_pread(vol, inos[0], rbuf, FILE_SIZE, 0), FILE_SIZE);
    CHECK_EQ(memcmp(rbuf, wbuf, FILE_SIZE), 0);

    CHECK_EQ(clonefile(path, crash_path, 0), 0);
    {
        int cfd = open_img(crash_path, false);
        apfs_volume *cvol = nullptr;
        CHECK_EQ(apfs_open(cfd, &k_default_open, &cvol), 0);
        apfs_ino_t bino = 0, dummy = 0;
        CHECK_EQ(apfs_lookup(cvol, APFS_ROOT_INO, "base.txt", 8, &bino, nullptr), 0);
        char bbuf[32] = {0};
        CHECK_EQ(apfs_pread(cvol, bino, bbuf, sizeof(bbuf), 0), 18);
        CHECK_EQ(memcmp(bbuf, "baseline-committed", 18), 0);
        CHECK_EQ(apfs_lookup(cvol, APFS_ROOT_INO, "wb_00.bin", 9, &dummy, nullptr), -ENOENT);
        CHECK_EQ(apfs_close(cvol), 0);
        close(cfd);
        run_fsck(crash_path);
        unlink(crash_path);
    }

    CHECK_EQ(apfs_commit(vol, false), 0);
    CHECK(g_committed_xid > xid0);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);

    fd = open_img(path, false);
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);
    apfs_ino_t re_ino0 = 0, re_ino19 = 0;
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "wb_00.bin", 9, &re_ino0, nullptr), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "wb_19.bin", 9, &re_ino19, nullptr), 0);
    CHECK_EQ(apfs_pread(vol, re_ino0, rbuf, FILE_SIZE, 0), FILE_SIZE);
    CHECK_EQ(memcmp(rbuf, wbuf, FILE_SIZE), 0);
    for (size_t j = 0; j < FILE_SIZE; j++) {
        wbuf[j] = (uint8_t)((19u * 31u + (j >> 8) * 17u + (j & 0xFFu)) & 0xFFu);
    }
    CHECK_EQ(apfs_pread(vol, re_ino19, rbuf, FILE_SIZE, 0), FILE_SIZE);
    CHECK_EQ(memcmp(rbuf, wbuf, FILE_SIZE), 0);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);

    free(wbuf);
    free(rbuf);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_large_data_writeback_and_cow (20 MiB writeback, CoW overwrite, pre-commit crash & fsck)\n");
}

static void test_deterministic_format_and_reformat(void) {
    char pa[256], pb[256];
    snprintf(pa, sizeof(pa), "%s/det_a.img", k_tmp_dir);
    snprintf(pb, sizeof(pb), "%s/det_b.img", k_tmp_dir);

    const uint64_t size = 4ULL * 1024 * 1024;
    apfs_format_options opts = {
        .volume_size_bytes = size,
        .volume_name = "BaseSystem",
        .case_sensitive = false,
        .container_uuid = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x47, 0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x01},
        .volume_uuid = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF, 0x40, 0x11, 0x82, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88},
        .timestamp_ns = 1700000000000000000ULL,
    };

    int fda = open_img(pa, true);
    int fdb = open_img(pb, true);
    CHECK_EQ(apfs_format(fda, &opts), 0);
    CHECK_EQ(apfs_format(fdb, &opts), 0);

    uint8_t *ba = malloc(size);
    uint8_t *bb = malloc(size);
    CHECK(ba != nullptr && bb != nullptr);
    CHECK_EQ(pread(fda, ba, size, 0), (ssize_t)size);
    CHECK_EQ(pread(fdb, bb, size, 0), (ssize_t)size);
    CHECK_EQ(memcmp(ba, bb, size), 0);
    free(ba);
    free(bb);
    close(fdb);

    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fda, &k_default_open, &vol), 0);
    uint8_t got_uuid[16] = {0};
    apfs_get_volume_uuid(vol, got_uuid);
    CHECK_EQ(memcmp(got_uuid, opts.volume_uuid, 16), 0);
    apfs_statfs_info sfs;
    CHECK_EQ(apfs_statfs(vol, &sfs), 0);
    CHECK_EQ(memcmp(sfs.uuid, opts.volume_uuid, 16), 0);

    for (int i = 0; i < 3; i++) {
        char nm[32];
        int nlen = snprintf(nm, sizeof(nm), "old_%d.txt", i);
        apfs_stat st;
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, nm, (size_t)nlen, 0644, 0, 0, &st), 0);
        CHECK_EQ(apfs_pwrite(vol, st.ino, "stale", 5, 0, nullptr), 5);
        CHECK_EQ(apfs_commit(vol, true), 0);
    }
    CHECK_EQ(apfs_close(vol), 0);
    run_fsck(pa);

    apfs_format_options reformat = opts;
    reformat.container_uuid[15] = 0x02;
    reformat.volume_uuid[15] = 0x99;
    CHECK_EQ(apfs_format(fda, &reformat), 0);

    CHECK_EQ(apfs_open(fda, &k_default_open, &vol), 0);
    apfs_get_volume_uuid(vol, got_uuid);
    CHECK_EQ(memcmp(got_uuid, reformat.volume_uuid, 16), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "old_0.txt", 9, nullptr, nullptr), -ENOENT);
    CHECK_EQ(apfs_close(vol), 0);
    close(fda);

    run_fsck(pa);
    unlink(pa);
    unlink(pb);
    printf("[PASS] test_deterministic_format_and_reformat\n");
}

typedef struct {
    apfs_volume *vol;
    apfs_ino_t dir_ino;
    apfs_ino_t small_ino;
    apfs_ino_t big_ino;
    apfs_ino_t sparse_ino;
    apfs_ino_t sym_ino;
    const uint8_t *big_expected;
    size_t big_size;
    const uint8_t *xa_expected;
    size_t xa_size;
    uint8_t uuid_expected[16];
    int tid;
} ro_reader_ctx;

static void *ro_reader_thread(void *arg) {
    const ro_reader_ctx *ctx = (const ro_reader_ctx *)arg;
    uint8_t *rbuf = malloc(ctx->big_size);
    uint8_t *xbuf = malloc(ctx->xa_size);
    CHECK(rbuf != nullptr && xbuf != nullptr);

    for (int iter = 0; iter < 64; iter++) {
        apfs_ino_t ino = 0;
        uint8_t dtype = 0;
        CHECK_EQ(apfs_lookup(ctx->vol, ctx->dir_ino, "big.bin", 7, &ino, &dtype), 0);
        CHECK_EQ(ino, ctx->big_ino);
        CHECK_EQ(dtype, DT_REG);

        apfs_stat st;
        CHECK_EQ(apfs_getattr(ctx->vol, ctx->big_ino, &st), 0);
        CHECK_EQ(st.size, ctx->big_size);

        CHECK_EQ(apfs_pread(ctx->vol, ctx->big_ino, rbuf, ctx->big_size, 0), (ssize_t)ctx->big_size);
        CHECK_EQ(memcmp(rbuf, ctx->big_expected, ctx->big_size), 0);

        char sbuf[16] = {0};
        CHECK_EQ(apfs_pread(ctx->vol, ctx->small_ino, sbuf, sizeof(sbuf), 0), 11);
        CHECK_EQ(memcmp(sbuf, "ro-small-ok", 11), 0);

        uint8_t sp_page[4096];
        CHECK_EQ(apfs_pread(ctx->vol, ctx->sparse_ino, sp_page, sizeof(sp_page), 65536), (ssize_t)sizeof(sp_page));
        for (size_t i = 0; i < sizeof(sp_page); i++) {
            CHECK_EQ(sp_page[i], 0);
        }
        uint64_t off = 0;
        CHECK_EQ(apfs_seek_data_hole(ctx->vol, ctx->sparse_ino, 0, true, &off), 0);
        CHECK_EQ(off, 4096);
        CHECK_EQ(apfs_seek_data_hole(ctx->vol, ctx->sparse_ino, 4096, false, &off), 0);
        CHECK_EQ(off, 262144);

        char linkbuf[64] = {0};
        CHECK_EQ(apfs_readlink(ctx->vol, ctx->sym_ino, linkbuf, sizeof(linkbuf)), 11);
        CHECK_EQ(memcmp(linkbuf, "sub/big.bin", 11), 0);

        apfs_extent exts[8];
        size_t ecnt = 0;
        CHECK_EQ(apfs_get_extents(ctx->vol, ctx->big_ino, 0, exts, 8, &ecnt), 0);
        CHECK(ecnt >= 1);

        CHECK_EQ(apfs_getxattr(ctx->vol, ctx->small_ino, "user.stream", xbuf, ctx->xa_size, 0), (ssize_t)ctx->xa_size);
        CHECK_EQ(memcmp(xbuf, ctx->xa_expected, ctx->xa_size), 0);

        char xnames[128];
        CHECK(apfs_listxattr(ctx->vol, ctx->small_ino, xnames, sizeof(xnames)) > 0);

        uint64_t cookie = 0;
        size_t total = 0;
        while (cookie != UINT64_MAX) {
            apfs_dirent ents[4];
            size_t got = 0;
            CHECK_EQ(apfs_readdir(ctx->vol, ctx->dir_ino, &cookie, ents, 4, &got), 0);
            total += got;
        }
        CHECK_EQ(total, 4u);

        apfs_statfs_info sfs;
        CHECK_EQ(apfs_statfs(ctx->vol, &sfs), 0);
        CHECK_EQ(sfs.free_blocks, 0u);
        CHECK_EQ(memcmp(sfs.uuid, ctx->uuid_expected, 16), 0);

        if ((iter & 15) == (ctx->tid & 15)) {
            (void)apfs_shrink_cache(ctx->vol, 16);
        }
    }

    free(rbuf);
    free(xbuf);
    return nullptr;
}

static void test_read_only_and_concurrent_reads(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/ro_concurrent.img", k_tmp_dir);

    int fd = open_img(path, true);
    apfs_format_options fopts = {
        .volume_size_bytes = 8ULL * 1024 * 1024,
        .volume_name = "ROBase",
        .volume_uuid = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x47, 0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x01},
        .timestamp_ns = 1710000000000000000ULL,
    };
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fd, &k_default_open, &vol), 0);

    apfs_stat st_dir, st_small, st_big, st_sparse, st_sym;
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "sub", 3, 0755, 0, 0, &st_dir), 0);
    CHECK_EQ(apfs_create(vol, st_dir.ino, "small.txt", 9, 0644, 0, 0, &st_small), 0);
    CHECK_EQ(apfs_pwrite(vol, st_small.ino, "ro-small-ok", 11, 0, nullptr), 11);

    uint8_t xa_data[8192];
    for (size_t i = 0; i < sizeof(xa_data); i++) {
        xa_data[i] = (uint8_t)((i * 19u + 7u) & 0xFFu);
    }
    CHECK_EQ(apfs_setxattr(vol, st_small.ino, "user.stream", xa_data, sizeof(xa_data), 0, 0), 0);
    CHECK_EQ(apfs_setxattr(vol, st_small.ino, "com.apple.ResourceFork", xa_data, 4096, 0, 0), 0);

    uint8_t big_data[65536];
    for (size_t i = 0; i < sizeof(big_data); i++) {
        big_data[i] = (uint8_t)((i ^ (i >> 6) ^ 0xA5u) & 0xFFu);
    }
    CHECK_EQ(apfs_create(vol, st_dir.ino, "big.bin", 7, 0755, 0, 0, &st_big), 0);
    CHECK_EQ(apfs_pwrite(vol, st_big.ino, big_data, sizeof(big_data), 0, nullptr), (ssize_t)sizeof(big_data));
    CHECK_EQ(apfs_link(vol, st_big.ino, st_dir.ino, "big_hl.bin", 10), 0);

    CHECK_EQ(apfs_create(vol, st_dir.ino, "sparse.bin", 10, 0644, 0, 0, &st_sparse), 0);
    CHECK_EQ(apfs_pwrite(vol, st_sparse.ino, "HEAD", 4, 0, nullptr), 4);
    CHECK_EQ(apfs_pwrite(vol, st_sparse.ino, "TAIL", 4, 262144, nullptr), 4);

    // Symlink passed permission bits only (no S_IFLNK) must still create a valid symlink.
    CHECK_EQ(apfs_symlink(vol, APFS_ROOT_INO, "to_big", 6, "sub/big.bin", 11, 0755, 0, 0, &st_sym), 0);
    CHECK(S_ISLNK(st_sym.mode));

    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);

    int rfd = open(path, O_RDONLY);
    CHECK(rfd >= 0);
    apfs_open_options ro_opts = {.read_only = true, .cache_slots = 64};
    CHECK_EQ(apfs_open(rfd, &ro_opts, &vol), 0);

    CHECK(!apfs_has_changes(vol));
    CHECK(!apfs_reap_pending(vol));
    CHECK_EQ(apfs_extent_pin(vol, 100, 4), 0);
    CHECK_EQ(apfs_extent_unpin(vol, 100, 4), 0);

    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "x", 1, 0644, 0, 0, nullptr), -EROFS);
    CHECK_EQ(apfs_mkdir(vol, APFS_ROOT_INO, "x", 1, 0755, 0, 0, nullptr), -EROFS);
    CHECK_EQ(apfs_mknod(vol, APFS_ROOT_INO, "x", 1, S_IFIFO | 0644, 0, 0, 0, nullptr), -EROFS);
    CHECK_EQ(apfs_symlink(vol, APFS_ROOT_INO, "x", 1, "y", 1, 0755, 0, 0, nullptr), -EROFS);
    CHECK_EQ(apfs_link(vol, st_small.ino, APFS_ROOT_INO, "x", 1), -EROFS);
    CHECK_EQ(apfs_unlink(vol, st_dir.ino, "small.txt", 9, nullptr), -EROFS);
    CHECK_EQ(apfs_rmdir(vol, APFS_ROOT_INO, "sub", 3), -EROFS);
    CHECK_EQ(apfs_rename(vol, st_dir.ino, "small.txt", 9, st_dir.ino, "x", 1, 0), -EROFS);
    CHECK_EQ(apfs_setattr(vol, st_small.ino, APFS_SETATTR_MODE, &(apfs_stat){.mode = 0600}), -EROFS);
    CHECK_EQ(apfs_pwrite(vol, st_small.ino, "x", 1, 0, nullptr), -EROFS);
    CHECK_EQ(apfs_clone(vol, st_small.ino, APFS_ROOT_INO, "x", 1,
                        &(apfs_clone_options){.uid = 0, .gid = 0, .mode = 0644}, nullptr), -EROFS);
    CHECK_EQ(apfs_setxattr(vol, st_small.ino, "user.k", "v", 1, 0, 0), -EROFS);
    CHECK_EQ(apfs_removexattr(vol, st_small.ino, "user.stream"), -EROFS);
    CHECK_EQ(apfs_reap_orphan(vol, st_small.ino), -EROFS);
    CHECK_EQ(apfs_reap_step(vol), -EROFS);
    CHECK_EQ(apfs_commit(vol, false), -EROFS);

    enum { NTHREADS = 8 };
    pthread_t threads[NTHREADS];
    ro_reader_ctx ctxs[NTHREADS];
    for (int t = 0; t < NTHREADS; t++) {
        ctxs[t] = (ro_reader_ctx){
            .vol = vol,
            .dir_ino = st_dir.ino,
            .small_ino = st_small.ino,
            .big_ino = st_big.ino,
            .sparse_ino = st_sparse.ino,
            .sym_ino = st_sym.ino,
            .big_expected = big_data,
            .big_size = sizeof(big_data),
            .xa_expected = xa_data,
            .xa_size = sizeof(xa_data),
            .tid = t,
        };
        memcpy(ctxs[t].uuid_expected, fopts.volume_uuid, 16);
        CHECK_EQ(pthread_create(&threads[t], nullptr, ro_reader_thread, &ctxs[t]), 0);
    }
    for (int t = 0; t < NTHREADS; t++) {
        CHECK_EQ(pthread_join(threads[t], nullptr), 0);
    }

    CHECK_EQ(apfs_close(vol), 0);
    close(rfd);
    unlink(path);
    printf("[PASS] test_read_only_and_concurrent_reads (8 threads, EROFS on all mutators)\n");
}

static void test_ondemand_grow_and_cow_invariants(void) {
    char path[256], crash_path[256];
    snprintf(path, sizeof(path), "%s/grow.img", k_tmp_dir);
    snprintf(crash_path, sizeof(crash_path), "%s/grow_crash.img", k_tmp_dir);
    unlink(path);
    unlink(crash_path);

    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 4ULL * 1024 * 1024, .volume_name = "GrowVol"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_open_options oopts = {
        .max_size_bytes = 256ULL * 1024 * 1024,
        .cache_slots = 512,
    };
    apfs_volume *vol = nullptr;
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    uint8_t anchor_orig[32768];
    uint8_t anchor_new[32768];
    memset(anchor_orig, 0x33, sizeof(anchor_orig));
    memset(anchor_new, 0x77, sizeof(anchor_new));

    apfs_stat st_anchor;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "anchor.bin", 10, 0644, 0, 0, &st_anchor), 0);
    CHECK_EQ(apfs_pwrite(vol, st_anchor.ino, anchor_orig, sizeof(anchor_orig), 0, nullptr), (ssize_t)sizeof(anchor_orig));
    CHECK_EQ(apfs_commit(vol, true), 0);

    // Overwrite committed anchor.bin and write 4.5 MiB to trigger on-demand grow across chunk boundary.
    CHECK_EQ(apfs_pwrite(vol, st_anchor.ino, anchor_new, sizeof(anchor_new), 0, nullptr), (ssize_t)sizeof(anchor_new));
    uint8_t chunk[512 * 1024];
    for (int i = 0; i < 9; i++) {
        char nm[32];
        int nlen = snprintf(nm, sizeof(nm), "grow_%d.bin", i);
        apfs_stat fst;
        CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, nm, (size_t)nlen, 0644, 0, 0, &fst), 0);
        memset(chunk, (uint8_t)(0x40 + i), sizeof(chunk));
        CHECK_EQ(apfs_pwrite(vol, fst.ino, chunk, sizeof(chunk), 0, nullptr), (ssize_t)sizeof(chunk));
    }

    // Before commit, raw image snapshot must still see original committed anchor.bin and pass fsck.
    CHECK_EQ(clonefile(path, crash_path, 0), 0);
    {
        int cfd = open(crash_path, O_RDONLY);
        CHECK(cfd >= 0);
        apfs_volume *cvol = nullptr;
        CHECK_EQ(apfs_open(cfd, &(apfs_open_options){.read_only = true, .cache_slots = 128}, &cvol), 0);
        uint8_t chk[32768];
        CHECK_EQ(apfs_pread(cvol, st_anchor.ino, chk, sizeof(chk), 0), (ssize_t)sizeof(chk));
        CHECK_EQ(memcmp(chk, anchor_orig, sizeof(chk)), 0);
        CHECK_EQ(apfs_lookup(cvol, APFS_ROOT_INO, "grow_8.bin", 10, nullptr, nullptr), -ENOENT);
        CHECK_EQ(apfs_close(cvol), 0);
        close(cfd);
        run_fsck(crash_path);
        unlink(crash_path);
    }

    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);

    int rfd = open(path, O_RDONLY);
    CHECK(rfd >= 0);
    CHECK_EQ(apfs_open(rfd, &(apfs_open_options){.read_only = true, .cache_slots = 256}, &vol), 0);
    uint8_t chk[32768];
    CHECK_EQ(apfs_pread(vol, st_anchor.ino, chk, sizeof(chk), 0), (ssize_t)sizeof(chk));
    CHECK_EQ(memcmp(chk, anchor_new, sizeof(chk)), 0);
    apfs_ino_t g8 = 0;
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "grow_8.bin", 10, &g8, nullptr), 0);
    CHECK_EQ(apfs_pread(vol, g8, chunk, sizeof(chunk), 0), (ssize_t)sizeof(chunk));
    CHECK_EQ(chunk[0], 0x48);
    CHECK_EQ(chunk[sizeof(chunk) - 1], 0x48);
    CHECK_EQ(apfs_close(vol), 0);
    close(rfd);
    unlink(path);
    printf("[PASS] test_ondemand_grow_and_cow_invariants (4 MiB -> grown multi-chunk + pre-commit CoW + fsck)\n");
}

static void test_ephemeral_corruption_rollback(void) {
    char path[256];
    snprintf(path, sizeof(path), "%s/eph_crash.img", k_tmp_dir);

    int fd = open_img(path, true);
    apfs_format_options fopts = {.volume_size_bytes = 8ULL * 1024 * 1024, .volume_name = "EphCrash"};
    CHECK_EQ(apfs_format(fd, &fopts), 0);

    apfs_volume *vol = nullptr;
    apfs_open_options oopts = {.hooks = {.on_commit = note_commit}};
    CHECK_EQ(apfs_open(fd, &oopts, &vol), 0);

    apfs_stat s1, s2;
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "v1.txt", 6, 0644, 0, 0, &s1), 0);
    CHECK_EQ(apfs_pwrite(vol, s1.ino, "version-1", 9, 0, nullptr), 9);
    CHECK_EQ(apfs_commit(vol, true), 0);
    apfs_xid_t good_xid = g_committed_xid;

    CHECK_EQ(apfs_pwrite(vol, s1.ino, "version-2", 9, 0, nullptr), 9);
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "v2.txt", 6, 0644, 0, 0, &s2), 0);
    CHECK_EQ(apfs_pwrite(vol, s2.ino, "new-file", 8, 0, nullptr), 8);
    CHECK_EQ(apfs_commit(vol, false), 0);
    apfs_xid_t bad_xid = g_committed_xid;
    CHECK_EQ(bad_xid, good_xid + 1);

    // Abandon an uncommitted change on top and corrupt xp_data blocks belonging to bad_xid.
    CHECK_EQ(apfs_create(vol, APFS_ROOT_INO, "uncommitted.txt", 15, 0644, 0, 0, nullptr), 0);
    apfs_abandon(vol);

    uint8_t blk[4096];
    CHECK_EQ(pread(fd, blk, 4096, 0), 4096);
    uint32_t data_blocks = 0;
    int64_t data_base = 0;
    memcpy(&data_blocks, blk + 108, 4);
    memcpy(&data_base, blk + 120, 8);
    bool corrupted = false;
    for (uint32_t i = 0; i < data_blocks; i++) {
        off_t off = (off_t)((uint64_t)data_base + i) * 4096;
        CHECK_EQ(pread(fd, blk, 4096, off), 4096);
        uint64_t xid = 0;
        memcpy(&xid, blk + 16, 8);
        if (xid == bad_xid) {
            blk[64] ^= 0xFFu;
            CHECK_EQ(pwrite(fd, blk, 4096, off), 4096);
            corrupted = true;
        }
    }
    CHECK(corrupted);

    CHECK_EQ(apfs_open(fd, &k_default_open, &vol), 0);
    char rbuf[32] = {0};
    CHECK_EQ(apfs_pread(vol, s1.ino, rbuf, sizeof(rbuf), 0), 9);
    CHECK_EQ(memcmp(rbuf, "version-1", 9), 0);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "v2.txt", 6, nullptr, nullptr), -ENOENT);
    CHECK_EQ(apfs_lookup(vol, APFS_ROOT_INO, "uncommitted.txt", 15, nullptr, nullptr), -ENOENT);
    CHECK_EQ(apfs_close(vol), 0);
    close(fd);
    run_fsck(path);
    unlink(path);
    printf("[PASS] test_ephemeral_corruption_rollback (rolled back bad xp_data xid %llu -> %llu)\n",
           (unsigned long long)bad_xid, (unsigned long long)good_xid);
}

int main(void) {
    mkdir("/Volumes/Solidigm/tmp", 0755);
    mkdir(k_tmp_dir, 0755);
    test_format_and_sparse();
    test_deterministic_format_and_reformat();
    test_posix_ops();
    test_hardlinks_xattrs_sparse_clone();
    test_orphans_and_extent_pin();
    test_unicode_names();
    test_stat_flags_and_hash();
    test_read_only_and_concurrent_reads();
    test_ondemand_grow_and_cow_invariants();
    test_ephemeral_corruption_rollback();
    test_5000_files_stress_and_benchmark();
    test_mass_delete_and_sparse_reclaim();
    test_large_data_writeback_and_cow();
    test_torn_write_crash_recovery();
    test_macos_bidirectional_interop();
    char cleanup[256];
    snprintf(cleanup, sizeof(cleanup), "rm -rf '%s'", k_tmp_dir);
    (void)system(cleanup);
    printf("ALL APFS TESTS PASSED!\n");
    return 0;
}
