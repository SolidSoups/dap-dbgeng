"""Stress test for the patched adapter against a live editor. Each phase runs in its own adapter session and
always detaches. After every phase it checks the editor is alive and still running (CPU time moving).

usage: python -I -X utf8 dbgeng_stress.py <pid> [phase ...]
phases: cycles stops burst bad unknownfile churn logpoint exits  (default, in that order; exits is last on purpose)
unknownfile hangs the adapter for minutes on builds before the 2026-12-13 fix: leave it out for those.
-X utf8 is needed: the bad phase prints Unicode and a cp1252 pipe crashes the script.
Never stop this script by killing its process tree: that kills the adapter too, and an editor stopped at a
breakpoint then crashes with 0x80000003 when it resumes.
"""
import ctypes
import ctypes.wintypes as wt
import statistics
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_probe as p
import dbgeng_short as s

say = s.say
pid = int(sys.argv[1])
results = []


def cpu_seconds(pid):
    h = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)
    if not h:
        return None
    c, e, k, u = (wt.FILETIME() for _ in range(4))
    ctypes.windll.kernel32.GetProcessTimes(h, *(ctypes.byref(x) for x in (c, e, k, u)))
    ctypes.windll.kernel32.CloseHandle(h)
    return sum((x.dwHighDateTime << 32 | x.dwLowDateTime) for x in (k, u)) / 1e7


def editor_running(secs=3):
    """Alive and ticking: a suspended editor burns no CPU."""
    a = cpu_seconds(pid)
    time.sleep(secs)
    b = cpu_seconds(pid)
    return a is not None and b is not None and p.alive(pid) and b - a > 0.05


def check(name, ok, detail=""):
    results.append((name, ok, detail))
    say(f"  [{'PASS' if ok else 'FAIL'}] {name} {detail}")


def stop_at_line(d, tid, timeout=15, **bp):
    d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [dict(line=p.SLATE_LINE, **bp)]}, timeout=60)
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    st = d.wait_event("stopped", timeout, n)
    return st["body"]["threadId"] if st else None


def clear_bps(d):
    return d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": []}, timeout=30)


def top_frame(d, tid, levels=1):
    r = d.request("stackTrace", {"threadId": tid, "levels": levels}, timeout=30)
    return r["body"]["stackFrames"] if r.get("success") else []


def session(fn):
    """Run one phase in a fresh adapter session; always detach."""
    say(f"\n== {fn.__name__}")
    t = time.time()
    d, h, tid = s.start(pid)
    peak = [p.private_gb(h)]
    try:
        fn(d, h, tid, peak)
    except Exception as ex:  # report and keep going: the editor must still be detached
        check(f"{fn.__name__}: no exception", False, repr(ex))
    finally:
        peak.append(p.private_gb(h))
        say(f"  adapter peak seen {max(peak):.2f} GB")
        s.finish(d, pid)
    check(f"{fn.__name__}: editor running after detach", editor_running(), f"({time.time() - t:.0f}s phase)")


# --- phases -------------------------------------------------------------------------------------------------

def cycles():
    """Attach and detach 10 times in a row, stopped at a breakpoint each time."""
    say("\n== cycles")
    times, mem = [], []
    for i in range(10):
        t = time.time()
        d, h, tid = s.start(pid)
        try:
            tid2 = stop_at_line(d, tid)
            if tid2:
                fr = top_frame(d, tid2)
                d.request("scopes", {"frameId": fr[0]["id"]}, timeout=30)
            mem.append(p.private_gb(h))
            clear_bps(d)
        finally:
            r = d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
            if r.get("success"):
                d.proc.wait(10)
        times.append(time.time() - t)
        if not r.get("success") or not p.alive(pid):
            check(f"cycle {i + 1} detach", False, r.get("message", ""))
            return
    say(f"  cycle times {[round(x, 1) for x in times]}")
    say(f"  adapter GB at stop {[round(x, 2) for x in mem]}")
    check("cycles: 10 attach/stop/detach", True, f"max {max(times):.1f}s, max {max(mem):.2f} GB")
    check("cycles: editor running", editor_running())


