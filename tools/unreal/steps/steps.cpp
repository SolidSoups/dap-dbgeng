// Target for steps.py: one thread walks through calls that can be stepped, others hit a line of their own.
// usage: steps.exe <noise threads> <noise period ms> <ms inside Deep>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

volatile long g_noise = 0; // hits of the noise line
volatile long g_deep = 0;  // hits of the deep line
int g_period = 16;
int g_work = 10;

__declspec(noinline) int Twice(int x)
{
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

__declspec(noinline) int Inner(int Count)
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

__declspec(noinline) int Walk(int Count)
{
    int Sum = Count;
    Sum += Inner(Count); // STEP LINE
    Sum += 1;            // AFTER LINE
    Sum += Recurse(3);   // RECURSE START
    return Sum;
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
    for (int i = 0;; ++i)
    {
        // Inner: 2i + i + 1. Recurse(3): 3 + 2 + 1 + 0 + Deep(0) + 4 = 11.
        if (Walk(i) != i + 3 * i + 1 + 1 + 11)
        {
            printf("CORRUPT\n");
            fflush(stdout);
            ExitProcess(3);
        }
        if (i % 20 == 0)
        {
            printf("%d\n", i);
            fflush(stdout);
        }
        Sleep(5);
    }
}
