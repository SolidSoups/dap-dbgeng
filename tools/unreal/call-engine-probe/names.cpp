// Calls by name from logpoints: every function here has a known answer (names.py checks them).
// Built with /Ob0, so that functions in a class body have a copy that can be called.
#include "names_lib.h"
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <windows.h>

volatile int g_sink = 0;
int g_seven = 7;
void RunOpt();

// The shape of the logpoint all this started with: {Request.Target.IsValid()}
enum class EKind : uint8_t { None, Actor, Crawler };
enum EOld { OldZero, OldMinus = -5, OldBig = 1000 };
struct FHandle
{
    int Slot = -1;
    bool IsValid() const { return Slot != -1; }
};
struct FTarget
{
    void *Actor = nullptr;
    FHandle Crawler;
    EKind GetKind() const
    {
        if (Actor != nullptr) return EKind::Actor;
        return Crawler.IsValid() ? EKind::Crawler : EKind::None;
    }
    bool IsValid() const { return GetKind() != EKind::None; }
    bool NeverUsed() const { return true; } // no copy: nothing calls it
};
struct FRequest
{
    FTarget Target;
    float Damage = 2.5f;
};

struct FVec
{
    double X, Y, Z;
    bool IsZero() const { return X == 0 && Y == 0 && Z == 0; }
    double Dot(const FVec &o) const { return X * o.X + Y * o.Y + Z * o.Z; }
    FVec Twice() const { return {X * 2, Y * 2, Z * 2}; }
};

template <class T> struct TBox
{
    T Value;
    T Get() const { return Value; }
    static int Size() { return static_cast<int>(sizeof(T)); }
};

struct Base1
{
    int b1 = 11;
    virtual ~Base1() {}
    virtual int V() const { return b1; }
    int PlainB1() const { return b1 + 1000; }
    int Hidden(int) const { return 1; }
};
struct Base2
{
    int b2 = 22;
    virtual ~Base2() {}
    virtual int W() const { return b2; }
    virtual int W(int add) const { return b2 + add; }
    int PlainB2() const { return b2 + 2000; }
};
struct Derived : Base1, Base2
{
    int d = 33;
    int V() const override { return d; }
    int W() const override { return d + b2; }
    double Hidden(double) const { return 2.5; }
    Derived *Self() { return this; }
    Base2 *Second() { return this; }
};
struct Deep final : Derived
{
    int V() const override { return 44; }
};
struct Virt : virtual Base1
{
    int PlainV() const { return 5; }
};
struct Abstract
{
    int a = 1;
    Abstract()
    {
        g_sink = a; // ABSTRACT LINE
    }
    virtual ~Abstract() {}
    virtual int P() const = 0;
};
struct Impl : Abstract
{
    int P() const override { return 99; }
};

namespace ns
{
int InSpace(int x) { return x + 1; }
struct Tool
{
    static int Static(int x) { return x * 3; }
    int NotStatic() { return 1; }
};
void Context(int a)
{
    g_sink = a; // NAMESPACE LINE
}
} // namespace ns

template <class T> struct TObjectPtr
{
    union { T *Pointer; uintptr_t Bits; };
};

struct Api
{
    int Field = 5;
    uint32_t Bits : 3;
    FVec Location{1, 2, 3};
    FVec Zero{0, 0, 0};
    Derived *Object = nullptr;
    Derived *Null = nullptr;
    Derived *Garbage = reinterpret_cast<Derived *>(0x10);
    Derived *NoTable = nullptr;
    TObjectPtr<Derived> Smart;
    TObjectPtr<Derived> Unresolved;
    int Numbers[4] = {1, 2, 3, 4};
    EKind Kind = EKind::Crawler;
    EOld Old = OldMinus;
    uint8_t Byte = 200;
    bool Flag = true;
    LibThing Lib;
    TBox<int> Box{55};
    Virt VirtualBase;

    bool True() const { return true; }
    bool False() const { return false; }
    int8_t I8() const { return -8; }
    uint8_t U8() const { return 250; }
    int16_t I16() const { return -1600; }
    uint16_t U16() const { return 65000; }
    int32_t I32() const { return -32; }
    uint32_t U32() const { return 4000000000u; }
    int64_t I64() const { return -5000000000ll; }
    uint64_t U64() const { return 18000000000000000000ull; }
    float F32() const { return 0.25f; }
    double F64() const { return -2.5; }
    EKind EnumOf(int i) const { return static_cast<EKind>(i); }
    EOld OldOf() const { return OldMinus; }
    void Nothing() { ++Field; --Field; }
    Derived *Pointer() const { return Object; }
    Derived *NullPointer() const { return nullptr; }
    Derived &Reference() const { return *Object; }
    int &IntReference() { return Field; }
    const FVec &VecReference() const { return Location; }

