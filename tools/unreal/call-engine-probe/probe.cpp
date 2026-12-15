// Throwaway call-engine probe on raw dbgeng (no adapter code). usage: probe <pid> <mode>
#include <windows.h>
#include <dbgeng.h>
#include <tlhelp32.h>
#include <cstdio>
#include <string>
#include <vector>
#include <functional>
#include <chrono>
#include <thread>
#include <atomic>
#include <utility>
using u64=unsigned long long; using u8=unsigned char;
static double now(){ static auto t0=std::chrono::steady_clock::now(); return std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-t0).count(); }
#define CK(x) do{ HRESULT h_=(x); if(FAILED(h_)){ printf("FAILED %s %#lx line %d\n",#x,h_,__LINE__); } }while(0)
static IDebugClient5* C; static IDebugControl4* K; static IDebugSymbols3* S; static IDebugSystemObjects* O; static IDebugDataSpaces4* M; static IDebugAdvanced* A;
static HANDLE hp; static DWORD pid;
struct Slot{ u64 base=0; DWORD tid=0; bool active=false; u8* buf=nullptr; CONTEXT* ctx=nullptr; DWORD len=0; };
static Slot slots[8];
static bool inCall=false; static DWORD callTid=0; static u64 bpAddr=0; static bool bpLive=false;
static int hits=0, skipped=0, skippedOther=0, notHandled=0, lastSlot=-1, late=0, breakins=0; static DWORD hitTid=0; static int why=0; // 1 bp 2 slot int3 3 break-in 4 other
static int stale=0; static double deadline=0; static int fatal=0, filterStops=0; static u64 dbgBreak=0; static bool restoreYmm=true; static bool attached=false; static std::string excLog;
static DWORD curTid(){ ULONG t=0; O->GetCurrentThreadSystemId(&t); return t; }
struct Slot; static bool cbFinish=false; static int cbDone=0, rehits=0; static DWORD restoredTid=0; static double restoredAt=0; static void finishInCallback(int i);
struct Ev: DebugBaseEventCallbacks{
  STDMETHOD_(ULONG,AddRef)(){return 1;} STDMETHOD_(ULONG,Release)(){return 1;}
  STDMETHOD(GetInterestMask)(PULONG m){ *m=DEBUG_EVENT_BREAKPOINT|DEBUG_EVENT_EXCEPTION|DEBUG_EVENT_EXIT_PROCESS; return S_OK; }
  STDMETHOD(Breakpoint)(PDEBUG_BREAKPOINT){ DWORD t=curTid(); if(t==restoredTid){ if(now()-restoredAt<1.5) ++rehits; restoredTid=0; } if(inCall){ if(t==callTid) ++skipped; else ++skippedOther; if(deadline&&now()>deadline){ why=6; return DEBUG_STATUS_BREAK; } return DEBUG_STATUS_GO; } ++hits; hitTid=t; why=1; return DEBUG_STATUS_BREAK; }
  STDMETHOD(ExitProcess)(ULONG code){ printf("%8.0f TARGET EXITED %#lx\n",now(),code); why=9; return DEBUG_STATUS_BREAK; }
  STDMETHOD(Exception)(PEXCEPTION_RECORD64 r,ULONG first){ DWORD t=curTid();
    if(r->ExceptionCode==0x80000003){
      for(int i=0;i<8;++i) if(slots[i].active&&r->ExceptionAddress==slots[i].base+0x40){ if(cbFinish&&!(inCall&&t==callTid)){ finishInCallback(i); return DEBUG_STATUS_GO_HANDLED; } lastSlot=i; hitTid=t; why=2; return DEBUG_STATUS_BREAK; }
      if(r->ExceptionAddress==dbgBreak){ ++breakins; why=3; hitTid=t; return DEBUG_STATUS_BREAK; }
      if(r->ExceptionAddress==bpAddr&&!bpLive){ ++late; why=7; return DEBUG_STATUS_GO_HANDLED; }
    }
    if(t==callTid && (inCall||slots[0].active)){ char b[80]; sprintf_s(b,"%s%#lx ",first?"1st:":"2ND:",r->ExceptionCode); excLog+=b; ++notHandled; if(first){ why=5; return DEBUG_STATUS_GO_NOT_HANDLED; } }
    printf("%8.0f other exception %#lx at %llx tid %lu first %lu\n",now(),r->ExceptionCode,r->ExceptionAddress,t,first); why=4; hitTid=t; ++fatal; return DEBUG_STATUS_BREAK; }
} ev;
static HRESULT go(){ return K->SetExecutionStatus(DEBUG_STATUS_GO); }
static bool goAfterTimeout=true; static int lateStops=0; static bool fixLate=true; struct Out: IDebugOutputCallbacks{ STDMETHOD(QueryInterface)(REFIID,PVOID*){return E_NOINTERFACE;} STDMETHOD_(ULONG,AddRef)(){return 1;} STDMETHOD_(ULONG,Release)(){return 1;} STDMETHOD(Output)(ULONG,PCSTR t){ fputs(t,stdout); return S_OK; } } outcb;
static HRESULT waitEv(DWORD ms){ why=0; HRESULT h=K->WaitForEvent(0,ms); while(fixLate&&h==S_OK&&why==7){ ++lateStops; K->SetExecutionStatus(DEBUG_STATUS_GO_HANDLED); why=0; h=K->WaitForEvent(0,ms); } if(h==S_FALSE&&goAfterTimeout) K->SetExecutionStatus(DEBUG_STATUS_GO); if(fatal){ C->SetOutputCallbacks(&outcb); printf("inCall %d callTid %lu exc [%s]\n",inCall,callTid,excLog.substr(0,300).c_str()); K->Execute(DEBUG_OUTCTL_THIS_CLIENT,"r; kn 14; !teb",0); TerminateProcess(GetCurrentProcess(),5);} return h; }
static u64 sym(const char* n){ u64 a=0; CK(S->GetOffsetByName(n,&a)); return a; }
// ---- freezing that undoes itself when our handles close (Windows 11)
typedef NTSTATUS(NTAPI* Cr)(PHANDLE,ACCESS_MASK,void*,HANDLE,ULONG64); typedef NTSTATUS(NTAPI* Ch)(HANDLE,HANDLE,ULONG,void*,SIZE_T,ULONG64);
static Cr crState; static Ch chState; static std::vector<HANDLE> frozen;
static int freezeOthers(DWORD keep){ int n=0; HANDLE s=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0); THREADENTRY32 e{sizeof e};
  for(BOOL ok=Thread32First(s,&e);ok;ok=Thread32Next(s,&e)) if(e.th32OwnerProcessID==pid&&e.th32ThreadID!=keep){ HANDLE t=OpenThread(THREAD_ALL_ACCESS,0,e.th32ThreadID); if(!t) continue; HANDLE st=0;
    NTSTATUS r=crState(&st,MAXIMUM_ALLOWED,nullptr,t,0); if(r==0) r=chState(st,t,0,nullptr,0,0); if(r){ printf("freeze tid %lu failed %#lx\n",e.th32ThreadID,r); if(st)CloseHandle(st);} else { frozen.push_back(st); ++n; } CloseHandle(t);} CloseHandle(s); return n; }
