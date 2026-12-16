"""A pause whose break-in fails must answer an error, and no hit may be held back afterwards. On clearhit.exe, with an adapter built
after addfail.py. usage: python -I -X utf8 failed_break_in.py     (DAPDBGENG=<exe>; run it in an empty folder)
The logpoint is in a tight loop with equal registers, so a break-in that still counted would show as missing passes."""
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "clearhit.cpp")
line = next(i for i, t in enumerate(open(CPP), 1) if t.rstrip().endswith("// A LINE"))
target = subprocess.Popen([os.path.join(HERE, "clearhit.exe"), "0", "10", "2"])
timer = threading.Timer(90, lambda: (print("DEADLINE", flush=True), target.kill(), os._exit(2)))
timer.daemon = True
timer.start()
time.sleep(0.4)
d, _, tid = s.start(target.pid)
d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": line, "logMessage": "A {g_pass}"}]}, timeout=20)
d.request("continue", {"threadId": tid}, timeout=10)
time.sleep(1)
failed = claimed = held = 0
fewest, message = 10**9, "-"
for i in range(40):
    open("failbreak", "w").close()
    n = len(d.events)
    r = d.request("pause", {"threadId": tid}, timeout=10)
    os.rename("failbreak", "failbreak.off") if not os.path.exists("failbreak.off") else os.replace("failbreak", "failbreak.off")
    if r.get("success"):  # it came during a hit and took over that stop: no break-in needed
        claimed += 1
        assert d.wait_event("stopped", 10, n), "no stop"
        d.request("continue", {"threadId": tid}, timeout=10)
    else:
        failed += 1
        message = r.get("message") or str(r.get("body"))[:150]
        n = len(d.events)
        time.sleep(0.3)
        values = [int(o.split()[1]) for o in d.outputs(n) if o.startswith("A ")]
        held += sum(b - a - 1 for a, b in zip(values, values[1:]) if b > a)
        fewest = min(fewest, len(values))
    time.sleep(0.05)
n = len(d.events)
ok = d.request("pause", {"threadId": tid}, timeout=10).get("success") and bool(d.wait_event("stopped", 10, n))
print(f"{failed} pauses failed ({message}), {claimed} took over a hit; after a failure: {held} passes missing, at least {fewest} lines in 0.3 s; "
      f"a working pause afterwards: {ok}")
print("RESULT", "PASS" if failed and not held and fewest > 20 and ok else "FAIL", flush=True)
d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
timer.cancel()
target.kill()
