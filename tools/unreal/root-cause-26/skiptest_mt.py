"""Which adapter path resumes a thread one byte past a breakpoint?
usage: python -I -X utf8 skiptest.py [scenario ...]"""
import os
import subprocess
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.dirname(__import__("os").path.abspath(__file__))))
import dbgeng_probe as p
import dbgeng_short as s

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "target_mt.cpp")
LINE = 32
say = s.say


def stop(d, n, what, timeout=10):
    e = d.wait_event("stopped", timeout, n)
    if not e:
        say(f"    {what}: NO STOP")
        return None
    tid = e["body"].get("threadId")
    st = d.request("stackTrace", {"threadId": tid, "levels": 1}, timeout=10)
    f = (st.get("body") or {}).get("stackFrames", [{}])[0]
    say(f"    {what}: {e['body'].get('reason')} '{e['body'].get('description')}' at {f.get('name', '?')[:50]} line {f.get('line')}")
    return tid


def step(d, cmd, tid, what):
    n = len(d.events)
    r = d.request(cmd, {"threadId": tid}, timeout=10)
    if not r.get("success"):
        say(f"    {what}: request failed {r.get('message')}")
        return tid
    return stop(d, n, what) or tid


def go(d, tid):
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    return n


def run(name):
    say(f"== {name}")
    log = open(os.path.join(HERE, f"mt_{name}.txt"), "w")
    t = subprocess.Popen([os.path.join(HERE, "target_mt.exe")], stdout=log, stderr=log)
    time.sleep(0.5)
    d, h, tid = s.start(t.pid)
    bp = {"line": LINE}
    if name.startswith("cond_true"):
        bp["condition"] = "r.Amount == 1"
    if name.startswith("cond_false"):
        bp["condition"] = "r.Amount == 2"
    if name.startswith("hit"):
        bp["hitCondition"] = "5"
    r = d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": [bp]}, timeout=20)
    say(f"    setBreakpoints verified={[b.get('verified') for b in (r.get('body') or {}).get('breakpoints', [])]}")
    n = go(d, tid)
    if name.startswith("cond_false"):
        for _ in range(8):
            time.sleep(0.25)
            if t.poll() is not None:
                say(f"    died during false-condition hits: {t.returncode:#x}, events: {[(e['event'], (e.get('body') or {}).get('description')) for e in d.events[n:]][:6]}")
                break
    elif name.endswith("_step"):
        tid = stop(d, n, "bp") or tid
        s.repl(d, "u @rip L1")
        tid = step(d, "stepIn", tid, "stepIn")
        tid = step(d, "stepOut", tid, "stepOut")
    else:  # *_continue: five hits
        for i in range(5):
            tid = stop(d, n, f"hit {i + 1}") or tid
            n = go(d, tid)
    if name.startswith("cond_false") or not name.endswith("_continue"):
        pass
    # Pause if needed so setBreakpoints and continue run from a stop, then clear and run free.
    d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": []}, timeout=20)
    go(d, tid)
    time.sleep(2)
    alive = t.poll() is None
    say(f"    before detach: target {'alive' if alive else f'DEAD {t.returncode:#x}'}")
    s.finish(d, t.pid) if alive else d.request("disconnect", {}, timeout=10)
    time.sleep(1)
    alive = t.poll() is None
    if alive:
        t.kill()
    log.close()
    out = open(os.path.join(HERE, f"mt_{name}.txt")).read().strip().splitlines()
    say(f"  RESULT {name}: target {'alive' if alive else f'exited {t.returncode}'}; output tail: {out[-1:]}")


for sc in sys.argv[1:] or ["plain_step", "cond_true_step", "cond_false", "cond_true_continue", "plain_continue", "hit_continue"]:
    run(sc)