    int Over(int) const { return 1; }
    int Over(double) const { return 2; }
    int Over(int, int) const { return 3; }
    int Over(const Base1 *) const { return 4; }
    int Amb(short) const { return 1; }
    int Amb(unsigned char) const { return 2; }
    int Both() { return 1; }
    int Both() const { return 2; }
    int Default(int a, int b = 4) const { return a + b; }
    int FourArgs(int a, int b, int c, int d) const { return a + b + c + d; }
    int ThreeArgs(int a, int b, int c) const { return a * 100 + b * 10 + c; }
    float Floats(float a, double b, float c) const { return static_cast<float>(a * 100 + b * 10 + c); }
    int TakeU8(uint8_t v) const { return v; }
    int TakeEnum(EKind k) const { return static_cast<int>(k) + 70; }
    int TakeBase2(const Base2 *b) const { return b == nullptr ? -1 : b->b2; }
    int TakeRef(const Base2 &b) const { return b.b2; }
    int TakeIntRef(int &v) const { return v; }
    int TakeVec(FVec v) const { return static_cast<int>(v.X); }
    int TakeVoid(const void *p) const { return p != nullptr; }
    bool TakeBool(bool b) const { return !b; }
    int Throws() const { throw std::runtime_error("x"); }
    int Crashes() const { return *reinterpret_cast<volatile int *>(Field - 5); }
    int Slow(int ms) const { Sleep(static_cast<DWORD>(ms)); return ms; }
    int Printf(const char *, ...) const { return 0; }

    void Work(const FRequest &Request, const FRequest *Other, const FVec &Vec)
    {
        int Local = 12;
        double Number = 1.5;
        Derived *Obj = Object;
        FVec *NullVec = nullptr;
        g_sink = Local + static_cast<int>(Number) + (Obj != nullptr) + (NullVec != nullptr) + (Other != nullptr); // WORK LINE
        g_sink = static_cast<int>(Vec.X) + static_cast<int>(Request.Damage);
    }
};

int Twice(int x) { return x * 2; }
int Patched(int x) { return x + 1; }
int PatchedNew(int x) { return x + 500; }
static int FileStatic(int x) { return x + 9; }

// Linker: keeps the functions nothing else calls.
template <class... T> void Keep(T... f)
{
    const void *volatile p[] = {reinterpret_cast<const void *>(*reinterpret_cast<uintptr_t *>(&f))...};
    (void)p;
}

int main(int argc, char **argv)
{
    static Api api;
    static Deep deep;
    static FRequest request, other;
    static FVec vec{4, 5, 6};
    static uintptr_t fake[64] = {0x1234};
    api.Bits = 3;
    api.Object = &deep;
    api.NoTable = reinterpret_cast<Derived *>(fake);
    api.Smart.Pointer = &deep;
    api.Unresolved.Bits = 0x1001;
    request.Target.Crawler.Slot = 3;
    g_sink = request.Target.IsValid() + api.Location.IsZero() + static_cast<int>(api.Location.Dot(vec)) +
             static_cast<int>(api.Location.Twice().X) + api.Box.Get() + TBox<int>::Size() + TBox<char>::Size();
    Keep(&Api::True, &Api::False, &Api::I8, &Api::U8, &Api::I16, &Api::U16, &Api::I32, &Api::U32, &Api::I64, &Api::U64,
         &Api::F32, &Api::F64, &Api::EnumOf, &Api::OldOf, &Api::Nothing, &Api::Pointer, &Api::NullPointer,
         &Api::Reference, &Api::IntReference, &Api::VecReference, &Api::Default, &Api::FourArgs, &Api::ThreeArgs,
         &Api::Floats, &Api::TakeU8, &Api::TakeEnum, &Api::TakeBase2, &Api::TakeRef, &Api::TakeIntRef, &Api::TakeVec,
         &Api::TakeVoid, &Api::TakeBool, &Api::Throws, &Api::Crashes, &Api::Slow, &Api::Printf, &Base1::PlainB1,
         &Base2::PlainB2, &Base1::Hidden, &Derived::Hidden, &Derived::Self, &Derived::Second, &ns::Tool::NotStatic,
         static_cast<int (Api::*)(int) const>(&Api::Over), static_cast<int (Api::*)(double) const>(&Api::Over),
         static_cast<int (Api::*)(int, int) const>(&Api::Over),
         static_cast<int (Api::*)(const Base1 *) const>(&Api::Over),
         static_cast<int (Api::*)(short) const>(&Api::Amb), static_cast<int (Api::*)(unsigned char) const>(&Api::Amb),
         static_cast<int (Api::*)()>(&Api::Both), static_cast<int (Api::*)() const>(&Api::Both));
    g_sink = Twice(1) + FileStatic(2) + ns::InSpace(3) + ns::Tool::Static(4) + LibFree(1) + api.Lib.Get() +
             Patched(1) + PatchedNew(1) + api.VirtualBase.PlainV();

    // What Live Coding does to a function it replaced: the old one jumps to the new one.
    if (argc > 1)
    {
        auto *code = reinterpret_cast<unsigned char *>(&Patched);
        DWORD old = 0;
        VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old);
        const auto to = reinterpret_cast<intptr_t>(&PatchedNew) - reinterpret_cast<intptr_t>(code) - 5;
        code[0] = 0xE9;
        *reinterpret_cast<int32_t *>(code + 1) = static_cast<int32_t>(to);
    }
    (void)argv;
    for (int i = 0;; ++i)
    {
        api.Work(request, &other, vec);
        ns::Context(i);
        Impl impl;
        RunOpt();
        if (api.Field != 5) printf("CORRUPT %d\n", api.Field);
        if (i % 100 == 0)
        {
            printf("hot %d\n", i);
            fflush(stdout);
        }
        Sleep(3);
    }
}
