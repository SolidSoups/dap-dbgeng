// Types with the names and fields UE 5.8 gives them, for inlined.py. No helper below has a body, so no copy to call exists,
// as in the engine where they are all inlined. /DOTHER builds the layouts a rule has to refuse.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <windows.h>

using int32 = int;
using int64 = long long;
template <int> struct TSizedDefaultAllocator { using SizeType = int32; };
struct Alloc64 { using SizeType = int64; };
template <int N> struct TInlineAllocator { using SizeType = int32; };
struct FDefaultSetAllocator {};

template <class T, class A = TSizedDefaultAllocator<32>> struct TArray
{
    using SizeType = typename A::SizeType;
    T *AllocatorInstance = nullptr;
#ifdef OTHER
    SizeType Count = 0;
#else
    SizeType ArrayNum = 0;
#endif
    SizeType ArrayMax = 0;
    SizeType Num() const;
    bool IsEmpty() const;
    bool IsValidIndex(SizeType Index) const;
    SizeType Max() const;
};
struct FString
{
    TArray<wchar_t> Data;
    int32 Len() const;
    bool IsEmpty() const;
};
template <class T> struct TSparseArray
{
    TArray<T> Data;
    int32 Bits[4] = {};
    int32 FirstFreeIndex = -1;
    int32 NumFreeIndices = 0;
};
template <class T, class A = FDefaultSetAllocator> struct TSet
{
#ifdef OTHER
    int32 NumElements = 3;
#else
    TSparseArray<T> Elements;
#endif
    int32 Num() const;
    bool IsEmpty() const;
};
template <class K, class V> struct TPair { K Key; V Value; };
template <class K, class V> struct TMapBase
{
    TSet<TPair<K, V>> Pairs;
    int32 Num() const;
    bool IsEmpty() const;
};
template <class K, class V> struct TMap : TMapBase<K, V> { int32 Extra = 0; };

enum class EInternalObjectFlags : int32 { None = 0, Garbage = 1 << 21, RootSet = 1 << 30, Unreachable = 1 << 28 };
struct UObjectBase
{
    virtual ~UObjectBase() = default;
    int32 ObjectFlags = 0;
    int32 InternalIndex = -1;
};
struct UObject : UObjectBase {};
struct AActor : UObject
{
    int32 Health = 100;
    int32 GetHealth() const { return Health; }
};
struct FUObjectItem
{
    union { int64 FlagsAndRefCount = 0; unsigned char RemoteId; };
    UObjectBase *Object = nullptr;
    int32 SerialNumber = 0;
    int32 ClusterRootIndex = 0;
};
struct FChunkedFixedUObjectArray
{
    FUObjectItem **Objects = nullptr;
    int32 NumElements = 0;
    int32 MaxElements = 0;
};
struct FUObjectArray { int32 First = 7; FChunkedFixedUObjectArray ObjObjects; };
FUObjectArray GUObjectArray;

struct FWeakObjectPtr
{
    int32 ObjectIndex = -1;
    int32 ObjectSerialNumber = 0;
#ifdef OTHER
    int64 ObjectRemoteId = 0;
#endif
};
template <class T> struct TWeakObjectPtr
{
    FWeakObjectPtr WeakPtr;
    bool IsValid() const;
    bool IsStale() const;
    T *Get() const;
    T *Get(bool bEvenIfGarbage) const;
};
struct FObjectHandlePrivate { union { uint64_t PointerOrRef = 0; void *Pointer; }; };
struct FObjectPtr { FObjectHandlePrivate Handle; };
template <class T> struct TObjectPtr
{
    union { FObjectPtr ObjectPtr; T *DebugPtr; };
    TObjectPtr() : ObjectPtr() {}
    T *Get() const;
};
struct FDS_DamageTarget
{
    TObjectPtr<AActor> Actor;
    TWeakObjectPtr<AActor> Weak;
    bool IsValid() const;
};

bool IsValid(const UObject *Test);
volatile int g_sink;
volatile EInternalObjectFlags g_flags = EInternalObjectFlags::RootSet; // or the PDB has no such enum

