#pragma once

#include "LibSwiptermDarwin.h"
#include "shared/mounts.h"
#include "shared/registry.h"

struct swipterm_darwin_container {
    const char *run_path;
    const char *system_path;
    const char *runner_path;
    darwin_registry *registry;
    darwin_vfs vfs;
    struct darwin_directory *directory;
    pthread_mutex_t directory_lock;
    struct darwin_services *services;
    struct darwin_usb *usb;
    struct darwin_data *data;
    struct darwin_data *system;
    pthread_mutex_t suspend_lock;
    bool suspended;
    _Atomic bool data_failed;
    swipterm_darwin_callbacks callbacks;
    // NULL when the runner runs the processes.
    const struct darwin_backend *backend;
    void *backend_context;
    int run_lock;
};
