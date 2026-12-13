"""Memory guard: unqualified lookups stay cheap; a runaway symbol load is aborted.

usage: dbgeng_memory.py <pid> [soft_mb] [cap_mb]
Adapter stderr goes to dbgeng_stderr.txt (watchdog log lines).
"""
import os
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dbgeng_probe as p
import dbgeng_short as s

pid = int(sys.argv[1])
if len(sys.argv) > 2:
    os.environ["DAPDBGENG_MEMORY_SOFT_MB"] = sys.argv[2]
if len(sys.argv) > 3:
    os.environ["DAPDBGENG_MEMORY_CAP_MB"] = sys.argv[3]
say = s.say


def evaluate(d, h, expr, context, frame, timeout=120):
    t = time.time()
    r = d.request("evaluate", {"expression": expr, "context": context, "frameId": frame}, timeout=timeout)
    b = r.get("body") or {}
    msg = b.get("result") or (b.get("error") or {}).get("format", "")
    say(f"  {context} {expr!r}: ok={r.get('success')} in {time.time() - t:.1f}s -> {p.short(msg, 100)}; adapter {p.private_gb(h):.2f} GB")


d, h, tid = s.start(pid)
try:
    d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE}]}, timeout=60)
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    st = d.wait_event("stopped", 15, n)
    d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": []}, timeout=20)
    tid = st["body"]["threadId"]
    frame = d.request("stackTrace", {"threadId": tid, "levels": 1}, timeout=30)["body"]["stackFrames"][0]["id"]
    say("== A: unqualified names whose module has no symbols loaded")
    evaluate(d, h, "GWorld", "watch", frame)
    evaluate(d, h, "g", "hover", frame)
    evaluate(d, h, "UnrealEditor_Engine!GWorld", "watch", frame)
    say("== B: ld * (every module's symbols); the watchdog should abort it")
    peak = [0.0]
    done = threading.Event()

    def sample():
        while not done.is_set():
            peak[0] = max(peak[0], p.private_gb(h))
            time.sleep(0.25)

    threading.Thread(target=sample, daemon=True).start()
    t = time.time()
    r = d.request("evaluate", {"expression": "ld *", "context": "repl"}, timeout=600)
    done.set()
    say(f"  ld * returned ok={r.get('success')} in {time.time() - t:.1f}s, peak {peak[0]:.2f} GB, now {p.private_gb(h):.2f} GB")
    evaluate(d, h, "TickType", "hover", frame)
    say(f"  after next request: adapter {p.private_gb(h):.2f} GB")
finally:
    s.finish(d, pid)
    log = open("dbgeng_stderr.txt", "rb").read().decode("utf-8", "replace")
    for line in log.splitlines():
        if "Memory cap" in line or "soft limit" in line:
            say("  log:", line[-160:])