static void thaw(){ for(HANDLE h:frozen) CloseHandle(h); frozen.clear(); }
// ---- trampoline
static void w32(std::vector<u8>& p,size_t at,DWORD v){ memcpy(&p[at],&v,4);} static void w64(std::vector<u8>& p,size_t at,u64 v){ memcpy(&p[at],&v,8);}
enum{ FN=0x300,RAX=0x308,XMM=0x310,STATE=0x318,NTC=0x320,CTX=0x400,PAGE=0x4000 };
static void makeSlot(Slot& s){ s.base=(u64)VirtualAllocEx(hp,0,PAGE,MEM_COMMIT|MEM_RESERVE,PAGE_EXECUTE_READWRITE);
  std::vector<u8> p(0x400,0xCC); auto rel=[&](size_t at,size_t endInstr,size_t target){ w32(p,at,(DWORD)(target-endInstr)); };
  u8 c[]={0x48,0x83,0xEC,0x28, 0xFF,0x15,0,0,0,0, 0x90, 0x48,0x89,0x05,0,0,0,0, 0xF2,0x0F,0x11,0x05,0,0,0,0, 0xC7,0x05,0,0,0,0,1,0,0,0, 0xEB,0x0A,
    0xC7,0x05,0,0,0,0,2,0,0,0, 0x65,0x4C,0x8B,0x14,0x25,0x60,0,0,0, 0x41,0x80,0x7A,0x02,0, 0x74,0x01, 0xCC, 0x48,0x8D,0x0D,0,0,0,0, 0x33,0xD2, 0xFF,0x15,0,0,0,0, 0xCC};
  memcpy(&p[0],c,sizeof c); rel(6,0x0A,FN); rel(0x0E,0x12,RAX); rel(0x16,0x1A,XMM); rel(0x1C,0x24,STATE); rel(0x28,0x30,STATE); rel(0x44,0x48,CTX); rel(0x4C,0x50,NTC);
  // unwind info: a __try{ call } __except(1) around the call, so nothing unwinds past the trampoline
  u8 ui[]={0x19,0x04,0x01,0x00, 0x04,0x42,0,0}; memcpy(&p[0x200],ui,8); w32(p,0x208,0x260); w32(p,0x20C,1); w32(p,0x210,4); w32(p,0x214,0x0B); w32(p,0x218,1); w32(p,0x21C,0x26);
  w32(p,0x240,0); w32(p,0x244,0x51); w32(p,0x248,0x200);
  p[0x260]=0xFF;p[0x261]=0x25; w32(p,0x262,0); HMODULE nt=GetModuleHandleA("ntdll"); w64(p,0x266,(u64)GetProcAddress(nt,"__C_specific_handler"));
  memset(&p[0x300],0,0x100); w64(p,NTC,(u64)GetProcAddress(nt,"NtContinue")); WriteProcessMemory(hp,(void*)s.base,&p[0],p.size(),0); FlushInstructionCache(hp,(void*)s.base,0x400); }
