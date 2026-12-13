"""Hit-count breakpoints on the Slate test line (hit every editor frame).

usage: dbgeng_hits.py <pid> [adapter.exe]
"""
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_probe as p
import dbgeng_short as s

pid = int(sys.argv[1])
if len(sys.argv) > 2:
    p.ADAPTER = sys.argv[2]
say = s.say


def set_bp(d, **bp):
    r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [dict(line=p.SLATE_LINE, **bp)] if bp else []}, timeout=60)
    b = ((r.get("body") or {}).get("breakpoints") or [{}])[0]
    say(f"  setBreakpoints {bp}: verified={b.get('verified')} {p.short(b.get('message', ''), 120)}")
    return b


def run(d, tid, secs):
    n = len(d.events)
    t = time.time()
    d.request("continue", {"threadId": tid}, timeout=10)
    st = d.wait_event("stopped", secs, n)
    lines = [l for l in "".join(d.outputs(n)).splitlines() if l.startswith("LP ")]
    say(f"  stopped={bool(st)} after {time.time() - t:.1f}s, {len(lines)} log lines {lines[:3]}")
    return (st["body"]["threadId"] if st else s.pause(d, tid)), st, lines


d, h, tid = s.start(pid)
try:
    say("== hitCondition '30': stop on the 30th hit only")
    set_bp(d, hitCondition="30")
    tid, st, _ = run(d, tid, 30)
    if st:
        r = d.request("evaluate", {"expression": "TickType", "context": "hover",
                                   "frameId": d.request("stackTrace", {"threadId": tid, "levels": 1}, timeout=30)["body"]["stackFrames"][0]["id"]}, timeout=30)
        say(f"  at stop: TickType = {(r.get('body') or {}).get('result')}")
        say("  continue: must not stop again (count is past 30)")
        tid, st, _ = run(d, tid, 5)
    say("== logpoint with hitCondition '% 10' for 5 s, and a plain logpoint for comparison")
    set_bp(d, logMessage="LP all")
    tid, _, all_lines = run(d, tid, 5)
    set_bp(d, logMessage="LP tenth", hitCondition="% 10")
    tid, _, tenth = run(d, tid, 5)
    say(f"  ratio {len(all_lines)}/{len(tenth)} (expect about 10)")
    say("== invalid hitCondition")
    set_bp(d, hitCondition="every other")
    set_bp(d)
finally:
    s.finish(d, pid)
