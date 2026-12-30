#pragma once

#include "shared/program.h"

#include <signal.h>
#include <sys/ucontext.h>

int darwin_memory_init(void);
int darwin_fork_init(void);
int darwin_signal_init(void);
bool darwin_instructions_missing(void);
bool darwin_instruction_emulate(ucontext_t *context);
// Reports a crash of the program to the host, unless the signal is of another kind.
void darwin_crash_report(int signal, const siginfo_t *info, const ucontext_t *context);
// Whether the program did not turn the reports off with swipterm_crash_reporting.
bool darwin_crash_reporting(void);
int darwin_process_prepare(darwin_program *program);
int darwin_process_apply(const darwin_program_attributes *attributes);

int shim_kill(pid_t pid, int signal);
pid_t shim_waitpid(pid_t pid, int *status, int options);
