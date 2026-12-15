/*
 * PC port, Windows only: what pc/include/win32 declares, the PS2 address
 * windows, and start-up (runs before every other constructor).
 *
 * PS2 memory. The game uses fixed addresses: EE RAM from 0x00100000, the
 * hardware registers at 0x10000000-0x12002000 and the scratchpad at
 * 0x70000000. On Windows no code of ours runs before the loader has placed
 * the DLLs, heaps and stacks, so asking for those ranges at start-up would be
 * a lottery. The first two are therefore sections of the program itself, which
 * is loaded at 0x000F0000 without relocations (pc/tools/win32_ld.py): the
 * loader reserves them first, or does not start the program. The scratchpad is
 * 2 GB further up, where system DLLs may sit. If it is taken, the program
 * starts itself again, suspended, and reserves the page in the new process
 * before anything is loaded there.
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#include <malloc.h>

#include "pc_platform.h"
#include "ucontext.h"
#include "fnmatch.h"
#include "sys/mman.h"

#undef mkdir
#undef rename

#define SCRATCHPAD 0x70000000u
#define SCRATCHPAD_SIZE 0x10000u        /* the PS2 has 16 KB; Windows hands out 64 KB steps */
#define RESTARTED "XENO_PC_WIN_RESTARTED"

/* NVIDIA Optimus / AMD PowerXpress: use the fast GPU */
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

static void fail(const char *text)
{
    fprintf(stderr, "[pc] %s\n", text);
    if (!getenv("XENO_PC_HEADLESS"))
        MessageBoxA(NULL, text, "Xenosaga Episode I", MB_ICONERROR | MB_OK);
    ExitProcess(3);
}

static int reserve_scratchpad(HANDLE process)
{
    void *want = (void *)(uintptr_t)SCRATCHPAD;

    return VirtualAllocEx(process, want, SCRATCHPAD_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) == want;
}

static void restart_with_scratchpad(void)
{
    static char exe[32768], cmd[32768];
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    DWORD code = 3;

    if (getenv(RESTARTED))
        fail("The PS2 scratchpad address 0x70000000 is not free in this process.");
    SetEnvironmentVariableA(RESTARTED, "1");
    GetModuleFileNameA(NULL, exe, sizeof(exe));
    snprintf(cmd, sizeof(cmd), "%s", GetCommandLineA());
    memset(&si, 0, sizeof(si));
    GetStartupInfoA(&si);               /* same standard handles and window state */
    si.lpReserved2 = NULL;
    si.cbReserved2 = 0;
    if (!CreateProcessA(exe, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi))
        fail("Cannot start the game again to place the PS2 scratchpad.");
    if (!reserve_scratchpad(pi.hProcess)) {
        TerminateProcess(pi.hProcess, 3);
        fail("The PS2 scratchpad address 0x70000000 cannot be reserved.");
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &code);
    ExitProcess(code);
}

/* The PS2 has no memory protection and the game writes into some of its const
 * data (see pc_core.c): make every section of the program but the code, and
 * the gaps between the PS2 windows, writable. */
static void unprotect_sections(void)
{
    char *base = (char *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(nt);
    DWORD old;
    int i;

    for (i = 0; i < nt->FileHeader.NumberOfSections; i++, s++)
        if ((s->Characteristics & IMAGE_SCN_MEM_READ) && !(s->Characteristics & IMAGE_SCN_MEM_EXECUTE) &&
            !(s->Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_DISCARDABLE)) &&
            !VirtualProtect(base + s->VirtualAddress, s->Misc.VirtualSize, PAGE_READWRITE, &old))
            fprintf(stderr, "[pc] could not make section %.8s writable\n", (const char *)s->Name);
}

