"""DAP-level conditions and logpoints against the patched adapter.

usage: dbgeng_patched.py <pid> <adapter.exe>
"""
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_probe as p
import dbgeng_short as s

pid, p.ADAPTER = int(sys.argv[1]), sys.argv[2]
say = s.say


def set_bp(d, **bp):
    t = time.time()
    r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [dict(line=p.SLATE_LINE, **bp)] if bp else []}, timeout=20)
    b = (r.get("body") or {}).get("breakpoints", [{}])
    say(f"  setBreakpoints {bp}: ok={r.get('success')} verified={b[0].get('verified') if b else None} in {time.time() - t:.1f}s {p.short(b[0].get('message', '') if b else r.get('message', ''), 120)}")


def run(d, h, tid, secs):
    """Continue for up to secs; return (stopped thread or None, log lines)."""
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    t = time.time()
    st = d.wait_event("stopped", secs, n)
    outs = "".join(d.outputs(n))
    lines = [l for l in outs.splitlines() if l.startswith("LP ")]
    say(f"  ran {time.time() - t:.1f}s: stopped={bool(st)}, {len(lines)} log lines, adapter {p.private_gb(h):.2f} GB, editor alive={p.alive(pid)}")
    if lines:
        say(f"    first: {lines[0]!r}  last: {lines[-1]!r}")
    if st:
        return st["body"].get("threadId"), lines
    return s.pause(d, tid), lines


d, h, tid = s.start(pid)
say("== condition never true")
set_bp(d, condition="(int)TickType == 99")
tid, _ = run(d, h, tid, 6)
say("== condition true")
set_bp(d, condition="(int)TickType != 99")
tid, _ = run(d, h, tid, 6)
say("== logpoint")
set_bp(d, logMessage="LP TickType={TickType} n={(int)TickType}")
tid, lines = run(d, h, tid, 5)
say(f"  rate ~{len(lines) / 5:.1f} hits/s")
say("== logpoint with never-true condition")
set_bp(d, logMessage="LP should not print", condition="(int)TickType == 99")
tid, _ = run(d, h, tid, 4)
set_bp(d)
s.finish(d, pid)
