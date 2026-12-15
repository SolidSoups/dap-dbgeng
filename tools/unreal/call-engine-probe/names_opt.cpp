// Built with /O2 while the rest isn't: variables that are gone, registers used again.
#include <cstdio>
extern volatile int g_sink;
struct Opt
{
    int Field;
    int Get() const;
    __declspec(noinline) void Method(int input);
};
__declspec(noinline) int Opt::Get() const { return Field; }
__declspec(noinline) void Opt::Method(int input)
{
    int doubled = input * 2 + Field;
    g_sink = doubled; // OPT EARLY
    for (int i = 0; i < 3; ++i)
    {
        g_sink += i;
    }
    g_sink = 5; // OPT LATE
    g_sink += Get();
    g_sink = 6; // OPT END
}
void RunOpt()
{
    static Opt o{31};
    o.Method(4);
}
