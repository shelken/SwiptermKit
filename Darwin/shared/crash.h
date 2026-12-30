#pragma once

#include <stdint.h>
#include <uuid/uuid.h>

// What a program that crashed sends with IPC_CRASH: this, then its threads, images and messages. All strings are UTF-8
// and end with a zero.
typedef struct {
    int32_t signal;
    // Whether an instruction caused the signal, and not a process that sent it.
    uint32_t fault;
    uint64_t address;
    uint64_t syndrome;
    int32_t parent;
    uint32_t thread_count;
    uint32_t image_count;
    uint32_t message_count;
    uint64_t cache_base;
    uint64_t cache_size;
    uuid_t cache;
} crash_header;

// Followed by its frames.
typedef struct {
    uint64_t id;
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t crashed;
    uint32_t frame_count;
    char name[64];
} crash_thread;

// Followed by the name of the symbol, or an empty string.
typedef struct {
    uint64_t address;
    uint64_t symbol;
} crash_frame;

// One that contains a frame, followed by its path.
typedef struct {
    uint64_t base;
    uint64_t size;
    uuid_t uuid;
    int32_t subtype;
} crash_image;

// A message is the path of an image and what it has to say about the crash.
