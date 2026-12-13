"""Data model path: locals, expansion, hover and watch with natvis applied.

usage: dbgeng_model.py <pid> [adapter.exe]
Stops once at the Slate test line, reads values, then detaches.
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


def timed(d, cmd, args, timeout=30):
    t = time.time()
    r = d.request(cmd, args, timeout=timeout)
    return r, time.time() - t


def show_vars(d, h, ref, label, limit=12):
    r, dt = timed(d, "variables", {"variablesReference": ref})
    vs = (r.get("body") or {}).get("variables", [])
    say(f"  {label}: ok={r.get('success')} {len(vs)} vars in {dt:.1f}s, adapter {p.private_gb(h):.2f} GB {p.short(r.get('message', ''), 120)}")
    for v in vs[:limit]:
        say(f"    {v['name']} = {p.short(v.get('value', ''), 90)}  [{p.short(v.get('type', ''), 50)}] ref={v.get('variablesReference')}")
    return vs


def evaluate(d, h, expr, context, frame):
    r, dt = timed(d, "evaluate", {"expression": expr, "context": context, "frameId": frame})
    b = r.get("body") or {}
    msg = b.get("result") or (b.get("error") or {}).get("format", "")
    say(f"  {context} {expr!r}: ok={r.get('success')} in {dt:.1f}s -> {p.short(msg, 120)} [{b.get('type', '')}] ref={b.get('variablesReference')}")
    return b


d, h, tid = s.start(pid)
try:
    r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE}]}, timeout=60)
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    st = d.wait_event("stopped", 15, n)
    say(f"  stopped at breakpoint: {bool(st)}")
    if st:
        tid = st["body"]["threadId"]
        frames = d.request("stackTrace", {"threadId": tid, "levels": 3}, timeout=30)["body"]["stackFrames"]
        frame = frames[0]["id"]
        after_stop = len(d.events)
        say(f"  frame 0: {frames[0]['name']}")
        r, dt = timed(d, "scopes", {"frameId": frame}, timeout=60)
        scopes = r["body"]["scopes"]
        say(f"  scopes in {dt:.1f}s, adapter {p.private_gb(h):.2f} GB")
        locals_ = show_vars(d, h, scopes[0]["variablesReference"], "locals")
        for v in locals_:
            if v.get("variablesReference"):
                kids = show_vars(d, h, v["variablesReference"], f"expand {v['name']}", 8)
                for k in kids:
                    if k["name"] == "SlateWindows" and k.get("variablesReference"):
                        show_vars(d, h, k["variablesReference"], "expand SlateWindows", 6)
                break
        evaluate(d, h, "TickType", "hover", frame)
        evaluate(d, h, "g", "hover", frame)  # must fail, not resume the target
        b = evaluate(d, h, "UnrealEditor_Core!GEngineIni", "watch", frame)
        b = evaluate(d, h, "this->SlateWindows", "watch", frame)
        if b.get("variablesReference"):
            show_vars(d, h, b["variablesReference"], "watch SlateWindows children", 6)
        say(f"  still stopped after hovers (no continued event): {not any(e.get('event') == 'continued' for e in d.events[after_stop:])}")
    d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": []}, timeout=20)
finally:
    s.finish(d, pid)  # always detach: a crashed script must not leave the adapter to clean up