def stops(d, h, tid, peak, n=150):
    """150 stops, each doing what nvim-dap + dap-ui do on a stop, plus a hover and a watch."""
    lat, mem = [], []
    tid = stop_at_line(d, tid)
    if not tid:
        return check("stops: first stop", False)
    old_ref = None
    for i in range(n):
        t = time.time()
        fr = top_frame(d, tid, 20)
        sc = d.request("scopes", {"frameId": fr[0]["id"]}, timeout=30)
        loc = d.request("variables", {"variablesReference": sc["body"]["scopes"][0]["variablesReference"]}, timeout=30)
        vs = loc["body"]["variables"]
        exp = next((v for v in vs if v.get("variablesReference")), None)
        if exp:
            d.request("variables", {"variablesReference": exp["variablesReference"]}, timeout=30)
        hv = d.request("evaluate", {"expression": "TickType", "context": "hover", "frameId": fr[0]["id"]}, timeout=30)
        wa = d.request("evaluate", {"expression": "this->SlateWindows", "context": "watch", "frameId": fr[0]["id"]}, timeout=30)
        lat.append(time.time() - t)
        if not (hv.get("success") and wa.get("success") and len(vs) > 5):
            return check(f"stops: stop {i + 1} reads", False, f"hover={hv.get('success')} watch={wa.get('success')} locals={len(vs)}")
        if i == 0:
            old_ref = exp["variablesReference"] if exp else None
        if i % 25 == 0 or i == n - 1:
            mem.append(round(p.private_gb(h), 3))
        n0 = len(d.events)
        d.request("continue", {"threadId": tid}, timeout=10)
        st = d.wait_event("stopped", 15, n0)
        if not st:
            return check(f"stops: stop {i + 2}", False, "no stop in 15s")
        tid = st["body"]["threadId"]
    peak.extend(mem)
    lat.sort()
    say(f"  per-stop work: p50 {statistics.median(lat):.2f}s, p95 {lat[int(len(lat) * .95)]:.2f}s, max {lat[-1]:.2f}s")
    say(f"  adapter GB every 25 stops {mem}")
    check(f"stops: {n} stops with reads", True)
    check("stops: memory flat (< 100 MB growth)", mem[-1] - mem[0] < 0.1, f"{mem[0]:.2f} -> {mem[-1]:.2f} GB")
    stale = d.request("variables", {"variablesReference": old_ref}, timeout=30) if old_ref else {"success": False}
    check("stops: stale reference from stop 1 answered, not crashed", "success" in stale and d.proc.poll() is None,
          f"success={stale.get('success')} {p.short(stale.get('message', ''), 80)}")
    clear_bps(d)


def burst(d, h, tid, peak, n=300):
    """300 requests sent without waiting, as a fast-scrolling UI might."""
    tid = stop_at_line(d, tid)
    if not tid:
        return check("burst: stop", False)
    fr = top_frame(d, tid)[0]["id"]
    sc = d.request("scopes", {"frameId": fr}, timeout=30)["body"]["scopes"][0]["variablesReference"]
    kinds = [("evaluate", {"expression": "TickType", "context": "hover", "frameId": fr}),
             ("variables", {"variablesReference": sc}),
             ("stackTrace", {"threadId": tid, "levels": 20}),
             ("evaluate", {"expression": "this->SlateWindows", "context": "watch", "frameId": fr}),
             ("threads", {})]
    t = time.time()
    seqs = [d.send(*kinds[i % len(kinds)]) for i in range(n)]
    with d.cv:
        d.cv.wait_for(lambda: all(q in d.responses for q in seqs), 120)
    dt = time.time() - t
    got = [d.responses.get(q) for q in seqs]
    answered = sum(r is not None for r in got)
    ok = sum(bool(r and r.get("success")) for r in got)
    peak.append(p.private_gb(h))
    check(f"burst: {n} pipelined requests answered", answered == n, f"{answered} answered, {ok} ok in {dt:.1f}s")
    clear_bps(d)


