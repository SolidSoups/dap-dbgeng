// Target for fields.py: fields named like registers, a function, a watched write, a C++ exception. fields.exe [runs].
// Built without optimization: every local is in memory.
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <windows.h>

struct Inner
{
    int cl = 3;
    double rbx = 1.5;
};

struct Fields
{
    int rax = 1;
    long long r8 = 2;
    int id = 42;
    Inner in;
    Fields *next = nullptr;
};

volatile long g_watched = 0;

__declspec(noinline) int Called(int value)
{
    return value + 1; // CALLED LINE
}

__declspec(noinline) void Write(int value)
{
    g_watched = value; // WRITE LINE
    Called(value);
}

__declspec(noinline) void Throw()
{
    try
    {
        throw std::runtime_error("on purpose"); // THROW LINE
    }
    catch (const std::exception &)
    {
    }
}

int main(int argc, char **argv)
{
    const int runs = argc > 1 ? atoi(argv[1]) : 600;
    for (int i = 0; i < runs; ++i)
    {
        Fields other;
        Fields f;
        f.next = &other;
        Sleep(20);
        printf("%d %lld %d %d %f %d\n", f.rax, f.r8, f.id, f.in.cl, f.in.rbx, f.next->id); // STOP LINE
        fflush(stdout);
        Write(i / 10); // changes every tenth time
        Throw();
    }
    return 0;
}
