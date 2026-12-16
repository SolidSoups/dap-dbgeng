"""Does a hit count stay right when the target is paused meanwhile? On clearhit.exe (build.cmd).
usage: python -I -X utf8 hitcount.py [rounds] [count] [period ms] [idle threads] [busy threads] [thread start ms] [spin|core]
Each round sets a breakpoint that must stop at its <count>th hit, pauses and continues 3 times on the way, and compares the program's own
counter at the stop. DAPDBGENG=<exe> picks another adapter."""
import os
import random
import re
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

args = sys.argv[1:] + ["20", "60", "1", "70", "4", "0", "spin"][len(sys.argv) - 1:]
CPP = os.path.join(HERE, "clearhit.cpp")
line = next(i for i, t in enumerate(open(CPP), 1) if t.rstrip().endswith("// B LINE"))
target = subprocess.Popen([os.path.join(HERE, "clearhit.exe"), *args[2:7]])
timer = threading.Timer(30 + int(args[0]) * 6, lambda: (print("DEADLINE", flush=True), target.kill(), os._exit(2)))
timer.daemon = True
timer.start()
time.sleep(0.4)
d, _, tid = s.start(target.pid)


def passes():
    r = d.request("evaluate", {"expression": "?? clearhit!g_pass", "context": "repl"}, timeout=20)
    return int(re.search(r"0n(\d+)", str(r["body"]["result"]))[1])


off = []
for i in range(int(args[0])):
    r = d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": line, "hitCondition": args[1]}]}, timeout=20)
    assert r.get("success"), r
    first, pauses, why = passes(), 0, None
    while why != "breakpoint":
        n = len(d.events)
        d.request("continue", {"threadId": tid}, timeout=10)
        if pauses < 3 and not d.wait_event("stopped", random.uniform(0.02, 0.15), n):
            pauses += 1
            d.request("pause", {"threadId": tid}, timeout=10)
        e = d.wait_event("stopped", 20, n)
        assert e, "no stop"
        tid, why = e["body"].get("threadId") or tid, e["body"]["reason"]
    off.append((passes() - first - int(args[1]), pauses))
print(f"stops off by (passes, after how many pauses): {off}")
print(f"{sum(abs(x) > 1 for x, _ in off)} of {len(off)} wrong")
d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
timer.cancel()
target.kill()