template <class T> void fill(TArray<T> &a, int num, int max)
{
    a.AllocatorInstance = new T[max]();
#ifndef OTHER
    a.ArrayNum = num;
#endif
    a.ArrayMax = max;
}

int32 add(AActor *a, int32 index, int32 serial, int32 flags)
{
    FUObjectItem *&chunk = GUObjectArray.ObjObjects.Objects[index / 65536];
    chunk = chunk ? chunk : new FUObjectItem[65536];
    FUObjectItem &item = chunk[index % 65536];
    item.FlagsAndRefCount = (static_cast<int64>(flags) << 32) | 3; // a reference count in the lower half
    item.Object = a;
    item.SerialNumber = serial;
    a->InternalIndex = index;
    return index;
}
template <class T> void weak(TWeakObjectPtr<T> &w, int32 index, int32 serial) { w.WeakPtr.ObjectIndex = index; w.WeakPtr.ObjectSerialNumber = serial; }

int main()
{
    TArray<int32> Empty, One, Items;
    fill(One, 1, 4);
    fill(Items, 5, 8);
    TArray<char, Alloc64> Big;
    TArray<int32, TInlineAllocator<4>> Inline;
    TArray<int32> Broken;
    TSet<int32> Set, SetEmpty, SetHoles, SetGone;
    TMap<int32, FString> Map, MapGone;
    FString Text, NoText, OnlyZero;
    fill(Text.Data, 6, 8);
    fill(OnlyZero.Data, 1, 1);
#ifndef OTHER
    Big.ArrayNum = 5000000000;
    Inline.ArrayNum = 3;
    Broken.ArrayNum = -5;
    Set.Elements.Data.ArrayNum = 4;
    SetHoles.Elements.Data.ArrayNum = 10;
    SetHoles.Elements.NumFreeIndices = 3;
    SetGone.Elements.Data.ArrayNum = 6;
    SetGone.Elements.NumFreeIndices = 6;
    Map.Pairs.Elements.Data.ArrayNum = 9;
    Map.Pairs.Elements.NumFreeIndices = 2;
    MapGone.Pairs.Elements.Data.ArrayNum = 2;
    MapGone.Pairs.Elements.NumFreeIndices = 2;
#endif
    GUObjectArray.ObjObjects.Objects = new FUObjectItem *[4]();
    GUObjectArray.ObjObjects.NumElements = 3 * 65536;
    AActor *Live = new AActor, *Far = new AActor, *Garbage = new AActor, *Unreachable = new AActor, *Rooted = new AActor;
    AActor *Unknown = new AActor, *Wrong = new AActor, *Null = nullptr, *OutOfRange = new AActor, *NoChunk = new AActor;
    add(Live, 10, 501, 0);
    add(Far, 65536 + 17, 502, 0);
    add(Garbage, 11, 503, 1 << 21);
    add(Unreachable, 12, 504, 1 << 28);
    add(Rooted, 13, 505, 1 << 30);
    Wrong->InternalIndex = 10; // Live's
    OutOfRange->InternalIndex = 900000;
    NoChunk->InternalIndex = 2 * 65536 + 5;
    int32 *NotObject = new int32[8]();

    FDS_DamageTarget Target, Nobody, Unresolved, Dead;
    Target.Actor.DebugPtr = Live;
    weak(Target.Weak, 10, 501);
    Unresolved.Actor.ObjectPtr.Handle.PointerOrRef = 0x1235;
    weak(Unresolved.Weak, 900000, 7);
    Dead.Actor.DebugPtr = Garbage;
    weak(Dead.Weak, 11, 503);
    TWeakObjectPtr<AActor> Stale, Gone, FarWeak, Lost;
    weak(Stale, 10, 400);    // the place was used again
    weak(Gone, 20, 33);      // the place is empty
    weak(FarWeak, 65536 + 17, 502);
    weak(Lost, 12, 504);
    for (int i = 0;; ++i)
    {
        g_sink = i; // LOOP LINE
        g_sink = Live->GetHealth();
        Sleep(5);
    }
}
