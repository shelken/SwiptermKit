#pragma once

#include "shared/namespace.h"

#include <xpc/xpc.h>

xpc_object_t xpc_create_from_plist(const void *bytes, size_t length) XPC_RETURNS_RETAINED;

// Fails with EFTYPE when the content is not a dictionary.
xpc_object_t darwin_plist_load(const darwin_node *node);