/* The sources split paths at '/', which Windows takes as well. */
static void normalize_paths(void)
{
    char *env = GetEnvironmentStringsA(), *e;

    for (e = env; *e; e += strlen(e) + 1) {
        char *copy, *p;

        if (strncmp(e, "XENO_", 5) != 0 || !strchr(e, '\\') || !(copy = strdup(e)))
            continue;
        for (p = strchr(copy, '='); p && *p; p++)
            if (*p == '\\')
                *p = '/';
        _putenv(copy);
        free(copy);
    }
    FreeEnvironmentStringsA(env);
}

__attribute__((constructor(101))) static void pc_win_init(void)
{
    MEMORY_BASIC_INFORMATION mi;
    const uintptr_t probe[] = { 0x00100000u, 0x01FFF000u, 0x10000000u, 0x11000000u, 0x12000000u };
    unsigned int i;

    _set_fmode(_O_BINARY);
    _setmode(1, _O_BINARY);
    _setmode(2, _O_BINARY);
    for (i = 0; i < sizeof(probe) / sizeof(probe[0]); i++)
        if (!VirtualQuery((void *)probe[i], &mi, sizeof(mi)) || mi.AllocationBase != (void *)GetModuleHandleA(NULL) ||
            mi.State != MEM_COMMIT)
            fail("The PS2 memory is not where it belongs in this program (bad build).");
    if (!VirtualQuery((void *)(uintptr_t)SCRATCHPAD, &mi, sizeof(mi)))
        fail("Cannot query the PS2 scratchpad address.");
    if (!(getenv(RESTARTED) && mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE) &&
        !reserve_scratchpad(GetCurrentProcess()))
        restart_with_scratchpad();
    SetEnvironmentVariableA(RESTARTED, NULL);
    unprotect_sections();
    normalize_paths();
    timeBeginPeriod(1);
    if (!getenv("XDG_DATA_HOME")) {     /* saves without a launcher: next to the program */
        static char dir[MAX_PATH + 32];
        char *p;

        strcpy(dir, "XDG_DATA_HOME=");
        GetModuleFileNameA(NULL, dir + 14, MAX_PATH);
        for (p = dir; *p; p++)
            if (*p == '\\')
                *p = '/';
        if ((p = strrchr(dir, '/')) != NULL)
            strcpy(p, "/user");
        _putenv(dir);
    }
}

/* ---- files ---- */

ssize_t pc_win_pread(int fd, void *buf, size_t n, int64_t off)
{
    OVERLAPPED o;
    DWORD got = 0;

    memset(&o, 0, sizeof(o));
    o.Offset = (DWORD)off;
    o.OffsetHigh = (DWORD)(off >> 32);
    if (!ReadFile((HANDLE)_get_osfhandle(fd), buf, (DWORD)n, &got, &o))
        return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
    return (ssize_t)got;
}

