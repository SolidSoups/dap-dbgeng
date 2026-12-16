"""Does a logpoint print every hit once? Counted against the program's own counters, on steps.exe (build.cmd).
usage: python -I -X utf8 repeats.py <free|step|pause> [seconds]
Two lines are logged, each run by one thread: NOISE LINE (its Count is in a register) and LOOP LINE, whose counter is only
in memory, so every hit has the same registers. free: the target just runs; step: the main thread is stepped over, in and
out at a person's pace; pause: paused and continued. Prints hits, repeated and missing numbers per line; both must be 0.
DAPDBGENG=<exe> picks another adapter."""
import os
import random
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if os.path.getmtime(os.path.join(HERE, "steps.exe")) < os.path.getmtime(os.path.join(HERE, "steps.cpp")):
    sys.exit("steps.exe is older than steps.cpp: run build.cmd")
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "steps.cpp")
L = {}
for number, text in enumerate(open(CPP), 1):
    if "// " in text and text.rstrip().endswith("LINE"):
        L[text.split("// ")[1].strip()] = number


def main():
    mode, seconds = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 30
    t = subprocess.Popen([os.path.join(HERE, "steps.exe"), "1", "8", "10", "loop"], stdout=subprocess.DEVNULL)
    d = None

    def deadline():
        print(mode, "DEADLINE", flush=True)
        if d:
            d.proc.kill()
        t.kill()
        os._exit(2)

    timer = threading.Timer(seconds + 40, deadline)
    timer.daemon = True
    timer.start()
    time.sleep(0.4)
    d, _, tid = s.start(t.pid)
    logs = [{"line": L["NOISE LINE"], "logMessage": "NOISE {Count}"}, {"line": L["LOOP LINE"], "logMessage": "LOOP {g_loop}"}]
    stop_at = [{"line": L["STEP LINE"]}] if mode == "step" else []
    r = d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": logs + stop_at})
    assert all(b["verified"] for b in r["body"]["breakpoints"]), r
    random.seed(3)
    steps = 0
    n = len(d.events)
    d.request("continue", {"threadId": tid})
    end = time.time() + seconds
    while time.time() < end:
        if mode == "free":
            time.sleep(0.5)
            continue
        if mode == "pause":
            time.sleep(random.uniform(0.1, 0.5))
            n = len(d.events)
            d.request("pause", {"threadId": tid})
        e = d.wait_event("stopped", 10, n)
        if not e:
            print(mode, "no stop")
            break
        tid = e["body"]["threadId"]
        if mode == "step":
            for command in random.choice([["next"], ["next", "next"], ["stepIn", "stepOut"]]):
                time.sleep(random.uniform(0.02, 0.2))
                n = len(d.events)
                d.request(command, {"threadId": tid})
                e = d.wait_event("stopped", 5, n)
                steps += 1
                if not e or e["body"]["reason"] != "step":
                    print(mode, "step went wrong:", e and e["body"]["reason"])
        time.sleep(random.uniform(0.02, 0.2))
        n = len(d.events)
        d.request("continue", {"threadId": tid})
    lines = [o for o in d.outputs(0) if o.startswith(("NOISE", "LOOP"))]
    d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    time.sleep(0.5)
    alive = t.poll() is None
    for what in ("NOISE", "LOOP"):
        values = [int(o.split()[1]) for o in lines if o.startswith(what)]
        steps_between = [b - a for a, b in zip(values, values[1:])]
        print(f"{mode} {what}: {len(values)} hits, {sum(x == 0 for x in steps_between)} repeated, "
              f"{sum(x - 1 for x in steps_between if x > 1)} missing")
    print(f"{mode}: {steps} steps, target {'alive' if alive else 'DEAD'}", flush=True)
    timer.cancel()
    t.kill()


main()
