"""Short, isolated dap-dbgeng tests. One fresh adapter session per test.

usage: dbgeng_short.py <pid> detach|logpoint|condition
"""
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import gentle
import dbgeng_probe as p  # reuses the Dap client, memory sampler helpers

SLATE = p.SLATE
LINE = p.SLATE_LINE
LOC = "`UnrealEditor_Slate!SlateApplication.cpp:1631`"


def say(*a):
    print(*a, flush=True)


def start(pid):
    """Attach and return (dap, adapter handle, thread id) with the editor stopped at the attach break.
    Since commit 7934333 the adapter finishes the attach at the break-in and reports one stop."""
    d = p.Dap()
    h = int(d.proc._handle)
    d.request("initialize", {"adapterID": "dbgeng", "linesStartAt1": True, "columnsStartAt1": True, "pathFormat": "path"}, timeout=10)
    t = time.time()
    a = d.request("attach", {"processId": pid, "stopAtEntry": True, "dbgengPath": "C:/Windows/System32/dbgeng.dll"}, timeout=60)
    d.request("configurationDone", timeout=10)
    s = d.wait_event("stopped", 60, 0)
    say(f"  attach ok={a.get('success')} in {time.time() - t:.1f}s, stopped={bool(s)}, adapter {p.private_gb(h):.2f} GB")
    return d, h, (s or {}).get("body", {}).get("threadId")


def repl(d, cmd, timeout=20):
    n = len(d.events)
    t = time.time()
    r = d.request("evaluate", {"expression": cmd, "context": "repl"}, timeout=timeout)
    body = (r.get("body") or {}).get("result", r.get("message", ""))
    say(f"  > {cmd}\n    ok={r.get('success')} in {time.time() - t:.1f}s: {p.short(body, 200)} {[p.short(o, 120) for o in d.outputs(n)][:3]}")
    return r


def pause(d, tid):
    n = len(d.events)
    d.request("pause", {"threadId": tid}, timeout=10)
    s = d.wait_event("stopped", 10, n)
    return s["body"].get("threadId") if s else tid


def finish(d, pid):
    t = time.time()
    r = d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    say(f"  disconnect ok={r.get('success')} in {time.time() - t:.1f}s")
    if not r.get("success"):
        say("  adapter stuck; leaving it running so the editor is not killed with it")
        return
    d.proc.wait(10)
    time.sleep(3)
    say(f"  editor alive 3s after detach: {p.alive(pid)}")


def detach(pid):
    d, h, tid = start(pid)
    repl(d, "ld UnrealEditor_Slate", timeout=60)
    d.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": LINE}]}, timeout=20)
    for i in range(3):
        n = len(d.events)
        d.request("continue", {"threadId": tid}, timeout=10)
        s = d.wait_event("stopped", 10, n)
        if not s:
            say(f"  no stop {i + 1}")
            break
        tid = s["body"].get("threadId")
        st = d.request("stackTrace", {"threadId": tid, "levels": 1}, timeout=10)
        say(f"  stop {i + 1}: {st['body']['stackFrames'][0]['name'][:60]}")
    say(f"  adapter {p.private_gb(h):.2f} GB; detaching while stopped with a breakpoint set")
    finish(d, pid)


def logpoint(pid):
    d, h, tid = start(pid)
    repl(d, "ld UnrealEditor_Slate", timeout=60)
    repl(d, f'bp {LOC} ".printf \\"LP TickType=%d\\\\n\\", @@c++((int)TickType); gc"')
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    time.sleep(5)
    outs = "".join(d.outputs(n))
    stops = sum(e["event"] == "stopped" for e in d.events[n:])
    say(f"  5s running: {outs.count('LP TickType')} log lines, {stops} stops, editor alive={p.alive(pid)}")
    say(f"  sample: {p.short(outs, 200)!r}")
    tid = pause(d, tid)
    repl(d, "bc *")
    finish(d, pid)


def condition(pid):
    d, h, tid = start(pid)
    repl(d, "ld UnrealEditor_Slate", timeout=60)
    repl(d, f'bp /w "(int)TickType == 99" {LOC}')  # never true
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    s = d.wait_event("stopped", 6, n)
    say(f"  never-true: {'STOPPED (bad)' if s else 'no stop in 6s (good)'}, adapter {p.private_gb(h):.2f} GB")
    tid = s["body"].get("threadId") if s else pause(d, tid)
    repl(d, "bc *")
    repl(d, f'bp /w "(int)TickType == 2" {LOC}')  # true on the first hit last run
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    s = d.wait_event("stopped", 6, n)
    say(f"  true: {'stopped (good)' if s else 'NO STOP in 6s (bad)'}, adapter {p.private_gb(h):.2f} GB")
    tid = s["body"].get("threadId") if s else pause(d, tid)
    repl(d, "bc *")
    finish(d, pid)


if __name__ == "__main__":
    pid, test = int(sys.argv[1]), sys.argv[2]
    say(f"== {test}")
    {"detach": detach, "logpoint": logpoint, "condition": condition}[test](pid)