int pc_win_rename(const char *from, const char *to)
{
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

int pc_win_mprotect(void *p, size_t n, int prot)
{
    DWORD old;

    (void)prot;
    return VirtualProtect(p, n, PAGE_READWRITE, &old) ? 0 : -1;
}

/* ---- time ---- */

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif

static void sleep_100ns(int64_t ticks)
{
    static __thread HANDLE timer;
    static __thread int tried;
    LARGE_INTEGER due;

    if (ticks <= 0) {
        Sleep(0);
        return;
    }
    if (!tried) {
        tried = 1;
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer)                     /* before Windows 10 1803 */
            timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    }
    due.QuadPart = -ticks;
    if (timer && SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
        WaitForSingleObject(timer, INFINITE);
    else
        Sleep((DWORD)((ticks + 9999) / 10000));
}

int pc_win_nanosleep(const struct timespec *t, struct timespec *rest)
{
    sleep_100ns((int64_t)t->tv_sec * 10000000 + (t->tv_nsec + 99) / 100);
    if (rest)
        rest->tv_sec = rest->tv_nsec = 0;
    return 0;
}

int pc_win_usleep(unsigned int us)
{
    sleep_100ns((int64_t)us * 10);
    return 0;
}

void pc_win_pause(void)
{
    Sleep(INFINITE);
}

struct tm *pc_win_localtime_r(const time_t *t, struct tm *out)
{
    return localtime_s(out, t) == 0 ? out : NULL;
}

struct tm *pc_win_gmtime_r(const time_t *t, struct tm *out)
{
    return gmtime_s(out, t) == 0 ? out : NULL;
}

/* ---- threads ---- */

void pc_win_wait_on(volatile unsigned int *addr, unsigned int val)
{
    WaitOnAddress(addr, &val, sizeof(val), INFINITE);
}

void pc_win_wake_all(volatile unsigned int *addr)
{
    WakeByAddressAll((void *)addr);
}

int pc_win_cpus(void)
{
    DWORD_PTR mine = 0, all = 0;

    GetProcessAffinityMask(GetCurrentProcess(), &mine, &all);
    return mine ? __builtin_popcountl(mine) : 1;
}

/* ---- odds and ends ---- */

int fnmatch(const char *pattern, const char *name, int flags)
{
    for (; *pattern; pattern++, name++) {
        if (*pattern == '*') {
            while (*pattern == '*')
                pattern++;
            for (;; name++) {
                if (fnmatch(pattern, name, flags) == 0)
                    return 0;
                if (!*name)
                    return FNM_NOMATCH;
            }
        }
        if (!*name || (*pattern != '?' && *pattern != *name))
            return FNM_NOMATCH;
    }
    return *name ? FNM_NOMATCH : 0;
}

char *pc_win_strcasestr(const char *s, const char *find)
{
    size_t n = strlen(find);

    for (; *s; s++)
        if (_strnicmp(s, find, n) == 0)
            return (char *)s;
    return n ? NULL : (char *)s;
}

/* called by the game */
void bcopy(const void *from, void *to, size_t n)
{
    memmove(to, from, n);
}

void pc_win_audio_thread(void)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
}

int pc_win_memalign(void **out, size_t align, size_t size)
{
    *out = _aligned_malloc(size, align);
    return *out ? 0 : 12;
}

/* ---- ucontext on fibers ---- */

PC_HOST_CALLED static void CALLBACK fiber_main(void *arg)
{
    ucontext_t *c = arg;

    __builtin_ia32_ldmxcsr(c->mxcsr);
    c->entry();
    for (;;)                            /* uc_link is not supported: entries do not return */
        Sleep(INFINITE);
}

int getcontext(ucontext_t *c)
{
    pc_win_freecontext(c);
    memset(c, 0, sizeof(*c));
    c->mxcsr = __builtin_ia32_stmxcsr();
    return 0;
}

void makecontext(ucontext_t *c, void (*entry)(void), int argc)
{
    (void)argc;
    c->entry = entry;
    c->fiber = CreateFiberEx(c->uc_stack.ss_size, c->uc_stack.ss_size, FIBER_FLAG_FLOAT_SWITCH, fiber_main, c);
    c->own = 1;
    if (!c->fiber)
        fail("Out of memory for the game's threads.");
}

void pc_win_freecontext(ucontext_t *c)
{
    if (c->own && c->fiber)
        DeleteFiber(c->fiber);
    c->fiber = NULL;
    c->own = 0;
}

int swapcontext(ucontext_t *from, ucontext_t *to)
{
    if (!from->fiber)
        from->fiber = IsThreadAFiber() ? GetCurrentFiber() : ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
    SwitchToFiber(to->fiber);
    return 0;
}

/* The fields of a suspended i386 fiber: the stack base at 4 and its CONTEXT at
 * 0x14 (winnt.h's NT_TIB users know the first; ESP is found by the debug dump
 * only, and checked against the stack's range). */
int pc_win_contextstack(const ucontext_t *c, unsigned int *sp, unsigned int *hi)
{
    const uint32_t *f = c->fiber;

    if (!f)
        return 0;
    *hi = f[1];
    *sp = ((const CONTEXT *)(f + 5))->Esp;
    return *sp < *hi && *hi - *sp <= c->uc_stack.ss_size;
}
#endif /* _WIN32 */
