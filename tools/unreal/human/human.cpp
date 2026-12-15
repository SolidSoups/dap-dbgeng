// Target for human.py: one busy line on four threads, and twenty source files that each run a line every
// round, so every breakpoint has something to hit. Prints a counter ten times a second.
#include <windows.h>
#include <stdio.h>

#define FILE_FUNCTION(n) int File##n(int);
#include "files.inc"
#undef FILE_FUNCTION

__declspec(noinline) int Busy(int Count)
{
    int Local = Count * 2; // BUSY LINE
    Local += 1;            // BUSY NEXT
    return Local - Count;
}

static DWORD WINAPI BusyThread(void *)
{
    for (int i = 0;; ++i)
    {
        if (Busy(i) != i + 1)
        {
            printf("CORRUPT\n");
            fflush(stdout);
            ExitProcess(3);
        }
        Sleep(2);
    }
}

int main()
{
    for (int i = 0; i < 4; ++i)
    {
        CreateThread(nullptr, 0, BusyThread, nullptr, 0, nullptr);
    }
    for (int Round = 0;; ++Round)
    {
        int Sum = 0;
#define FILE_FUNCTION(n) Sum += File##n(Round) - Round;
#include "files.inc"
#undef FILE_FUNCTION
        if (Sum != 210)
        {
            printf("CORRUPT\n");
            fflush(stdout);
            ExitProcess(3);
        }
        printf("%d\n", Round);
        fflush(stdout);
        Sleep(100);
    }
}
