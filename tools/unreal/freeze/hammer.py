"""hammer.py <engine|adapter> <ms> <seconds> [period]: lines must keep coming while break-ins arrive all the time, from 1.5 s after the
attach. Needs a test adapter patched by addhammer.py (DAPDBGENG). Run in an empty folder. Exit code 0: never silent, no crash, target alive
and running after the detach."""
import os, subprocess, sys, threading, time
R = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, R)
import dbgeng_short as s, engine_state as E, silence
how, ms, secs = sys.argv[1], sys.argv[2], int(sys.argv[3])
os.environ["HAMMER_MS"], os.environ["HAMMER_HOW"] = ms, how
CPP = os.path.abspath(os.path.join(R, "steps", "steps.cpp"))
threading.Timer(secs + 60, lambda: (print(how, "DEADLINE", flush=True), os._exit(2))).start()
t = subprocess.Popen([os.path.join(R, "steps", "steps.exe"), "4", (sys.argv[4:] or ["0"])[0], "10"], stdout=subprocess.DEVNULL)
time.sleep(.4)
d, _, tid = s.start(t.pid)
counts = lambda: [r[0] for x in silence.threads(t.pid) if (r := silence.registers(x))]
line = next(i for i, l in enumerate(open(CPP), 1) if l.rstrip().endswith("// NOISE LINE"))
d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": line, "logMessage": "LP {Count}"}]})
d.request("continue", {"threadId": tid})
begun, res, total, quiet, extra = time.time(), "ok", 0, 0, 0
while time.time() - begun < secs:
    n = len(d.events)
    time.sleep(1)
    got = sum(o.startswith("LP") for o in d.outputs(n))
    total, quiet = total + got, 0 if got else quiet + 1
    if d.proc.poll() is not None:
        res = f"ADAPTER GONE {d.proc.poll():#x}"
        break
    if any(e.get("event") == "stopped" for e in d.events[n:]):  # a blow taken for a stop: go on
        extra, quiet = extra + 1, 0
        d.request("continue", {"threadId": tid}, timeout=10)
    if quiet >= 5:
        res = f"SILENT {E.state(d.proc)[0][:24]} counts {counts()[:8]}"
        break
if d.proc.poll() is None:
    try:
        d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    except Exception as x:
        res += f" detach {x!r}"
time.sleep(1)
after = "target gone %s" % t.poll() if t.poll() is not None else "left suspended" if any(counts()) and any(counts()) and all(counts()) else "target runs"
log = open("dbgeng_stderr.txt", encoding="utf-8", errors="replace").read()
blows = log.count("] interrupt ") if how != "engine" else (log.count("hammer: ") * 100)
odd = [l[27:150] for l in log.splitlines() if "[warning]" in l or "[error]" in l]
print(f"{how} {ms} ms: {res} after {time.time() - begun:.0f} s, {total} lines, {blows} break-ins, {extra} stops continued; after the detach: {after}; odd lines {len(odd)} {odd[:2]}", flush=True)
os._exit(0 if res == "ok" and after == "target runs" else 1)
