/*
 * PC port: running ffmpeg and ffprobe (pc_proc.c), on Linux and Windows.
 */
#ifndef PC_PROC_H
#define PC_PROC_H

#include <stddef.h>
#include <sys/types.h>

/* A pipe whose ends no child inherits unless pc_proc_start hands them on. */
int pc_proc_pipe(int p[2]);

/* Starts argv[0] (searched in PATH; on Windows first in the program's folder).
 * The child's descriptors 0..n-1 are fds[0..n-1]; -1 is the null device.
 * Standard error stays ours. Returns a process for the calls below, or -1.
 * fds remain open here: the caller closes its copies. */
pid_t pc_proc_start(char *const argv[], const int *fds, int n);
void pc_proc_kill(pid_t pid);
/* Waits for the end; returns the exit status, or -1 (killed, or not started). */
int pc_proc_wait(pid_t pid);

/* Puts bytes where a child can seek in them. *fd (-1 if unused) has to become
 * the child's descriptor 3; path is the file name to give it. pc_proc_temp_end
 * cleans up once the child is gone. */
int pc_proc_temp(const void *data, size_t size, int *fd, char *path, size_t pathsize);
void pc_proc_temp_end(const char *path);

#endif
