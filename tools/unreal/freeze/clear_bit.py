# clear_bit.py <keep|clear|step|fail>: clears dbgeng's "suspended" bit in my own adapter during a stop, then continues: same picture as the natural freeze?
import sys,os,subprocess,time,ctypes as C
R=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..'); sys.path.insert(0,R); import dbgeng_short as s, engine_state as E, silence
from ctypes import wintypes as W
clear=sys.argv[1]!='keep'; fail=sys.argv[1]=='fail'  # fail: makes WaitForEvent fail instead (g_EngStatus bit 0x10)
t=subprocess.Popen([R+'/steps/steps.exe','4','16','10'],stdout=subprocess.DEVNULL); time.sleep(.4)
d,_,tid=s.start(t.pid)
def counts(): return [silence.registers(x)[0] for x in silence.threads(t.pid) if silence.registers(x)]
try:
    d.request('setBreakpoints',{'source':{'path':os.path.abspath(R+'/steps/steps.cpp')},'breakpoints':[{'line':next(i for i,l in enumerate(open(R+'/steps/steps.cpp'),1) if l.rstrip().endswith('// NOISE LINE')),'logMessage':'LP {Count}'}]})
    if clear:
        p=C.WinDLL('psapi'); h=W.HANDLE(int(d.proc._handle)); m=(C.c_uint64*512)(); n=W.DWORD(); p.EnumProcessModules(h,m,C.sizeof(m),C.byref(n)); p.GetModuleFileNameExW.argtypes=[W.HANDLE,C.c_uint64,W.LPWSTR,W.DWORD]
        for x in m[:n.value//8]:
            b=C.create_unicode_buffer(300); p.GetModuleFileNameExW(h,x,b,300)
            if b.value.lower().endswith('\\dbgeng.dll'): a=x+E.RVAS['g_EngStatus']
        v=C.c_uint32(); E.k.ReadProcessMemory(h,a,C.byref(v),4,None); new=C.c_uint32(v.value|0x10 if fail else v.value&~2)
        k=C.WinDLL('kernel32'); k.WriteProcessMemory.argtypes=[W.HANDLE,C.c_uint64,C.c_void_p,C.c_size_t,C.c_void_p]; print('cleared the bit:',hex(v.value),'->',hex(new.value),bool(k.WriteProcessMemory(h,a,C.byref(new),4,None)))
    for step in ('first continue','pause + continue'):
        if fail:  # the adapter must say so, detach and end the session by itself
            d.request('continue',{'threadId':tid}); time.sleep(3)
            print([e['event']+' '+str((e.get('body') or {}).get('output','')) for e in d.events if e.get('event')=='terminated' or 'lost the target' in str(e.get('body'))],'adapter exit',d.proc.poll(),'counts',counts(),'target alive',t.poll() is None)
            break
        if step[0]=='p':
            n=len(d.events); d.request('pause',{'threadId':tid}); e=d.wait_event('stopped',8,n); print('pause gives a stop:',bool(e),counts())
        n=len(d.events); d.request('continue',{'threadId':tid}); time.sleep(1.5)
        print(step+': lines',sum(o.startswith('LP') for o in d.outputs(n)),'suspend counts',counts(),E.state(d.proc)[0][:30])
    cons=[e['body'].get('output') for e in d.events if e.get('event')=='output' and 'lost the target' in str(e['body'].get('output'))]; print('told:',cons,'terminated:',any(e.get('event')=='terminated' for e in d.events),'before the detach',counts())
    if sys.argv[1]=='step':  # one thread also has a single step pending, like the editor's game thread
        x=[y for y in silence.threads(t.pid) if silence.registers(y)][1]; k=silence.k; h=k.OpenThread(0x5A,False,x); b=C.create_string_buffer(1264); q=(C.addressof(b)+15)&~15
        C.c_uint32.from_address(q+0x30).value=0x100001; g=k.GetThreadContext(W.HANDLE(h),C.c_void_p(q)); C.c_uint32.from_address(q+0x44).value|=0x100; print('step flag set on a thread:',bool(g and k.SetThreadContext(W.HANDLE(h),C.c_void_p(q))),silence.registers(x)); k.CloseHandle(h)
    print('detach',d.request('disconnect',{'terminateDebuggee':False},timeout=15).get('success')); time.sleep(3); print('after the detach',counts(),'alive',t.poll() is None, 'step flags', sum(bool(r and r[2]) for r in map(silence.registers,silence.threads(t.pid))))
finally:
    t.kill(); d.proc.kill(); sys.stdout.flush(); os._exit(0)
