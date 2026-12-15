"""Stray int3 tests on target_i3.exe (target_mt plus an on-demand __debugbreak worker).
usage: python -I -X utf8 i3test.py scenario ...   (run from this folder)
Scenarios:
  clear_detach   logpoint (or false condition) on a line 4 threads hit every ms; clear while running; detach
  cond_detach    same with a false condition instead of a logpoint
  real_int3      a real __debugbreak while a logpoint fires: must stop, continue must work
  clear_int3     real __debugbreak right as the breakpoints are cleared while running
  pause_overlap  pause at the moment the __debugbreak worker fires
  detach_int3    logpoint firing, a real __debugbreak fires as the detach starts
Each scenario: adapter stderr 'int3' lines, stops, target output, alive 10 s after detach."""
import os
import subprocess
import sys
import time

sys.path.insert(0, r"C:\Users\elima\src\dap-dbgeng\tools\unreal")
import dbgeng_probe as p
import dbgeng_short as s

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "target_i3.cpp")
LOG_LINE = 34
FLAG = os.path.join(HERE, "debugbreak.flag")
STDERR = os.path.join(os.getcwd(), "dbgeng_stderr.txt")
say = s.say


def stops(d, n):
    return [e["body"] for e in d.events[n:] if e.get("event") == "stopped"]


def lp_lines(d, n):
    return [o for o in d.outputs(n) if o.startswith("LP ")]


def run(name):
    say(f"== {name}")
    if os.path.exists(FLAG):
        os.remove(FLAG)
    open(STDERR, "w").close()
    out_path = os.path.join(HERE, f"out_{name}.txt")
    out = open(out_path, "w")
    t = subprocess.Popen([os.path.join(HERE, "target_i3.exe")], stdout=out, stderr=out)
    time.sleep(0.5)
    d, h, tid = s.start(t.pid)
    verdict = []
    bp = {"line": LOG_LINE, "logMessage": "LP {r.Amount}"}
    if name == "cond_detach":
        bp = {"line": LOG_LINE, "condition": "r.Amount == 2"}
    d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": [bp]}, timeout=20)
    n = len(d.events)
    d.request("continue", {"threadId": tid}, timeout=10)
    time.sleep(3)
    verdict.append(f"{len(lp_lines(d, n))} LP lines in 3 s, stops {[b.get('description') for b in stops(d, n)]}")

    def continue_all(n0, secs):
        """Continue every stop for secs; return the stop bodies seen."""
        seen = []
        end = time.time() + secs
        k = n0
        while time.time() < end:
            new = stops(d, k)
            if new:
                k = len(d.events)
                for b in new:
                    seen.append(b)
                    fr = d.request("stackTrace", {"threadId": b.get("threadId"), "levels": 1}, timeout=10)
                    f0 = ((fr.get("body") or {}).get("stackFrames") or [{}])[0]
                    say(f"    stop: {b.get('description')} thread {b.get('threadId')} at {f0.get('name')} line {f0.get('line')}")
                d.request("continue", {"threadId": new[-1].get("threadId") or tid}, timeout=10)
            time.sleep(0.05)
        return seen

    if name in ("real_int3", "pause_overlap"):
        n2 = len(d.events)
        open(FLAG, "w").close()
        if name == "pause_overlap":
            time.sleep(0.01)
            r = d.request("pause", {"threadId": tid}, timeout=10)
            verdict.append(f"pause ok={r.get('success')}")
        seen = continue_all(n2, 4)
        verdict.append(f"stops: {[b.get('description') for b in seen]}")
    if name in ("clear_detach", "cond_detach", "clear_int3"):
        n2 = len(d.events)
        if name == "clear_int3":
            open(FLAG, "w").close()
        d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": []}, timeout=20)
        seen = continue_all(n2, 3)
        verdict.append(f"after clearing, stops: {[b.get('description') for b in seen]}")
    else:
        n2 = len(d.events)
        d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": []}, timeout=20)
        seen = continue_all(n2, 2)
        verdict.append(f"after clearing, stops: {[b.get('description') for b in seen]}")
    if name == "detach_int3":
        d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": [bp]}, timeout=20)
        time.sleep(1)
        open(FLAG, "w").close()  # a real int3 fires as the detach starts
        time.sleep(0.03)
    r = d.request("disconnect", {"terminateDebuggee": False}, timeout=20)
    verdict.append(f"disconnect ok={r.get('success')}")
    time.sleep(10)
    rc = t.poll()
    verdict.append("alive 10 s after detach" if rc is None else f"DEAD {rc & 0xffffffff:#x} after detach")
    t.kill()
    out.close()
    tail = [l.strip() for l in open(out_path) if "DEBUGBREAK" in l or "CORRUPT" in l]
    verdict.append(f"target: {tail}")
    int3 = [l.strip().split("] ", 2)[-1] for l in open(STDERR, encoding="utf-8", errors="replace") if " int3 " in l or "detach drain" in l]
    verdict.append(f"int3 log ({len(int3)}): " + " | ".join(int3[:12]))
    say(f"  RESULT {name}: " + " || ".join(verdict))


if __name__ == "__main__":
    for name in sys.argv[1:]:
        try:
            run(name)
        except Exception as e:  # a bad run must not stop the others
            say(f"  RESULT {name}: HARNESS ERROR {e!r}")
