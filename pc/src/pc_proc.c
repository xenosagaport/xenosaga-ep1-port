/*
 * PC port: running ffmpeg and ffprobe, on Linux and Windows (pc_proc.h).
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "pc_proc.h"

#define MAX_FDS 4

#ifndef _WIN32
#include <sys/mman.h>
#include <sys/wait.h>

int pc_proc_pipe(int p[2])
{
    return pipe2(p, O_CLOEXEC);
}

pid_t pc_proc_start(char *const argv[], const int *fds, int n)
{
    pid_t pid = fork();

    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR), tmp[MAX_FDS], i;

        /* above the target numbers first, so that no dup2 hits a source */
        for (i = 0; i < n && i < MAX_FDS; i++)
            tmp[i] = fcntl(fds[i] >= 0 ? fds[i] : nul, F_DUPFD, 16);
        for (i = 0; i < n && i < MAX_FDS; i++)
            if (i != 2)
                dup2(tmp[i], i);
        for (i = n < 3 ? 3 : n; i < 256; i++)
            close(i);
        execvp(argv[0], argv);
        _exit(127);
    }
    return pid;
}

void pc_proc_kill(pid_t pid)
{
    if (pid > 0)
        kill(pid, SIGKILL);
}

int pc_proc_wait(pid_t pid)
{
    int status;

    if (pid <= 0)
        return -1;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int pc_proc_temp(const void *data, size_t size, int *fd, char *path, size_t pathsize)
{
    size_t off = 0;

    *fd = memfd_create("xenosaga", MFD_CLOEXEC);
    if (*fd < 0)
        return -1;
    while (off < size) {
        ssize_t r = write(*fd, (const char *)data + off, size - off);

        if (r <= 0) {
            close(*fd);
            *fd = -1;
            return -1;
        }
        off += (size_t)r;
    }
    snprintf(path, pathsize, "/dev/fd/3");
    return 0;
}

void pc_proc_temp_end(const char *path)
{
    (void)path;
}

#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int pc_proc_pipe(int p[2])
{
    return _pipe(p, 1 << 20, _O_BINARY | _O_NOINHERIT);
}

/* One argument in the quoting CommandLineToArgvW and the C runtime undo. */
static size_t quote(char *out, size_t at, size_t size, const char *arg)
{
    size_t bs = 0;
    const char *s;

#define PUT(c) do { if (at + 1 < size) out[at] = (c); at++; } while (0)
    if (at)
        PUT(' ');
    PUT('"');
    for (s = arg; *s; s++) {
        if (*s == '\\') {
            bs++;
            continue;
        }
        if (*s == '"')
            bs = bs * 2 + 1;
        for (; bs; bs--)
            PUT('\\');
        PUT(*s);
    }
    for (bs *= 2; bs; bs--)
        PUT('\\');
    PUT('"');
#undef PUT
    return at;
}

/* The program's file: CreateProcess's own search, to learn its word size. */
static int is_64bit(const char *name)
{
    char path[MAX_PATH];
    DWORD type = 0;

    if (!SearchPathA(NULL, name, ".exe", sizeof(path), path, NULL))
        return 1;
    return !GetBinaryTypeA(path, &type) || type == SCS_64BIT_BINARY;
}

pid_t pc_proc_start(char *const argv[], const int *fds, int n)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE h[MAX_FDS], list[MAX_FDS + 1], err, nul;
    STARTUPINFOEXA si;
    PROCESS_INFORMATION pi;
    /* the C runtime's descriptor table in lpReserved2: count, a flag byte and
     * a handle (of the child's word size) per descriptor */
    unsigned char crt[4 + MAX_FDS * 9];
    char cmd[8192];
    size_t at = 0;
    SIZE_T attr = 0;
    int i, k, nlist = 0, hsize, ok = 0;

    if (n > MAX_FDS)
        return -1;
    for (i = 0; argv[i]; i++)
        at = quote(cmd, at, sizeof(cmd), argv[i]);
    if (at + 1 >= sizeof(cmd))
        return -1;
    cmd[at] = 0;

    nul = CreateFileA("NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                      OPEN_EXISTING, 0, NULL);
    err = GetStdHandle(STD_ERROR_HANDLE);
    if (!DuplicateHandle(GetCurrentProcess(), err, GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS))
        err = NULL;
    for (i = 0; i < MAX_FDS; i++) {
        h[i] = NULL;
        if (i == 2)
            h[i] = err ? err : nul;
        else if (i >= n)
            h[i] = i < 2 ? nul : NULL;
        else if (fds[i] < 0)
            h[i] = nul;
        else if (!DuplicateHandle(GetCurrentProcess(), (HANDLE)_get_osfhandle(fds[i]), GetCurrentProcess(), &h[i],
                                  0, TRUE, DUPLICATE_SAME_ACCESS))
            h[i] = NULL;
        for (k = 0; k < nlist && list[k] != h[i]; k++)
            ;
        if (h[i] && k == nlist)
            list[nlist++] = h[i];
    }
    if (nul != INVALID_HANDLE_VALUE) {
        for (k = 0; k < nlist && list[k] != nul; k++)
            ;
        if (k == nlist)
            list[nlist++] = nul;            /* closed below with the others */
    }

    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
    si.StartupInfo.hStdInput = h[0];
    si.StartupInfo.hStdOutput = h[1];
    si.StartupInfo.hStdError = h[2];
    if (n > 3 && h[3]) {
        hsize = is_64bit(argv[0]) ? 8 : 4;
        memset(crt, 0, sizeof(crt));
        crt[0] = MAX_FDS;
        for (i = 0; i < MAX_FDS; i++) {
            uint64_t v = (uint32_t)(uintptr_t)h[i];

            crt[4 + i] = 0x01 | (GetFileType(h[i]) == FILE_TYPE_PIPE ? 0x08 : 0x40);     /* FOPEN, FPIPE or FDEV */
            memcpy(crt + 4 + MAX_FDS + i * hsize, &v, hsize);
        }
        si.StartupInfo.lpReserved2 = crt;
        si.StartupInfo.cbReserved2 = (WORD)(4 + MAX_FDS * (1 + hsize));
    }
    /* hand on exactly these handles, not whatever else is inheritable */
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr);
    si.lpAttributeList = malloc(attr);
    memset(&pi, 0, sizeof(pi));
    if (si.lpAttributeList && InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &attr)) {
        if (UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                      nlist * sizeof(HANDLE), NULL, NULL))
            ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL,
                                NULL, &si.StartupInfo, &pi);
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    free(si.lpAttributeList);
    for (i = 0; i < nlist; i++)
        CloseHandle(list[i]);
    if (!ok)
        return -1;
    CloseHandle(pi.hThread);
    return (pid_t)(intptr_t)pi.hProcess;
}

