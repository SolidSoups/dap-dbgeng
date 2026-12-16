// Target for steps.py: one thread walks through calls that can be stepped, others hit a line of their own.
// usage: steps.exe <noise threads> <noise period ms> <ms inside Deep> [extra]
// extra: walk = two more threads run the stepped code (with a negative Count), trap = a thread hits __debugbreak every
// 300 ms, crash = one reads a null pointer and recovers, events = one names itself, throws, writes debug output and
// starts a thread every period, as Unreal does, output = one writes debug output without a pause,
// loop = one counts in memory only: at LOOP LINE its registers are the same every time.
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile long g_noise = 0; // hits of the noise line
volatile long g_loop = 0;
volatile long g_deep = 0;  // hits of the deep line
int g_period = 16;
int g_work = 10;

__declspec(noinline) int Twice(int x)
{
    return x * 2;
}

// Takes longer than a logpoint's call holds the other threads (100 ms).
__declspec(noinline) int Slow(int x)
{
    Sleep(150);
    return x * 2;
}

__declspec(noinline) int Noise(int Count)
{
    int Local = Count * 2; // NOISE LINE
    InterlockedIncrement(&g_noise);
    return Local - Count;
}

__declspec(noinline) int Deep(int Count)
{
    int Local = Count + 1; // DEEP LINE
    InterlockedIncrement(&g_deep);
    Sleep(g_work);
    return Local;
}

__declspec(noinline) int Inner(int Count) // ENTRY LINE
{
    int Sum = Count * 2; // INNER LINE
    Sum += Deep(Count);  // INNER CALL
    return Sum;
}

// Every level runs the same lines: a step over the call must come back to its own level.
__declspec(noinline) int Recurse(int Level)
{
    int Sum = Level; // RECURSE LINE
    if (Level > 0)
        Sum += Recurse(Level - 1); // RECURSE CALL
    else
        Sum += Deep(Level);
    Sum += 1; // RECURSE AFTER
    return Sum;
}

// Returns nothing, so the instruction after the call belongs to the next line.
__declspec(noinline) void Void(int Count)
{
    Deep(Count);
}

__declspec(noinline) int Walk(int Count)
{
    Void(Count); // VOID LINE
    int Sum = Count; // VOID AFTER
    Sum += Inner(Count); // STEP LINE
    Sum += 1;            // AFTER LINE
    Sum += Recurse(3);   // RECURSE START
    return Sum;
}

static void Walked(int i)
{
    // Inner: 2i + i + 1. Recurse(3): 3 + 2 + 1 + 0 + Deep(0) + 4 = 11.
    if (Walk(i) != i + 3 * i + 1 + 1 + 11)
    {
        printf("CORRUPT\n");
        fflush(stdout);
        ExitProcess(3);
    }
}

static DWORD WINAPI WalkThread(void *)
{
    for (int i = 1;; ++i)
    {
        Walked(-i);
        Sleep(5);
    }
}

static DWORD WINAPI TrapThread(void *)
{
    for (;;)
    {
        Sleep(300);
        if (IsDebuggerPresent())
            __debugbreak(); // TRAP LINE
    }
}

static DWORD WINAPI CrashThread(void *)
{
    for (;;)
    {
        Sleep(300);
        __try
        {
            *static_cast<volatile int *>(nullptr) = 1; // CRASH LINE
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }
    return 0;
}

static DWORD WINAPI Nothing(void *)
{
    return 0;
}

static void NameThread()
{
    const struct
    {
        DWORD type;
        const char *name;
        DWORD thread, flags;
    } info = {0x1000, "noise", static_cast<DWORD>(-1), 0};
    __try
    {
        RaiseException(0x406D1388, 0, sizeof(info) / sizeof(ULONG_PTR), reinterpret_cast<const ULONG_PTR *>(&info));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

static DWORD WINAPI EventThread(void *)
{
    for (int i = 0;; ++i)
    {
        Sleep(g_period);
        InterlockedIncrement(&g_noise);
        switch (i % 4)
        {
        case 0:
            NameThread();
            break;
        case 1:
            try
            {
                throw i;
            }
            catch (int)
            {
            }
            break;
        case 2:
            OutputDebugStringA("noise\n");
            break;
        case 3:
            CloseHandle(CreateThread(nullptr, 0, Nothing, nullptr, 0, nullptr));
            break;
        }
    }
}

static DWORD WINAPI OutputThread(void *)
{
    for (;;)
    {
        OutputDebugStringA("noise\n");
    }
}

__declspec(noinline) void CountInMemory()
{
    ++g_loop; // LOOP LINE
}

static DWORD WINAPI LoopThread(void *)
{
    for (;;)
    {
        CountInMemory();
        Sleep(g_period);
    }
}

static DWORD WINAPI NoiseThread(void *)
{
    for (int i = 0;; ++i)
    {
        if (Noise(i) != i)
        {
            printf("CORRUPT\n");
            fflush(stdout);
            ExitProcess(3);
        }
        Sleep(g_period);
    }
}

int main(int argc, char **argv)
{
    const int threads = argc > 1 ? atoi(argv[1]) : 1;
    g_period = argc > 2 ? atoi(argv[2]) : 16;
    g_work = argc > 3 ? atoi(argv[3]) : 10;
    for (int i = 0; i < threads; ++i)
    {
        CreateThread(nullptr, 0, NoiseThread, nullptr, 0, nullptr);
    }
    const char *extra = argc > 4 ? argv[4] : "";
    LPTHREAD_START_ROUTINE more = !strcmp(extra, "walk")     ? WalkThread
                                  : !strcmp(extra, "trap")   ? TrapThread
                                  : !strcmp(extra, "crash")  ? CrashThread
                                  : !strcmp(extra, "events") ? EventThread
                                  : !strcmp(extra, "output") ? OutputThread
                                  : !strcmp(extra, "loop")   ? LoopThread
                                                             : nullptr;
    for (int i = 0; more && i < (more == WalkThread ? 2 : 1); ++i)
    {
        CreateThread(nullptr, 0, more, nullptr, 0, nullptr);
    }
    for (int i = 0;; ++i)
    {
        Walked(i);
        if (i % 20 == 0)
        {
            printf("%d\n", i);
            fflush(stdout);
        }
        Sleep(5);
    }
}
