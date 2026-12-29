#pragma once

#include <dispatch/dispatch.h>
#include <stdint.h>

void darwin_host_file_source(dispatch_source_type_t type, uintptr_t handle);
