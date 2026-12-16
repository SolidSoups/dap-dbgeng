"""Is a logpoint's hit printed more than once while breakpoints are cleared or edited, or at a pause? On clearhit.exe (build.cmd).
usage: python -I -X utf8 clearhit.py [rounds] [period ms] [idle threads] [busy threads] [actions, comma separated] [thread start ms] [spin|sleep|burn|core|late|never]
Two logpoints in a row print a counter that only lives in memory: the same number twice on one line is a repeat, a gap a lost hit.
Every round does one of: clear (both), edit (new messages, both stay), pause (and continue), far (edits a line never reached),
right after a line was printed. Counts only what is printed between the request and its answer (or the stop).
ONE=1 sets only the first logpoint: with period 0 real hits then look exactly like repeats.
DAPDBGENG=<exe> picks another adapter. Run it in an empty folder: lines.json there keeps every round that had a repeat."""
import collections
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

args = sys.argv[1:] + ["200", "16", "70", "4", "clear,edit,pause,far", "30", "spin"][len(sys.argv) - 1:]
rounds, actions = int(args[0]), args[4].split(",")
CPP = os.path.join(HERE, "clearhit.cpp")
line = {t.split("// ")[1].strip(): i for i, t in enumerate(open(CPP), 1) if t.rstrip().endswith("LINE")}
target = subprocess.Popen([os.path.join(HERE, "clearhit.exe"), *args[1:4], *args[5:7]])
d = None


def deadline():
    print("DEADLINE", flush=True)
    if d:
        d.proc.kill()
    target.kill()
    os._exit(2)


timer = threading.Timer(30 + rounds * (9 if args[6] in ("late", "never") else 1.2), deadline)
timer.daemon = True
timer.start()
time.sleep(0.4)
d, _, tid = s.start(target.pid)


def put(tag, far=False):
    b = [{"line": line["A LINE"], "logMessage": tag + "A {g_pass}"}, {"line": line["B LINE"], "logMessage": tag + "B {g_pass}"}] if tag else []
    if os.environ.get("ONE"):
        b = b[:1]
    r = d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": b + ([{"line": line["FAR LINE"]}] if far else [])}, timeout=20)
    assert r.get("success"), r


def printed(a, b=None):
    """(time, message tag and line, pass) of every logpoint line among the events a..b."""
    out = []
    for e in d.events[a:b]:
        w = e["body"].get("output", "").split() if e["event"] == "output" else []
        if len(w) == 2 and w[1].isdigit() and w[0][-1] in "AB":
            out.append((e["at"], w[0], int(w[1])))
    return out


def next_line(since):
    """Waits for a line after `since`; returns at once when it is there."""
    with d.cv:
        d.cv.wait_for(lambda: len(printed(since)) > 2, 10)


random.seed(5)
total = collections.defaultdict(collections.Counter)
kept, windows = [], []
put("a")
d.request("continue", {"threadId": tid}, timeout=10)
edits = 0
if args[6] in ("late", "never"):
    time.sleep(3)  # the target swaps the break-in a second after the attach
for i in range(rounds):
    what = actions[i % len(actions)]
    n = len(d.events)
    next_line(n)
    time.sleep(random.choice([0, 0, 0.001, 0.002, 0.005]))
    n, begun = len(d.events), time.time()
    if what == "pause":
        d.request("pause", {"threadId": tid}, timeout=10)
        stop = d.wait_event("stopped", 8, n)
        tid = stop and stop["body"].get("threadId") or tid
    else:
        edits += 1
        put({"clear": "", "edit": "ab"[edits % 2] + str(i), "far": "a"}[what], what == "far")
    took = time.time() - begun
    if what == "pause" and not stop:
        c = total["pause"]
        c["no stop"] += 1
        c["rounds"] += 1
        windows.append((begun, time.time(), what))
        continue
    during = printed(n)
    c = total[what]
    same = collections.Counter(x[1:] for x in during)
    repeats = sum(v - 1 for v in same.values())
    # the last line before the request can be the first of a run
    before = printed(max(0, n - 6), n)[-1:]
    repeats += sum(v for k, v in same.items() if before and k == before[0][1:])
    c["rounds"] += 1
    c["lines"] += len(during)
    windows.append((begun, begun + took, what))
    c["with a repeat"] += repeats > 0
    c["repeats"] += repeats
    c["most"] = max(c["most"], repeats)
    c["ms"] += took * 1000
    if repeats:
        kept.append({"round": i, "action": what, "ms": round(took * 1000, 1), "lines": [(round((t - begun) * 1000, 1), k, p) for t, k, p in before + during]})
    if what == "pause":
        d.request("continue", {"threadId": tid}, timeout=10)
    elif what == "clear":
        put("a")
stops = sum(e["event"] == "stopped" for e in d.events) - 1 - total["pause"]["rounds"] + total["pause"]["no stop"]
everything = printed(0)
values = sorted({x[2] for x in everything})
missing = sum(b - a - 1 for a, b in zip(values, values[1:])) if "clear" not in actions else "? (clear)"
d.request("pause", {"threadId": tid}, timeout=10)
d.wait_event("stopped", 10, len(d.events) - 3)
started = d.request("evaluate", {"expression": "?? clearhit!g_started", "context": "repl"}, timeout=20)
print("new threads that ran the slow start:", str((started.get("body") or {}).get("result", started.get("message")))[:60].strip(), d.outputs(len(d.events) - 2)[-1:])
r = d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
time.sleep(0.5)
for what, c in total.items():
    print(f"{what}: {c['rounds']} rounds, {c['with a repeat']} with a repeat, {c['repeats']} repeated lines, at most {c['most']} in one; {c['lines']} lines in all; {c['ms'] / c['rounds']:.1f} ms each" + (f"; {c['no stop']} pauses without a stop" if c["no stop"] else ""))
runs = collections.Counter(x[1:] for x in everything)
print(f"unexpected stops {stops}; whole run: {len(everything)} lines, {sum(v - 1 for v in runs.values())} repeated, {missing} passes never printed; detach {r.get('success')}, target {'alive' if target.poll() is None else 'DEAD'}", flush=True)
json.dump(kept, open("lines.json", "w"), indent=1)
json.dump({"lines": everything, "windows": windows}, open("all.json", "w"))
timer.cancel()
target.kill()
