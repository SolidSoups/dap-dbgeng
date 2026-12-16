"""Every way a breakpoint can change while its line is hit all the time: no stop that isn't asked for, nothing printed by what is gone.
usage: python -I -X utf8 changes.py [rounds]      (DAPDBGENG picks the adapter, names.exe is the target)
The bug this is for: the target ran on before the adapter knew the new message, so a hit in between stopped it. To see it
again, resume before updating that state in dap_server_set_breakpoints.cpp, with a Sleep(40) in between."""
import os
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, "..")]
import names
import dbgeng_short as s
import subprocess

rounds = int(sys.argv[1]) if len(sys.argv) > 1 else 10
LINE, PATH = names.WORK, names.CPP
target = subprocess.Popen([os.path.join(names.HERE, "names.exe")], stdout=subprocess.DEVNULL)
time.sleep(0.5)
d, _, tid = s.start(target.pid)


def end(code):
    d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    time.sleep(1)
    print("target alive after detach:", target.poll() is None)
    target.kill()
    sys.stdout.flush()
    os._exit(code)


timer = threading.Timer(60 + rounds * 8, lambda: (print("FAIL deadline"), end(2)))
timer.daemon = True
timer.start()
d.request("continue", {"threadId": tid}, timeout=10)


def put(**bp):
    """Set (or with nothing: clear) the line's breakpoint; the events from its answer on."""
    r = d.request("setBreakpoints", {"source": {"path": PATH}, "breakpoints": [{"line": LINE, **bp}] if bp else []}, timeout=20)
    assert r.get("success"), r
    return len(d.events)


def seen(n, seconds=0.15):
    time.sleep(seconds)
    events = d.events[n:]
    return [e["body"]["output"].strip() for e in events if e["event"] == "output"], [e for e in events if e["event"] == "stopped"]


def run_on(stops):
    if stops:
        d.request("continue", {"threadId": stops[-1]["body"]["threadId"]}, timeout=10)


LOG, NEVER = {"logMessage": "LP one"}, {"condition": "1 == 2"}
# name, before, after, what may be printed after the answer, must it stop
CHANGES = [
    ("new logpoint", {}, LOG, {"LP one"}, False),
    ("edited message", LOG, {"logMessage": "LP two"}, {"LP two"}, False),
    ("new condition that is false", {}, NEVER, set(), False),
    ("logpoint gets a false condition", LOG, {**LOG, **NEVER}, set(), False),
    ("condition becomes a logpoint", NEVER, LOG, {"LP one"}, False),
    ("new hit count, far away", {}, {"hitCondition": ">= 1000000000"}, set(), False),
    ("logpoint becomes a hit count", LOG, {"hitCondition": ">= 1000000000"}, set(), False),
    ("logpoint becomes a plain breakpoint", LOG, {"condition": ""}, set(), True),
    ("removed logpoint", LOG, {}, set(), False),
    ("removed condition", NEVER, {}, set(), False),
]
bad = 0
for name, before, after, may, stop in CHANGES:
    wrong = {}
    for _ in range(rounds):
        asked = len(d.events)
        put(**before)
        _, stops = seen(asked, 0.08)
        if stops:
            wrong["stopped on the way"] = wrong.get("stopped on the way", 0) + 1
            run_on(stops)
        asked = len(d.events)
        n = put(**after)
        lines, _ = seen(n)
        stops = [e for e in d.events[asked:] if e["event"] == "stopped"]
        for what, is_wrong in ((f"printed {sorted(set(lines) - may)[:2]}", set(x for x in lines if x.startswith('LP')) - may),
                               ("no line", may and not lines), (f"{len(stops)} stops", len(stops) != int(stop))):
            if is_wrong:
                wrong[what] = wrong.get(what, 0) + 1
        run_on(stops)  # a stop in between would silence every later line and look like their fault
        asked = len(d.events)
        put()
        _, late = seen(asked, 0.05)
        run_on(late)
        if late and not stop:
            wrong["stop at the end"] = wrong.get("stop at the end", 0) + 1
    bad += bool(wrong)
    print("FAIL" if wrong else "ok  ", name, wrong or "", flush=True)
wrong = 0
for _ in range(rounds):
    n = len(d.events)
    put(condition="")
    _, stops = seen(n)
    put(**LOG)
    n = len(d.events)
    run_on(stops)
    lines, more = seen(n)
    wrong += not stops or bool(more) or "LP one" not in lines
    put()
bad += bool(wrong)
print("FAIL" if wrong else "ok  ", "plain breakpoint becomes a logpoint", wrong or "")
if os.environ.get("CHANGES_THROW"):  # an adapter built to throw at the message THROW
    put(**LOG)
    r = d.request("setBreakpoints", {"source": {"path": PATH}, "breakpoints": [{"line": LINE, "logMessage": "THROW"}]}, timeout=20)
    n = len(d.events)
    lines, stops = seen(n, 0.5)
    _, first = seen(put(**LOG), 0.5)
    again = [e["body"]["output"] for e in d.events[n:] if e["event"] == "output"]
    wrong = r.get("success") or lines or stops or first or not again
    bad += bool(wrong)
    print("FAIL" if wrong else "ok  ", "setting it fails: an error, the target runs on, the next try works:", {k: v for k, v in r.items() if k not in ("seq", "type")}, lines, [e["body"] for e in stops], first[:1], len(again))
print("RESULT", "FAIL" if bad else "PASS")
timer.cancel()
sys.stdout.flush()
end(1 if bad else 0)