struct Arg{ u64 v; bool fp; }; static Arg I(u64 v){return{v,false};} static Arg F64(double d){u64 v;memcpy(&v,&d,8);return{v,true};} static Arg F32(float f){u64 v=0;memcpy(&v,&f,4);return{v,true};}
static void saveCtx(Slot& s,DWORD tid){ DWORD len=0; InitializeContext(0,CONTEXT_ALL|CONTEXT_XSTATE,0,&len); if(!s.buf) s.buf=(u8*)VirtualAlloc(0,0x4000,MEM_COMMIT,PAGE_READWRITE); memset(s.buf,0,0x4000); InitializeContext(s.buf,CONTEXT_ALL|CONTEXT_XSTATE,&s.ctx,&len); s.len=len;
  SetXStateFeaturesMask(s.ctx,GetEnabledXStateFeatures()&~3ull); HANDLE t=OpenThread(THREAD_ALL_ACCESS,0,tid); if(!GetThreadContext(t,s.ctx)) printf("GetThreadContext %lu\n",GetLastError()); CloseHandle(t); CONTEXT d={}; d.ContextFlags=CONTEXT_ALL; CK(A->GetThreadContext(&d,sizeof d)); if(d.Rip!=s.ctx->Rip) ++stale; DWORD f=s.ctx->ContextFlags; memcpy(s.ctx,&d,sizeof d); s.ctx->ContextFlags=f; s.ctx->EFlags&=~0x100u; }
static void restoreCtx(Slot& s){ if(restoreYmm){ HANDLE t=OpenThread(THREAD_ALL_ACCESS,0,s.tid); DWORD f=s.ctx->ContextFlags; s.ctx->ContextFlags=CONTEXT_XSTATE; if(!SetThreadContext(t,s.ctx)) printf("SetThreadContext %lu\n",GetLastError()); s.ctx->ContextFlags=f; CloseHandle(t);} 
  CONTEXT c=*s.ctx; c.ContextFlags=CONTEXT_ALL; CK(A->SetThreadContext(&c,sizeof c)); s.active=false; }
