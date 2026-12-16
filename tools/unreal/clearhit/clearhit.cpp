// Target for clearhit.py. usage: clearhit.exe <ms between passes, 0 = tight loop> <idle threads> <busy threads> [ms a new thread takes to start] [spin|sleep|burn|core|late|never]
// burn: the busy threads never sleep, so a new thread gets little time. core: the whole program on one core, the logged thread first
// late, never: a debugger's break-in thread reaches its int3 only after <ms a new thread takes to start>, or ends without it.
// One thread runs the two logged lines. Its counter is only in memory, so the registers are the same at every pass.
#include <windows.h>
#include <stdlib.h>
#include <string.h>

volatile long g_pass = 0;
volatile long g_x = 0;
int g_period = 16;
int g_start_ms = 0;
bool g_spin = true;
bool g_burn = false;
volatile long g_started = 0;

// Every new thread runs this before its own code, as it runs the thread start of every DLL. An editor has hundreds of them, so the
// thread a debugger breaks in with takes tens of milliseconds to reach its int3.
static void NTAPI ThreadStart(void *, DWORD reason, void *)
{
    if (reason != DLL_THREAD_ATTACH || !g_start_ms)
        return;
    InterlockedIncrement(&g_started);
    const ULONGLONG end = GetTickCount64() + g_start_ms;
    while (GetTickCount64() < end)
        if (!g_spin)
            Sleep(1);
}
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:g_thread_start")
#pragma section(".CRT$XLF", read)
extern "C" __declspec(allocate(".CRT$XLF")) const PIMAGE_TLS_CALLBACK g_thread_start = ThreadStart;

__declspec(noinline) int Zero()
{
    return 0;
}

__declspec(noinline) void Pass()
{
    ++g_pass;
    Zero(); // ++ leaves the counter in a register; this clears it
    g_x = 1; // A LINE
    g_x = 2; // B LINE
}

static DWORD WINAPI Passes(void *)
{
    for (;;)
    {
        Pass();
        if (g_period)
            Sleep(g_period);
    }
}

static DWORD WINAPI Idle(void *)
{
    Sleep(INFINITE);
    return 0; // FAR LINE
}

// The adapter knows a break-in by ntdll!DbgBreakPoint and this name at the return address.
__declspec(noinline) static DWORD WINAPI LateDbgUiRemoteBreakin(void *)
{
    Sleep(g_start_ms);
    if (g_start_ms)
        reinterpret_cast<void (*)()>(GetProcAddress(GetModuleHandleA("ntdll"), "DbgBreakPoint"))();
    return 0;
}

// Sends the thread a debugger breaks in with to LateDbgUiRemoteBreakin, in this process only.
static void ReplaceBreakIn()
{
    unsigned char *const at = reinterpret_cast<unsigned char *>(GetProcAddress(GetModuleHandleA("ntdll"), "DbgUiRemoteBreakin"));
    unsigned char jump[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0}; // mov rax, LateDbgUiRemoteBreakin; jmp rax
    *reinterpret_cast<LPTHREAD_START_ROUTINE *>(jump + 2) = LateDbgUiRemoteBreakin;
    DWORD old = 0;
    VirtualProtect(at, sizeof(jump), PAGE_EXECUTE_READWRITE, &old);
    memcpy(at, jump, sizeof(jump));
    VirtualProtect(at, sizeof(jump), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(jump));
}

static DWORD WINAPI Nothing(void *)
{
    return 0;
}

static DWORD WINAPI Busy(void *)
{
    for (volatile long i = 0;; ++i)
        if (!g_burn && i % 100000 == 0)
            Sleep(1);
}

int main(int argc, char **argv)
{
    g_period = atoi(argv[1]);
    for (int i = atoi(argv[2]); i > 0; --i)
        CreateThread(nullptr, 0, Idle, nullptr, 0, nullptr);
    for (int i = atoi(argv[3]); i > 0; --i)
        CreateThread(nullptr, 0, Busy, nullptr, 0, nullptr);
    const HANDLE passes = CreateThread(nullptr, 0, Passes, nullptr, 0, nullptr);
    Sleep(200);
    g_start_ms = argc > 4 ? atoi(argv[4]) : 0; // from here on: only a debugger's threads
    g_spin = argc <= 5 || argv[5][1] == 'p';
    if (argc > 5 && (argv[5][0] == 'l' || argv[5][0] == 'n'))
    {
        while (!IsDebuggerPresent()) // the attach itself needs the real one
            Sleep(10);
        Sleep(1000);
        g_start_ms = argv[5][0] == 'l' ? g_start_ms : 0;
        ReplaceBreakIn();
    }
    if (argc > 5 && argv[5][0] == 'c')
    {
        SetProcessAffinityMask(GetCurrentProcess(), 4);
        SetThreadPriority(passes, THREAD_PRIORITY_HIGHEST);
    }
    g_burn = argc > 5 && argv[5][0] == 'b';
    CloseHandle(CreateThread(nullptr, 0, Nothing, nullptr, 0, nullptr)); // one of our own: g_started must be at least 1
    Sleep(600000); // ends by itself after 10 min
}