void pc_proc_kill(pid_t pid)
{
    if (pid > 0)
        TerminateProcess((HANDLE)(intptr_t)pid, 1);
}

int pc_proc_wait(pid_t pid)
{
    DWORD code = (DWORD)-1;

    if (pid <= 0)
        return -1;
    WaitForSingleObject((HANDLE)(intptr_t)pid, INFINITE);
    GetExitCodeProcess((HANDLE)(intptr_t)pid, &code);
    CloseHandle((HANDLE)(intptr_t)pid);
    return (int)code;
}

int pc_proc_temp(const void *data, size_t size, int *fd, char *path, size_t pathsize)
{
    char dir[MAX_PATH], name[MAX_PATH];
    HANDLE f;
    DWORD got = 0;

    *fd = -1;
    if (!GetTempPathA(sizeof(dir), dir) || !GetTempFileNameA(dir, "xen", 0, name) || strlen(name) >= pathsize)
        return -1;
    f = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (f == INVALID_HANDLE_VALUE || !WriteFile(f, data, (DWORD)size, &got, NULL) || got != size) {
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        DeleteFileA(name);
        return -1;
    }
    CloseHandle(f);
    strcpy(path, name);
    return 0;
}

void pc_proc_temp_end(const char *path)
{
    if (path && *path)
        DeleteFileA(path);
}
#endif