struct Res{ int status; u64 rax; double xmm; double ms; }; // 1 ok 2 threw 3 in flight 4 interrupted
static int nextSlot=0; static bool tableDone[8]={};
static Res run(u64 fn,std::vector<Arg> a,int freezeMs,int capMs,bool thawFirst=false);
static void begin(Slot& s,u64 fn,std::vector<Arg>& a){ s.tid=curTid(); saveCtx(s,s.tid); u64 nt0=0; WriteProcessMemory(hp,(void*)(s.base+CTX),s.buf,s.len,0);
  // NtContinue's pointer must be the CONTEXT inside the buffer (InitializeContext aligns it)
  DWORD skew=(DWORD)((u8*)s.ctx-s.buf); DWORD rel=(DWORD)(CTX+skew-0x48); WriteProcessMemory(hp,(void*)(s.base+0x44),&rel,4,0);
  WriteProcessMemory(hp,(void*)(s.base+FN),&fn,8,0); WriteProcessMemory(hp,(void*)(s.base+STATE),&nt0,8,0);
  CONTEXT c=*s.ctx; c.ContextFlags=CONTEXT_ALL; c.Rsp=((s.ctx->Rsp-256)&~0xFull)-8; c.Rip=s.base; c.EFlags&=~0x400u; u64* g[4]={&c.Rcx,&c.Rdx,&c.R8,&c.R9}; M128A* x[4]={&c.Xmm0,&c.Xmm1,&c.Xmm2,&c.Xmm3};
  for(size_t i=0;i<a.size()&&i<4;++i){ if(a[i].fp){ x[i]->Low=a[i].v; x[i]->High=0; } else *g[i]=a[i].v; } CK(A->SetThreadContext(&c,sizeof c)); s.active=true; }
static void finish(Slot& s,Res& r){ u64 d[4]={}; ReadProcessMemory(hp,(void*)(s.base+RAX),d,32,0); r.rax=d[0]; memcpy(&r.xmm,&d[1],8); r.status=(int)d[2]; restoreCtx(s); }
static void finishInCallback(int i){ Res q{}; restoredTid=slots[i].tid; finish(slots[i],q); restoredAt=now(); ++cbDone; printf("%8.0f   finished inside the callback: status %d rax %llu\n",now(),q.status,q.rax&0xffffffff); }
static int grace=0; static bool stoppedAtCap=false;
static Res run(u64 fn,std::vector<Arg> a,int freezeMs,int capMs,bool){ int i=nextSlot; Slot& s=slots[i]; if(!s.base) makeSlot(s); Res r{}; double t0=now(); 
  if(!tableDone[i]){ tableDone[i]=true; Res q=run((u64)GetProcAddress(GetModuleHandleA("ntdll"),"RtlAddFunctionTable"),{I(s.base+0x240),I(1),I(s.base)},200,2000); printf("  RtlAddFunctionTable via the engine: status %d rax %llu %.1f ms\n",q.status,q.rax&0xff,q.ms); }
  begin(s,fn,a); callTid=s.tid; inCall=true; if(freezeMs>0) freezeOthers(s.tid); bool froz=freezeMs>0; t0=now(); go();
  for(;;){ deadline=t0+(froz?freezeMs:capMs); double left=deadline-now(); HRESULT h=waitEv((ULONG)(left>1?left:1));
    if(h==S_OK&&why==2){ finish(s,r); break; } if(h==S_OK&&why==5){ ++filterStops; K->SetExecutionStatus(DEBUG_STATUS_GO_NOT_HANDLED); continue; } if(h==S_OK&&why==3){ r.status=4; break; } if(h==S_OK&&why!=6){ r.status=-why; break; } if(FAILED(h)){ printf("wait %#lx\n",h); r.status=-99; break; }
    if(froz&&now()-t0>=freezeMs){ thaw(); froz=false; ++grace; if(why==6) go(); } else if(!froz&&now()-t0>=capMs){ r.status=3; if(why==6) stoppedAtCap=true; break; } if(why==6) go(); }
  thaw(); inCall=false; r.ms=now()-t0; return r; }
static bool hit(DWORD ms){ double e=now()+ms; while(now()<e){ HRESULT h=waitEv((ULONG)(e-now()+1)); if(h!=S_OK) return false; if(why==1) return true; if(why==9) return false; 
    if(why==2){ Res r; finish(slots[lastSlot],r); printf("%8.0f   in-flight call finished later: status %d rax %llu, thread restored\n",now(),r.status,r.rax&0xffffffff); } go(); } return false; }
