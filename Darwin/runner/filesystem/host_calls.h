#define DARWIN_HOST_CALLS 1024

#ifndef __ASSEMBLER__
#pragma once

// Lets the host libraries that the program uses reach the files of images, which the kernel does not have.
void darwin_host_calls_install(void);
#endif
