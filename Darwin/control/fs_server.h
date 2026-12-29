#pragma once

#include "control/fs_volume.h"
#include "darwin_broker.h"

// Serves a volume to the programs of a container.
typedef struct darwin_fs_server darwin_fs_server;

typedef struct {
    // That of the container.
    const char *run_path;
    bool read_only;
    // Whether the programs are workers, which darwin_fs_server_attach_worker connects, and not processes of the runner,
    // which connect to a socket below `run_path`.
    bool workers;
    // As in darwin_fs_volume_events.
    void (*failed)(void *context, int error);
    void *context;
} darwin_fs_server_options;

// Takes over `fd`, even when it fails. Returns a negative error code.
int darwin_fs_server_create(const darwin_fs_server_options *options, int fd, darwin_fs_server **out);
// Returns a negative error code when changes are lost.
int darwin_fs_server_destroy(darwin_fs_server *server);
darwin_fs_volume *darwin_fs_server_volume(const darwin_fs_server *server);

// Adds an open file with the descriptor `fd`, or for -1 the working directory, to what the program that receives
// `transfer` starts with.
int darwin_fs_server_hand_over(darwin_fs_server *server, apfs_ino_t ino, int flags, int fd, fs_transfer_ref *transfer);
// Returns what follows in the transfer, on another volume.
fs_transfer_ref darwin_fs_server_abort_transfer(darwin_fs_server *server, fs_transfer_ref transfer);

// Returns a negative error code.
int darwin_fs_server_attach_worker(darwin_fs_server *server, uint64_t worker_id, darwin_fs_attachment *out);
void darwin_fs_server_worker_ended(darwin_fs_server *server, uint64_t worker_id);

// A program that has a file in the directory open or mapped, or works in it, or 0. `directory` is a path in the volume
// without a slash at the start.
pid_t darwin_fs_server_user_of(darwin_fs_server *server, const char *directory);