def bad(d, h, tid, peak):
    """Wrong and hostile input. Every request must get an answer and the adapter must stay up."""
    tid = stop_at_line(d, tid)
    if not tid:
        return check("bad: stop", False)
    fr = top_frame(d, tid)[0]["id"]
    cases = [
        ("unknown command", "frobnicate", {}),
        ("variables ref 0", "variables", {"variablesReference": 0}),
        ("variables bogus ref", "variables", {"variablesReference": 987654321}),
        ("scopes bogus frame", "scopes", {"frameId": 987654321}),
        ("hover bogus frame", "evaluate", {"expression": "TickType", "context": "hover", "frameId": 987654321}),
        ("hover no frame", "evaluate", {"expression": "TickType", "context": "hover"}),
        ("hover empty", "evaluate", {"expression": "", "context": "hover", "frameId": fr}),
        ("hover 10k chars", "evaluate", {"expression": "a" * 10000, "context": "hover", "frameId": fr}),
        ("hover garbage", "evaluate", {"expression": "))(*&^%$#@!", "context": "hover", "frameId": fr}),
        ("hover null deref", "evaluate", {"expression": "*(int*)0", "context": "hover", "frameId": fr}),
        ("hover bad pointer", "evaluate", {"expression": "*(FString*)0x10", "context": "hover", "frameId": fr}),
        ("watch g (go command)", "evaluate", {"expression": "g", "context": "watch", "frameId": fr}),
        ("watch 'bc *' (engine command)", "evaluate", {"expression": "bc *", "context": "watch", "frameId": fr}),
        ("watch side effect", "evaluate", {"expression": "TickType = 5", "context": "watch", "frameId": fr}),
        ("hover unicode", "evaluate", {"expression": "Tick\u00e9\u4e2d\U0001F600", "context": "hover", "frameId": fr}),
        ("stackTrace bogus thread", "stackTrace", {"threadId": 987654321}),
        ("continue bogus thread", "pause", {"threadId": 987654321}),
        ("setBreakpoints line 0", "setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": 0}]}),
        ("setBreakpoints line 10^9", "setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": 10**9}]}),
        ("hitCondition huge", "setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE, "hitCondition": "99999999999999999999"}]}),
        ("hitCondition negative", "setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE, "hitCondition": "-5"}]}),
        ("logMessage unclosed brace", "setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE, "logMessage": "x={TickType"}]}),
        ("missing arguments", "variables", None),
    ]
    n_start = len(d.events)
    for name, cmd, args in cases:
        t = time.time()
        if args is None:  # request with no arguments object at all
            d.seq += 1
            import json
            body = json.dumps({"seq": d.seq, "type": "request", "command": cmd}).encode()
            d.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
            d.proc.stdin.flush()
            with d.cv:
                d.cv.wait_for(lambda: d.seq in d.responses, 30)
            r = d.responses.get(d.seq)
        else:
            r = d.request(cmd, args, timeout=30)
        dt = time.time() - t
        up = d.proc.poll() is None
        answered = r is not None and "success" in r and "no answer" not in r.get("message", "")
        b = (r or {}).get("body") or {}
        detail = b.get("result") or (b.get("error") or {}).get("format") or (r or {}).get("message", "")
        check(f"bad: {name}", answered and up and dt < 10, f"success={(r or {}).get('success')} {dt:.1f}s {p.short(detail, 70)}")
        if not up:
            return
    resumed = [e["event"] for e in d.events[n_start:] if e["event"] in ("continued", "stopped")]
    check("bad: target never resumed by bad input", not resumed, str(resumed[:4]))
    clear_bps(d)
    # the target must still be where we left it, and still work
    hv = d.request("evaluate", {"expression": "TickType", "context": "hover", "frameId": top_frame(d, tid)[0]["id"]}, timeout=30)
    check("bad: hover still works after bad input", bool(hv.get("success")), p.short((hv.get("body") or {}).get("result", ""), 60))
    peak.append(p.private_gb(h))


def unknownfile(d, h, tid, peak):
    """A breakpoint in a file no loaded module owns. Before the fix this made the engine load every module's
    symbols (3.6 GB, minutes, every later request queued). Opt-in: name it on the command line."""
    t = time.time()
    r = d.request("setBreakpoints", {"source": {"path": r"C:\nope\missing.cpp"}, "breakpoints": [{"line": 5}]}, timeout=60)
    b = ((r.get("body") or {}).get("breakpoints") or [{}])[0]
    peak.append(p.private_gb(h))
    check("unknownfile: answered fast, unverified", time.time() - t < 10 and r.get("success") is not None and not b.get("verified"),
          f"{time.time() - t:.1f}s verified={b.get('verified')} {p.short(b.get('message', r.get('message', '')), 80)}, adapter {p.private_gb(h):.2f} GB")
    hv = d.request("threads", {}, timeout=30)
    check("unknownfile: next request answered", bool(hv.get("success")))


def churn(d, h, tid, peak):
    """Breakpoints toggled while running, then pause/continue spam."""
    n0 = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    t = time.time()
    fails = 0
    for i in range(60):
        bps = [] if i % 2 else [{"line": p.SLATE_LINE, "hitCondition": f">= {10**6}"}]  # never reached
        r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": bps}, timeout=30)
        fails += not r.get("success")
    check("churn: 60 setBreakpoints while running", fails == 0, f"{fails} failed, {time.time() - t:.1f}s")
    clear_bps(d)
    stopped = [e for e in d.events[n0:] if e["event"] == "stopped"]
    check("churn: no stray stops", not stopped, f"{len(stopped)} stops")
    pauses = 0
    for i in range(20):
        n1 = len(d.events)
        d.request("pause", {"threadId": tid}, timeout=10)
        st = d.wait_event("stopped", 10, n1)
        if st:
            pauses += 1
            tid = st["body"].get("threadId", tid)  # a pause stop may name no thread
        n1 = len(d.events)
        d.request("continue", {"threadId": tid}, timeout=10)
    check("churn: 20 pause/continue", pauses == 20, f"{pauses}/20 paused")
    n1 = len(d.events)
    d.request("pause", {"threadId": tid}, timeout=10)
    d.request("pause", {"threadId": tid}, timeout=10)  # double pause
    st = d.wait_event("stopped", 10, n1)
    check("churn: double pause stops once and answers", bool(st))
    peak.append(p.private_gb(h))


def logpoint(d, h, tid, peak, secs=60):
    """A logpoint with an expression, running for a minute. Memory must stay flat."""
    r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [
        {"line": p.SLATE_LINE, "logMessage": "LP {TickType}"}]}, timeout=60)
    n0 = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    mem = []
    for _ in range(secs // 10):
        time.sleep(10)
        mem.append(round(p.private_gb(h), 3))
    lines = [l for l in "".join(d.outputs(n0)).splitlines() if l.startswith("LP ")]
    stops = sum(e["event"] == "stopped" for e in d.events[n0:])
    say(f"  {len(lines)} log lines in {secs}s ({len(lines) / secs:.1f}/s), sample {lines[:2]}, adapter GB {mem}")
    peak.extend(mem)
    check("logpoint: lines printed, no stops", len(lines) > secs and stops == 0, f"{len(lines)} lines, {stops} stops")
    check("logpoint: memory flat (< 100 MB growth)", mem[-1] - mem[0] < 0.1, f"{mem[0]:.2f} -> {mem[-1]:.2f} GB")
    good = all("TickType" not in l and "<error" not in l for l in lines)
    check("logpoint: expression evaluated every time", good)
    s.pause(d, tid)
    clear_bps(d)


def exits():
    """The client goes away without a disconnect: Neovim closed or crashed."""
    for how in ("stdin closed while stopped", "stdin closed while running", "stdin closed mid-request"):
        say(f"\n== exits: {how}")
        d, h, tid = s.start(pid)
        tid = stop_at_line(d, tid) if "running" not in how else tid
        if "running" in how:
            clear_bps(d)
            d.request("continue", {"threadId": tid}, timeout=10)
        if "mid-request" in how:  # a slow lookup still in flight when nvim dies
            d.send("evaluate", {"expression": "g", "context": "hover", "frameId": top_frame(d, tid)[0]["id"]})
        d.proc.stdin.close()  # what happens to the pipe when nvim exits or crashes
        try:
            d.proc.wait(20)
            code = d.proc.returncode
        except Exception:
            code = "still running after 20s"
        check(f"exits: {how}: adapter exits", code != "still running after 20s", f"code {code}")
        check(f"exits: {how}: editor running", editor_running(5))
        if not p.alive(pid):
            return


# --- main -----------------------------------------------------------------------------------------------------

phases = {"cycles": cycles, "stops": lambda: session(stops), "burst": lambda: session(burst), "bad": lambda: session(bad),
          "churn": lambda: session(churn), "logpoint": lambda: session(logpoint), "exits": exits,
          "unknownfile": lambda: session(unknownfile)}
chosen = sys.argv[2:] or ["cycles", "stops", "burst", "bad", "unknownfile", "churn", "logpoint", "exits"]
say(f"editor {pid} running at start: {editor_running()}")
t0 = time.time()
for name in chosen:
    if not p.alive(pid):
        say("editor gone; stopping")
        break
    phases[name]()
say(f"\n== summary ({time.time() - t0:.0f}s)")
for name, ok, detail in results:
    if not ok:
        say(f"  FAIL {name} {detail}")
say(f"  {sum(ok for _, ok, _ in results)}/{len(results)} passed")
