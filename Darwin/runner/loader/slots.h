#pragma once

#include "shared/common.h"

typedef struct {
    uintptr_t function;
    uintptr_t replacement;
} darwin_slot_change;

// Lets the libraries of the shared cache call the replacements of functions, now and when more of them load.
void darwin_slots_change(const darwin_slot_change *changes, size_t count);
