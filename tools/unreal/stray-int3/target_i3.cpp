// Mimics RequestDamageEvent -> FDS_DamageShape::Single: a by-reference fifth
// argument built from rax. Request lives above 4 GB so a 32-bit truncation shows.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct V { double x, y, z; };
struct Req { void* Target; char Pad[0x28]; V Dir; V Loc; V Nrm; int Amount; };
struct Shape { void* T; V L; V N; V D; };

static const V* g_expected = nullptr;
static volatile long g_calls = 0;

__declspec(noinline) static Shape Single(void* t, const V& l, const V& n, const V& d)
{
    Shape s;
    s.T = t;
    s.L = l;
    s.N = n;
    if (&d != g_expected)
    {
        printf("CORRUPT d=%p expected=%p\n", (const void*)&d, (const void*)g_expected);
        fflush(stdout);
        ExitProcess(3);
    }
    s.D = d;
    return s;
}

__declspec(noinline) static int Work(const Req& r)
{
    // breakpoint line (comment, like the Unreal case)
    Shape s = Single(r.Target,
                     r.Loc,
                     r.Nrm,
                     r.Dir);
    InterlockedIncrement(&g_calls);
    return (int)s.D.x + r.Amount;
}

// A real int3 on demand, like Unreal's ensure()/check(): when debugbreak.flag
// appears next to the exe, this thread deletes it and runs __debugbreak().
static DWORD WINAPI BreakWorker(LPVOID)
{
    char path[MAX_PATH];
    GetModuleFileNameA(nullptr, path, MAX_PATH);
    char* slash = strrchr(path, '\\');
    strcpy_s(slash + 1, MAX_PATH - (slash + 1 - path), "debugbreak.flag");
    for (long n = 1;; ++n)
    {
        while (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) Sleep(20);
        DeleteFileA(path);
        printf("DEBUGBREAK %ld\n", n); fflush(stdout);
        __debugbreak(); // the real int3 line
        printf("AFTER_DEBUGBREAK %ld\n", n); fflush(stdout);
    }
}

int main()
{
    Req* r = (Req*)VirtualAlloc((void*)0x1e300000000ull, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!r) { printf("alloc failed\n"); return 1; }
    r->Target = r; r->Dir = {0.8, 0.5, -0.1}; r->Amount = 1;
    g_expected = &r->Dir;
    printf("pid %lu req %p\n", GetCurrentProcessId(), (void*)r);
    fflush(stdout);
    auto loop = [](LPVOID p) -> DWORD { for (;;) { Work(*(Req*)p); Sleep(1); } };
    for (int i = 0; i < 3; ++i) CreateThread(nullptr, 0, loop, r, 0, nullptr);
    CreateThread(nullptr, 0, BreakWorker, nullptr, 0, nullptr);
    // Progress: a target left stopped by the debugger stops printing.
    CreateThread(nullptr, 0, [](LPVOID) -> DWORD { for (;;) { Sleep(100); printf("CALLS %ld\n", g_calls); fflush(stdout); } }, nullptr, 0, nullptr);
    for (;;) { Work(*r); Sleep(1); }
}
