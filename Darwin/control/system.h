#pragma once

#include "shared/common.h"

struct darwin_data;

enum { DARWIN_SYSTEM_DIGEST_SIZE = 65 };

int darwin_system_mount(darwin_container *container, char **error_message);
int darwin_system_digest_of(const struct darwin_data *system, char digest[static DARWIN_SYSTEM_DIGEST_SIZE]);
int darwin_system_digest(const darwin_container *container, char digest[static DARWIN_SYSTEM_DIGEST_SIZE]);
const char *darwin_system_version_plist(const char *digest, bool compat);