static long hot(){ static u64 a=sym("ce!g_hot"); long v=0; ReadProcessMemory(hp,(void*)a,&v,4,0); return v; }
static void detach(){ bpLive=false; K->Execute(0,"bc *",0); double e=now()+2000; go(); while(now()<e){ HRESULT h=waitEv(200); if(h!=S_OK) break; if(why==2){ Res r; finish(slots[lastSlot],r);} go(); } CK(C->DetachProcesses()); printf("%8.0f detached (late hits %d)\n",now(),late); }
int main(int c,char** v){ setvbuf(stdout,0,_IONBF,0); pid=atoi(v[1]); std::string mode=v[2]; hp=OpenProcess(PROCESS_ALL_ACCESS,0,pid); HMODULE nt=GetModuleHandleA("ntdll"); crState=(Cr)GetProcAddress(nt,"NtCreateThreadStateChange"); chState=(Ch)GetProcAddress(nt,"NtChangeThreadState"); dbgBreak=(u64)GetProcAddress(nt,"DbgBreakPoint");
  if(!crState||!chState){ printf("no thread state change API\n"); return 1; }
  CK(DebugCreate(__uuidof(IDebugClient5),(void**)&C)); C->QueryInterface(__uuidof(*K),(void**)&K); C->QueryInterface(__uuidof(*S),(void**)&S); C->QueryInterface(__uuidof(*O),(void**)&O); C->QueryInterface(__uuidof(*M),(void**)&M); C->QueryInterface(__uuidof(*A),(void**)&A); C->SetEventCallbacks(&ev);
  char dir[MAX_PATH]; GetModuleFileNameA(0,dir,MAX_PATH); *strrchr(dir,'\\')=0; S->SetSymbolPath(dir); K->AddEngineOptions(DEBUG_ENGOPT_INITIAL_BREAK); CK(C->AttachProcess(0,pid,DEBUG_ATTACH_DEFAULT)); CK(waitEv(5000)); C->AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT); S->Reload("/f ce.exe");
  bpAddr=sym("ce!HotBp"); K->Execute(0,"bp ce!HotBp",0); bpLive=true; if(mode=="calls_sxd") CK(K->Execute(0,"sxd bpe; sxd av",0)); long h0=hot(); go();
  if(mode=="noymm") restoreYmm=false;
  if(mode=="plain"){ for(int i=0;i<500&&hit(3000);++i) go(); }
  else if(mode=="calls"||mode=="calls_sxd"||mode=="leak"||mode=="noymm"){ struct T{const char* n; std::vector<Arg> a; int kind; double want; int st;}; u64 pi=sym("ce!g_hot"); (void)pi;
    u64 seven=(u64)VirtualAllocEx(hp,0,4096,MEM_COMMIT,PAGE_READWRITE); int sv=7; WriteProcessMemory(hp,(void*)seven,&sv,4,0);
    std::vector<T> ts={{"Twice",{I(21)},0,42,1},{"Mix",{I(1),F64(2.5),I(seven),F32(0.25f)},1,10.75,1},{"DirtyAll",{},0,7,1},{"ThrowCatch",{},0,13,1},{"ThrowOut",{I(1)},0,0,2},{"Av",{I(0)},0,0,2},{"Brk",{I(1)},0,0,2},{"HitsBp",{},0,17,1},{"LockFn",{},0,11,1},{"SrwFn",{},0,12,1},{"Long",{I(50)},0,14,1}};
    if(mode=="noymm") ts={{"DirtyAll",{},0,7,1}};
    if(mode=="leak") ts={{"AvLock",{I(0)},0,0,2}}; for(auto& t:ts){ u64 f=sym((std::string("ce!")+t.n).c_str()); int ok=0,n=0; double sum=0,mx=0; excLog.clear(); int g0=grace,sk=skipped; std::string bad; int N=strcmp(t.n,"Long")?40:5;
      for(;n<N&&hit(3000);++n){ Res r=run(f,t.a,100,3000); double got=t.kind?r.xmm:(double)(int)r.rax; bool good=r.status==t.st&&(t.st==2||got==t.want); ok+=good; if(!good&&bad.empty()){ char b[99]; sprintf_s(b," first bad: status %d value %g",r.status,got); bad=b; } sum+=r.ms; if(r.ms>mx)mx=r.ms; go(); }
      printf("%-11s %d/%d ok  avg %.1f ms max %.1f ms  thawed %d  bp hits skipped in call %d  exceptions [%.60s]%s\n",t.n,ok,n,n?sum/n:0,mx,grace-g0,skipped-sk,excLog.c_str(),bad.c_str()); } }
  else if(mode=="late"){ hit(3000); Res r=run(sym("ce!Long"),{I(2000)},100,500); printf("%8.0f call status %d after %.0f ms (3 = still running)\n",now(),r.status,r.ms); if(stoppedAtCap) go(); nextSlot=1; int n=0; double e=now()+3000; while(now()<e&&hit(1000)){ ++n; go(); } printf("%8.0f %d other hits meanwhile\n",now(),n); }
  else if(mode=="late_detach"){ hit(3000); Res r=run(sym("ce!Long"),{I(3000)},100,500); printf("%8.0f call status %d, detaching with it in flight\n",now(),r.status); if(!stoppedAtCap){ K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); waitEv(2000);} K->Execute(0,"bc *",0); bpLive=false; go(); double e=now()+300; while(now()<e){ if(waitEv(100)==S_OK) go(); } CK(C->DetachProcesses()); printf("%8.0f detached\n",now()); return 0; }
  else if(mode=="kill"){ hit(3000); std::thread([]{ Sleep(300); printf("%8.0f killing the debugger with the other threads frozen\n",now()); TerminateProcess(GetCurrentProcess(),77); }).detach(); Res r=run(sym("ce!Long"),{I(2000)},5000,6000); }
  else if(mode=="kill_control"){ for(int i=0;i<50&&hit(3000);++i) go(); printf("killing the debugger, breakpoint armed, no call made\n"); waitEv(5); TerminateProcess(GetCurrentProcess(),77); }
  else if(mode=="kill_nobp"){ hit(3000); K->Execute(0,"bc *",0); bpLive=false; std::thread([]{ Sleep(300); printf("%8.0f killing the debugger mid-call, others frozen, no breakpoint in memory\n",now()); TerminateProcess(GetCurrentProcess(),77); }).detach(); Res r=run(sym("ce!Long"),{I(2000)},5000,6000); printf("unexpected return %d\n",r.status); }
  else if(mode=="latehit"||mode=="latehit_nofix"||mode=="latehit_sxd"){ fixLate=mode=="latehit"; if(mode=="latehit_sxd") CK(K->Execute(0,"sxd bpe",0)); int froze=0,rounds=0; for(;rounds<60;++rounds){ if(!bpLive){ K->Execute(0,"bp ce!HotBp",0); bpLive=true; go(); } for(int i=0;i<30&&hit(1000);++i) go(); if(!hit(1000)) break; K->Execute(0,"bc *",0); bpLive=false; go(); long a=hot(); double e=now()+250; HRESULT h=S_FALSE; while(now()<e){ h=waitEv(50); if(h==S_OK&&(fixLate||why!=7)) go(); if(h==S_OK&&why==7) { Sleep(200); break; } } long b=hot(); if(b-a<10) { ++froze; go(); } (void)h; { std::thread w([]{ Sleep(30); K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); }); for(int q=0;q<20;++q){ if(waitEv(500)==S_OK){ if(why==3) break; go(); } } w.join(); } }
    printf("%d rounds of clearing: late hits %d, resumed by the wait loop %d, target found stopped %d\n",rounds,late,lateStops,froze); }
  else if(mode=="tmo"){ K->Execute(0,"bc *",0); bpLive=false; waitEv(1); 
    auto ask=[&](const char* label,int prior){ go(); for(int i=0;i<prior;++i) waitEv(100); int b0=breakins; double t0=now(); std::thread w([]{ Sleep(200); HRESULT h=K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); if(h) printf("SetInterrupt %#lx\n",h); }); HRESULT h=waitEv(3000); double ms=now()-t0; w.join(); printf("%-34s wait %#lx why %d break-in %s after %.0f ms",label,h,why,breakins>b0?"yes":"NO",ms);
      ULONG st=0; K->GetExecutionStatus(&st); printf(" status %lu",st); if(h!=S_OK&&!goAfterTimeout){ int n=0; while(n<5){ ++n; K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); if(waitEv(1000)==S_OK) break; } printf(" | retry: why %d after %d more",why,n); } printf("\n"); };
    goAfterTimeout=true; for(int r=0;r<4;++r){ ask("no timeout before the interrupt",0); ask("1 timeout before",1); ask("5 timeouts before",5); } }
  else if(mode=="early"){ K->Execute(0,"bc *",0); bpLive=false; waitEv(1); goAfterTimeout=true; CK(K->Execute(0,"sxd bpe",0));
    // stop first, then: go, interrupt at a chosen moment around the start of WaitForEvent, resend every 300 ms
    K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); waitEv(2000);
    auto one=[&](int us){ go(); int b0=breakins; std::atomic<int> sent{0}; std::atomic<bool> done{false}; double t0=now(); HANDLE gate=CreateEvent(0,1,0,0);
      if(us<0){ K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); sent=1; }
      std::thread w([&]{ WaitForSingleObject(gate,INFINITE); if(us>=0){ double e=now()+us/1000.0; while(now()<e); K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); sent=1; } for(int q=0;q<10&&!done;++q){ for(int z=0;z<30&&!done;++z) Sleep(10); if(!done){ K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); ++sent; } } });
      SetEvent(gate); HRESULT h=K->WaitForEvent(0,INFINITE); done=true; double ms=now()-t0; w.join(); (void)h; int extra=0; go(); while(K->WaitForEvent(0,60)==S_OK){ ++extra; go(); } K->SetExecutionStatus(DEBUG_STATUS_GO); K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); std::thread x([]{Sleep(30);K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);}); K->WaitForEvent(0,3000); x.join(); go(); while(K->WaitForEvent(0,60)==S_OK) go(); K->SetExecutionStatus(DEBUG_STATUS_GO); std::thread y([]{Sleep(30);K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE);}); K->WaitForEvent(0,3000); y.join(); (void)b0; return std::make_pair(sent.load(),ms); };
    for(int us:{-1,0,2,5,10,20,50,100,300}){ int lost=0,n=20; double mx=0; int mxs=0; for(int i=0;i<n;++i){ auto r=one(us); if(r.first>1) ++lost; if(r.second>mx)mx=r.second; if(r.first>mxs)mxs=r.first; } printf("interrupt %4d us after go: first one lost %d/%d, worst stop after %.0f ms with %d sent\n",us,lost,n,mx,mxs); } }
  else if(mode=="cb"){ cbFinish=true; CK(K->Execute(0,"sxd bpe",0)); int brk=0,other=0;
    for(int q=0;q<12;++q){ nextSlot=0; if(!hit(3000)) break; Res r=run(sym("ce!Long"),{I(700)},100,300); if(stoppedAtCap) go(); stoppedAtCap=false; int d0=cbDone; double e=now()+900; while(now()<e){ HRESULT h=waitEv(100); if(h==S_OK){ if(why==1) ++other; else ++brk; go(); } } if(cbDone==d0) printf("call %d never finished, status %d\n",q,r.status); }
    printf("finished in callback %d, hit again at once %d, other hits %d, unexplained stops %d\n",cbDone,rehits,other,brk); }
  else if(mode=="pause"){ hit(3000); std::thread([]{ Sleep(200); printf("%8.0f SetInterrupt\n",now()); K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); }).detach(); Res r=run(sym("ce!Long"),{I(800)},5000,6000); printf("%8.0f run returned status %d after %.0f ms (4 = break-in arrived)\n",now(),r.status,r.ms); go(); int n=0; double e=now()+1500; while(now()<e&&hit(1000)){++n;go();} printf("%8.0f %d hits after\n",now(),n); }
  else if(mode=="rewind"){ hit(3000); Res r=run(sym("ce!Never"),{},100,500); printf("%8.0f call status %d; rewinding the blocked thread\n",now(),r.status); if(!stoppedAtCap){ K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); waitEv(2000);} printf("%8.0f stopped, why %d\n",now(),why); Slot& s=slots[0]; ULONG id=0; O->GetThreadIdBySystemId(s.tid,&id); O->SetCurrentThreadId(id); DWORD t=s.tid; restoreCtx(s); go(); int n=0,same=0; double e=now()+2000; while(now()<e&&hit(1000)){ ++n; same+=hitTid==t; go(); } printf("%8.0f %d hits after, %d on the rewound thread (0 = it never came back)\n",now(),n,same); }
  if(why==9) return 3; K->SetInterrupt(DEBUG_INTERRUPT_ACTIVE); while(waitEv(2000)==S_OK&&why!=3){ if(why==2){Res r;finish(slots[lastSlot],r);} go(); }
  long h1=hot(); printf("stale OS contexts avoided %d, filter stops %d\n",stale,filterStops); printf("hits %d, target line runs %ld (+-4 in flight), other threads' hits ignored during calls %d, break-ins %d\n",hits,h1-h0,skippedOther,breakins); detach(); }
