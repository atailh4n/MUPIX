#ifndef KERNEL_CONFIG_H
#define KERNEL_CONFIG_H

#ifndef CONFIG_KMSG
#define CONFIG_KMSG 1
#endif

/*
 * Exec tracing: when 1, a failed execve() prints the path (or the ELF
 * error) on the console.  Off by default: the shell already reports
 * "command not found" and the kernel line would interleave with its
 * prompt.  Enable for debugging a loader problem.
 */
#ifndef CONFIG_EXEC_TRACE
#define CONFIG_EXEC_TRACE 0
#endif

/*
 * Exit tracing: when 1, every process exit prints its status.  Off by
 * default because every external command is a fork+exec+exit; only the
 * init process's exit is always reported (see sys_exit).
 */
#ifndef CONFIG_EXIT_TRACE
#define CONFIG_EXIT_TRACE 0
#endif

#endif
