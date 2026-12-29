#pragma once

#include "shared/common.h"

int darwin_fd_private(int fd);
bool darwin_fd_visible(int fd);
// Hands a descriptor that the host just returned to the program, which can give it another number.
int darwin_fd_created(int fd);
