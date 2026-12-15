"""How often a step is lost to a breakpoint hit that doesn't stop, at a person's pace, on steps.exe (build.cmd).
usage: python -I -X utf8 steps.py <step> <kind> <where> [steps] [noise threads] [period ms] [ms inside the call]
step:  over | in | out | paused       paused: step over right after a pause, on the thread Windows injects for it
kind:  none | log | call | cond       what sits on the line that is hit: nothing, a logpoint, one with a call, a false condition
where: other | inside                 another thread's line, or a line inside the function being stepped over or out of
Each step starts at a plain breakpoint that is hit again on the next round, so a lost step shows up as a stop there.
DAPDBGENG=<exe> picks another adapter. One line of JSON per step goes to out_<case>.jsonl."""
import json
import os
import random
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "steps.cpp")
LINES = {}
for number, text in enumerate(open(CPP), 1):
    if "// " in text and text.rstrip().endswith(("LINE", "CALL", "AFTER", "START")):
        LINES[text.split("// ")[1].strip()] = number
REQUEST = {"over": "next", "in": "stepIn", "out": "stepOut"}


def paused(case, kind, steps, threads, period, work):
    """No plain breakpoint here, so a lost step is one that doesn't stop within 2 s."""
    t = subprocess.Popen([os.path.join(HERE, "steps.exe"), str(threads), str(period), str(work)], stdout=subprocess.DEVNULL)
    timer = threading.Timer(steps * 4 + 60, lambda: (t.kill(), os._exit(2)))
    timer.daemon = True
    timer.start()
    time.sleep(0.5)
    d, _, tid = s.start(t.pid)
    text = {"none": None, "log": "LP {Count}", "call": "LP {Twice(Count)}"}[kind]
    d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": LINES["NOISE LINE"], "logMessage": text}] if text else []})
    d.request("continue", {"threadId": tid})
    table = {}
    random.seed(1)
    for _ in range(steps):
        time.sleep(random.uniform(0.2, 0.4))
        n = len(d.events)
        d.request("pause", {"threadId": tid})
        e = d.wait_event("stopped", 10, n)
        time.sleep(random.uniform(0.1, 0.3))
        n = len(d.events)
        d.request("next", {"threadId": e["body"]["threadId"]})
        e = d.wait_event("stopped", 2, n)
        result = ("ok" if e["body"].get("reason") == "step" else e["body"].get("reason")) if e else "lost"
        table[result] = table.get(result, 0) + 1
        if e:
            d.request("continue", {"threadId": e["body"].get("threadId", tid)})
    d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
    print(case, table, flush=True)
    timer.cancel()
    t.kill()


def main():
    step, kind, where = sys.argv[1:4]
    steps, threads, period, work = (int(a) for a in (sys.argv[4:] + ["100", "1", "16", "10"][len(sys.argv) - 4:]))
    case = f"{step}_{kind}_{where}_{threads}x{period}_{work}"
    if step == "paused":
        return paused(case, kind, steps, threads, period, work)
    start_line = LINES["INNER LINE" if step == "out" else "STEP LINE"]
    good = {"over": [LINES["AFTER LINE"]], "in": [LINES["INNER LINE"] - 1, LINES["INNER LINE"]],
            "out": [LINES["STEP LINE"], LINES["AFTER LINE"]]}[step]
    hit_line = LINES["DEEP LINE" if where == "inside" else "NOISE LINE"]
    extra = {"none": [], "log": [{"line": hit_line, "logMessage": "LP {Count}"}],
             "call": [{"line": hit_line, "logMessage": "LP {Twice(Count)}"}],
             "cond": [{"line": hit_line, "condition": "Count == -5"}]}[kind]
    out = open(f"out_{case}.txt", "w")
    t = subprocess.Popen([os.path.join(HERE, "steps.exe"), str(threads), str(period), str(work)], stdout=out)
    d = None

    def deadline():
        print(case, "DEADLINE", flush=True)
        if d:
            try:
                d.request("disconnect", {"terminateDebuggee": False}, timeout=8)
            except Exception:
                pass
            d.proc.kill()
        t.kill()
        os._exit(2)

    timer = threading.Timer(steps * 3 + 60, deadline)
    timer.daemon = True
    timer.start()
    time.sleep(0.5)
    d, _, tid = s.start(t.pid)
    r = d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": start_line}] + extra})
    assert r.get("success") and all(b["verified"] for b in r["body"]["breakpoints"]), r

    def stop(n, timeout):
        e = d.wait_event("stopped", timeout, n)
        if not e:
            return None
        thread = e["body"].get("threadId")
        f = d.request("stackTrace", {"threadId": thread, "levels": 1})["body"]["stackFrames"][0]
        return {"thread": thread, "reason": e["body"].get("reason"), "line": f.get("line"), "frame": f["id"]}

    def hits(frame):
        v = d.request("evaluate", {"expression": "g_deep" if where == "inside" else "g_noise", "frameId": frame, "context": "watch"})
        return int(v["body"]["result"])

    random.seed(1)
    n = len(d.events)
    d.request("continue", {"threadId": tid})
    at = stop(n, 20)
    table, log = {}, open(f"out_{case}.jsonl", "w")
    for i in range(steps):
        before = hits(at["frame"])
        time.sleep(random.uniform(0.1, 0.4))
        n, t0 = len(d.events), time.time()
        d.request(REQUEST[step], {"threadId": at["thread"]})
        end = stop(n, 4)
        took = time.time() - t0
        walker = at["thread"]
        if end is None:
            result = "no stop"
            m = len(d.events)
            d.request("pause", {"threadId": walker})
            stop(m, 10)
        elif end["reason"] == "step" and end["line"] in good and end["thread"] == walker:
            result = "ok"
        elif end["reason"] == "breakpoint" and end["line"] == start_line:
            result = "lost"
        else:
            result = f"wrong: {end['reason']} at {end['line']}" + ("" if end["thread"] == walker else ", other thread")
        during = hits(end["frame"]) - before if end else -1
        printed = len([o for o in d.outputs(n) if o.startswith("LP")])
        log.write(json.dumps({"i": i, "result": result, "hits": during, "printed": printed, "ms": round(took * 1000, 1)}) + "\n")
        key = (result, "hit" if during > 0 else "no hit")
        table[key] = table.get(key, 0) + 1
        if result != "lost" or end is None:
            n = len(d.events)
            d.request("continue", {"threadId": walker})
            end = stop(n, 10)
            if end is None:
                print(case, "no stop at the start line", table, flush=True)
                break
        at = end
    ok = d.request("disconnect", {"terminateDebuggee": False}, timeout=15).get("success")
    time.sleep(1)
    print(case, {f"{a}, {b}": c for (a, b), c in sorted(table.items())}, "" if ok and t.poll() is None else f"detach {ok}, exit {t.poll()}",
          "CORRUPT" if "CORRUPT" in open(out.name).read() else "", flush=True)
    timer.cancel()
    t.kill()


main()
