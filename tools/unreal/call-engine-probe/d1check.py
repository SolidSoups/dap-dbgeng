"""D1 check on the shipped adapter: after a late hit is 'continued', does the target really keep running?"""
import os, subprocess, sys, time, ctypes
sys.path.insert(0, r"C:\Users\elima\src\dap-dbgeng\tools\unreal")
import dbgeng_probe as p, dbgeng_short as s
HERE=os.path.dirname(os.path.abspath(__file__)); SRC=os.path.join(HERE,"ce.cpp"); ERR=os.path.join(os.getcwd(),"dbgeng_stderr.txt")
def ticks():
    L=[l for l in open(os.path.join(HERE,"t_d1.txt"),errors="replace") if l.startswith("t")]
    return len(L), (L[-1].strip() if L else "")
def timed(*a,**k):
    t0=time.time(); r=d.request(*a,**k); dt=time.time()-t0
    if dt>2: print(f"   SLOW {a[0]} {dt:.1f}s answered={bool(r) and r.get('success')}",flush=True)
    return r
def late(): return sum(" late-hit " in l for l in open(ERR,encoding="utf-8",errors="replace"))
open(ERR,"w").close(); out=open(os.path.join(HERE,"t_d1.txt"),"w")
t=subprocess.Popen([os.path.join(HERE,"ce.exe"),"1"],stdout=out); time.sleep(1)
d,h,tid=s.start(t.pid); d.request("continue",{"threadId":tid},timeout=10)
frozen=0
for i in range(12):
    n=len(d.events)
    timed("setBreakpoints",{"source":{"path":SRC},"breakpoints":[{"line":30,"logMessage":"LP"}]},timeout=20); time.sleep(.7)
    l0=late(); r=timed("setBreakpoints",{"source":{"path":SRC},"breakpoints":[]},timeout=20); time.sleep(.5)
    a,_=ticks(); time.sleep(2.5); b,last=ticks(); got=late()-l0
    st=[e["body"].get("description") for e in d.events[n:] if e.get("event")=="stopped"]
    print(f"round {i}: late hits {got}, target prints in 2.5 s: {b-a} {'  <-- TARGET STOPPED, NO STOP REPORTED' if b==a and not st else ''} stops {st} | {last}",flush=True)
    if b==a:
        frozen+=1; break
print("FROZEN" if frozen else "never frozen")
if frozen:
    how=sys.argv[1] if len(sys.argv)>1 else "disconnect"; n=len(d.events)
    try:
        t0=time.time(); r=d.request("pause" if how=="pause" else "disconnect",{"threadId":tid} if how=="pause" else {"terminateDebuggee":False},timeout=15)
        print(f"rescue by {how}: answered {bool(r)} in {time.time()-t0:.1f}s ok={(r or {}).get('success')}",flush=True)
        if how=="pause":
            e=d.wait_event("stopped",5,n); print("  stopped event:",e and e["body"].get("description"))
            if e: d.request("continue",{"threadId":e["body"].get("threadId")},timeout=10)
    except Exception as e: print("rescue failed:",repr(e))
    a,_=ticks(); time.sleep(3); b,_=ticks(); print(f"  target prints in 3 s after {how}: {b-a}, exit {t.poll()}",flush=True)
try: s.finish(d,t.pid)
except Exception as e: print("finish",e)
t.kill()
