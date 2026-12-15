// Target: threads run HotRegs; every register is checked after the breakpoint. Exit 3 + CORRUPT on any mismatch.
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
extern "C" void HotRegs(const void*, void*);
extern "C" void HotBp();
extern "C" long long DirtyAll();
extern "C" {
__declspec(dllexport) volatile long g_hot = 0;
CRITICAL_SECTION g_cs; SRWLOCK g_srw = SRWLOCK_INIT; volatile long g_dtors = 0;
static HANDLE g_never;
struct Guard { Guard(){EnterCriticalSection(&g_cs);} ~Guard(){InterlockedIncrement(&g_dtors);LeaveCriticalSection(&g_cs);} };
__declspec(dllexport) __declspec(noinline) int Twice(int v){ return v*2; }
__declspec(dllexport) __declspec(noinline) double Mix(int a,double b,const int* p,float f){ return a+b+*p+f; }
__declspec(dllexport) __declspec(noinline) int LockFn(){ EnterCriticalSection(&g_cs); LeaveCriticalSection(&g_cs); return 11; }
__declspec(dllexport) __declspec(noinline) int SrwFn(){ AcquireSRWLockExclusive(&g_srw); ReleaseSRWLockExclusive(&g_srw); return 12; }
__declspec(dllexport) __declspec(noinline) int ThrowCatch(){ try { throw 5; } catch(int v){ return v+8; } }
__declspec(dllexport) __declspec(noinline) int ThrowOut(int v){ Guard g; if(v) throw 5; return 0; }
__declspec(dllexport) __declspec(noinline) int Av(int* p){ *p=1; return 0; }
__declspec(dllexport) __declspec(noinline) int AvLock(int* p){ Guard g; *p=1; return 0; }
__declspec(dllexport) __declspec(noinline) int Brk(int v){ if(v) __debugbreak(); return 1; }
__declspec(dllexport) __declspec(noinline) int Long(int ms){ Sleep(ms); return 14; }
__declspec(dllexport) __declspec(noinline) int Spin(int ms){ ULONGLONG e=GetTickCount64()+ms; while(GetTickCount64()<e){} return 15; }
__declspec(dllexport) __declspec(noinline) int Never(){ WaitForSingleObject(g_never,INFINITE); return 16; }
}
extern "C" {
__declspec(dllexport) int g_seven = 7;
__declspec(dllexport) __declspec(noinline) int FastFail(){ __fastfail(7); return 0; }
static volatile long g_signal=0;
__declspec(dllexport) __declspec(noinline) int LongAndSignal(int ms){ if(InterlockedIncrement(&g_signal)==1){ Sleep(300); g_signal=100; } Sleep(ms); return 18; }
}
// C++ frames with line and unwind data, each on its own thread
static volatile long g_work=0, g_plain=0;
__declspec(noinline) static void Work(){
    InterlockedIncrement(&g_work); // WORK LINE
    InterlockedIncrement(&g_work);
}
__declspec(noinline) static void Plain(){
    InterlockedIncrement(&g_plain); // PLAIN LINE
    InterlockedIncrement(&g_plain);
    InterlockedIncrement(&g_plain);
    InterlockedIncrement(&g_plain);
    InterlockedIncrement(&g_plain);
}
static DWORD WINAPI WorkLoop(LPVOID){ for(;;){ Work(); Sleep(30); } }
static DWORD WINAPI PlainLoop(LPVOID){ for(;;){ Plain(); Sleep(400); } }
static DWORD WINAPI BreakLoop(LPVOID){ for(;;){ if(g_signal==100){ g_signal=200; __debugbreak(); } Sleep(10); } }
static __declspec(align(32)) unsigned char g_pat[512];
static bool Check(){
    __declspec(align(32)) unsigned char out[0x280]; memset(out,0,sizeof out);
    HotRegs(g_pat,out);
    unsigned long long* r=(unsigned long long*)out; bool ok=true;
    for(int i=0;i<15;++i){ unsigned long long want=i==0?0x102:0x101+i; if(r[i]!=want){ printf("CORRUPT gpr %d = %llx want %llx\n",i,r[i],want); ok=false; } }
    if(out[0x78]!=1){ printf("CORRUPT carry flag\n"); ok=false; }
    for(int i=0;i<16;++i) if(memcmp(out+0x80+i*32,g_pat+i*32,32)){ printf("CORRUPT ymm%d%s\n",i,memcmp(out+0x80+i*32,g_pat+i*32,16)?" low":" high half only"); ok=false; }
    return ok;
}
extern "C" __declspec(dllexport) __declspec(noinline) int HitsBp(){ return Check()?17:-1; }
static LONG WINAPI Last(EXCEPTION_POINTERS* e){ printf("CRASH code %#lx at %p tid %lu (HotBp %p) bytes %02x\n",e->ExceptionRecord->ExceptionCode,e->ExceptionRecord->ExceptionAddress,GetCurrentThreadId(),(void*)&HotBp,*(unsigned char*)e->ExceptionRecord->ExceptionAddress); return EXCEPTION_EXECUTE_HANDLER; }
int main(int argc,char** argv){ SetUnhandledExceptionFilter(Last);
    setvbuf(stdout,nullptr,_IONBF,0);
    InitializeCriticalSection(&g_cs); g_never=CreateEvent(0,1,0,0);
    for(int i=0;i<512;++i) g_pat[i]=(unsigned char)(i*7+1);
    int sleepMs = argc>1?atoi(argv[1]):1;
    auto loop=[](LPVOID p)->DWORD{ for(;;){ InterlockedIncrement(&g_hot); if(!Check()){ ExitProcess(3);} Sleep((DWORD)(size_t)p);} };
    for(int i=0;i<(argc>2?atoi(argv[2]):3);++i) CreateThread(0,0,loop,(void*)(size_t)sleepMs,0,0);
    // holds each lock most of the time, so a call often finds it taken by a frozen thread
    CreateThread(0,0,[](LPVOID)->DWORD{ for(;;){ EnterCriticalSection(&g_cs); Sleep(15); LeaveCriticalSection(&g_cs); Sleep(2);} },0,0,0);
    CreateThread(0,0,[](LPVOID)->DWORD{ for(;;){ AcquireSRWLockExclusive(&g_srw); Sleep(15); ReleaseSRWLockExclusive(&g_srw); Sleep(2);} },0,0,0);
    CreateThread(0,0,WorkLoop,0,0,0); CreateThread(0,0,PlainLoop,0,0,0); CreateThread(0,0,BreakLoop,0,0,0);
    printf("pid %lu\n",GetCurrentProcessId());
    long last=0; for(int t=0;;++t){ Sleep(1000); long n=g_hot; printf("t%d hot %ld (+%ld) dtors %ld\n",t,n,n-last,g_dtors); last=n; if(t>90) return 0; }
}
