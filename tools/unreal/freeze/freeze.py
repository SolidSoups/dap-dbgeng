"""Pause, set a breakpoint, continue, over and over, on steps.exe (../steps/build.cmd): does the target always run again?
usage: python -I -X utf8 freeze.py <plain|call|none|two|twoplain> [rounds] [period ms] [threads] [gap s] [set|keep|other]
plain: a logpoint on the busy line, call: the same with a function call in it, none: no logpoint.
keep: don't touch the breakpoints during the pause, other: edit another one than the logpoint. DAPDBGENG picks the adapter; run it in an empty folder, the adapter's
log goes there. Ends at the first frozen target with the state of every thread; the exit code is 1 then."""
import json
import os
import random
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s
import engine_state
import silence

mode, rounds, period, threads, gap, edit = (sys.argv[1:] + ["plain", "200", "16", "4", "0.3", "set"][len(sys.argv) - 1:])[:6]
CPP = os.path.abspath(os.path.join(HERE, "..", "steps", "steps.cpp"))
LINES = open(CPP).read().splitlines()
line = lambda mark: next(i for i, t in enumerate(LINES, 1) if t.rstrip().endswith("// " + mark))
LOG = {"plain": [{"line": line("NOISE LINE"), "logMessage": "LP {Count}"}],
       "call": [{"line": line("NOISE LINE"), "logMessage": "LP {Twice(Count)}"}], "none": [],
       "two": [{"line": line("NOISE LINE"), "logMessage": "LP {Count}"}, {"line": line("DEEP LINE"), "logMessage": "LP deep {Twice(Count)}"}],
       "twoplain": [{"line": line("NOISE LINE"), "logMessage": "LP {Count}"}, {"line": line("DEEP LINE"), "logMessage": "LP deep {Count}"}]}[mode]
FAR = {"line": line("TRAP LINE")}  # never reached
target = subprocess.Popen([os.path.join(HERE, "..", "steps", "steps.exe"), threads, period, "10"], stdout=subprocess.DEVNULL)
time.sleep(0.4)
d, _, tid = s.start(target.pid)


def save():
    with d.cv:
        m = [{"at": a, "request": c, "arguments": g} for a, _, c, g in d.sent] + d.events[-3000:]
    with open("dap.jsonl", "w", encoding="utf-8") as f:
        f.writelines(json.dumps(x) + "\n" for x in sorted(m, key=lambda x: x["at"]))


def end(code):
    try:
        r = d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    except Exception as x:
        r = {"success": f"no, {x!r}, adapter exit {d.proc.poll()}"}
    time.sleep(1)
    left = silence.report(target.pid, d.proc, ".") if target.poll() is None else [f"target gone, exit {target.poll()}"]
    stuck = [x for x in left if "suspend count" in x and "suspend count 0" not in x]
    print("detach", r.get("success"), "- threads still suspended after it:", len(stuck), "" if target.poll() is None else left[-1])
    target.kill()
    d.proc.kill()
    sys.stdout.flush()
    os._exit(code)


deadline = threading.Timer(60 + int(rounds) * (float(gap) * 2 + 0.6), lambda: (print("DEADLINE"), save(), end(2)))
deadline.daemon = True
deadline.start()


def put(*more):
    r = d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": LOG + list(more)}, timeout=20)
    assert r.get("success"), r


def cpu():
    total = 0
    for t in silence.threads(target.pid):
        h = silence.k.OpenThread(0x40, False, t)
        if h:
            total += silence.cpu(h)
            silence.k.CloseHandle(h)
    return total


def suspended():
    """Threads suspended in every one of 20 looks: the engine suspends them itself for moments."""
    least = {}
    for _ in range(20):
        for t in silence.threads(target.pid):
            h = silence.k.OpenThread(0x42, False, t)
            if h:
                n = silence.k.SuspendThread(h)
                silence.k.ResumeThread(h)
                silence.k.CloseHandle(h)
                least[t] = min(least.get(t, 99), n)
        time.sleep(0.02)
    return {hex(t): n for t, n in least.items() if n}


put()
d.request("continue", {"threadId": tid}, timeout=10)
middle = 0  # pauses that came while the engine stepped a thread past the logpoint
begun = time.time()


def broken(kind, x, tb):  # a dead adapter or a refused request: end like any failure, leave no program behind
    print(f"FAULT in a request: {x!r}; adapter exit {d.proc.poll()}", flush=True)
    sys.__excepthook__(kind, x, tb)
    save()
    end(1)


sys.excepthook = broken
for i in range(int(rounds)):
    time.sleep(random.uniform(0.5, 1.5) * float(gap))
    n = len(d.events)
    d.request("pause", {"threadId": tid}, timeout=10)
    e = d.wait_event("stopped", 8, n)
    if e is None:
        print(f"round {i}: the pause gave no stop, adapter exit {d.proc.poll()};", suspended(), flush=True)
        print(*engine_state.state(d.proc), sep="\n  ", flush=True)
        save()
        end(1)
    stack = d.request("stackTrace", {"threadId": e["body"].get("threadId") or tid, "startFrame": 0, "levels": 20}, timeout=20)
    stepping = {hex(t): x for t in silence.threads(target.pid) if (x := silence.registers(t)) and x[2]}
    middle += bool(stepping)
    time.sleep(random.uniform(0.5, 1.5) * float(gap))
    if edit == "set":
        put(*([FAR] if i % 2 == 0 else []))
    elif edit == "other":  # the logpoint a thread may stand on stays as it is
        r = d.request("setFunctionBreakpoints", {"breakpoints": [{"name": "steps!CrashThread"}] if i % 2 == 0 else []}, timeout=20)
        assert r.get("success"), r
    n = len(d.events)
    d.request("continue", {"threadId": e["body"].get("threadId") or tid}, timeout=10)
    t = time.time()
    running = False
    while time.time() - t < 4 and not running:
        time.sleep(0.02)
        running = any(o.startswith("LP") for o in d.outputs(n)) if LOG else not suspended()
    if not running:
        print(f"round {i}, {time.time() - begun:.0f} s: FROZEN after continue; in the middle of a step at the pause: {stepping}; suspended:", suspended(), flush=True)
        print(*engine_state.state(d.proc), sep="\n  ", flush=True)
        print(*silence.report(target.pid, d.proc, "."), sep="\n  ", flush=True)
        save()
        end(1)
print(f"{rounds} rounds in {time.time() - begun:.0f} s, {mode}, {edit}: never frozen; {middle} pauses in the middle of a step; lines {sum(o.startswith('LP') for o in d.outputs(0))}")
end(0)
