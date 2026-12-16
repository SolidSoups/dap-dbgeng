# hammer.py <engine|windows> <ms> <seconds>: lines must keep coming while break-ins arrive all the time
import sys,os,subprocess,time
R=os.path.expanduser('~/src/dap-dbgeng/tools/unreal'); sys.path.insert(0,R); import dbgeng_short as s, engine_state as E, silence
how,ms,secs=sys.argv[1],sys.argv[2],int(sys.argv[3])
t=subprocess.Popen([R+'/steps/steps.exe','4','0','10'],stdout=subprocess.DEVNULL); time.sleep(.4)
os.environ['HAMMER_MS']=ms; os.environ['HAMMER_PID']=str(t.pid) if how=='windows' else '0'
d,_,tid=s.start(t.pid); n=0; begun=time.time(); res='ok'
try:
    d.request('setBreakpoints',{'source':{'path':os.path.abspath(R+'/steps/steps.cpp')},'breakpoints':[{'line':next(i for i,l in enumerate(open(R+'/steps/steps.cpp'),1) if l.rstrip().endswith('// NOISE LINE')),'logMessage':'LP {Count}'}]})
    first=d.request('continue',{'threadId':tid}); total=0; quiet=0; extra=0
    while time.time()-begun<secs:
        n=len(d.events); time.sleep(1); got=sum(o.startswith('LP') for o in d.outputs(n)); total+=got; quiet=0 if got else quiet+1
        if d.proc.poll() is None and any(e.get('event')=='stopped' for e in d.events[n:]):  # a hammer blow taken for a stop: go on
            extra+=1; quiet=0; d.request('continue',{'threadId':tid},timeout=10)
        if d.proc.poll() is not None: res=f'ADAPTER GONE {d.proc.poll():#x}'; break
        if quiet>=5:
            c=[r[0] for x in silence.threads(t.pid) if (r:=silence.registers(x))]; st=[e for e in d.events if e.get('event')=='stopped'][1:]; res=f'SILENT, '+E.state(d.proc)[0][:24]+f' first continue {first.get("success")} {first.get("message")} stops {sum(e.get("event")=="stopped" for e in d.events)} counts {c[:6]}'; break
    if d.proc.poll() is None:
        try: d.request('disconnect',{'terminateDebuggee':False},timeout=15)
        except Exception as x: res+=f' detach {x!r}'
        time.sleep(.7)
    c=[r[0] for x in silence.threads(t.pid) if (r:=silence.registers(x))] if t.poll() is None else 'target gone'
    print(how,ms,f'ms: {res} after {time.time()-begun:.0f} s, {total} lines, {extra} stops continued; after the detach {c}')
finally:
    t.kill(); d.proc.kill(); sys.stdout.flush(); os._exit(0)
