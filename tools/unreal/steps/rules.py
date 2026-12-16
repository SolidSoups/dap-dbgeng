"""What else a step must do while logpoints are hit, on steps.exe (build.cmd).
usage: python -I -X utf8 rules.py <scenario> [steps]
recurse_over, recurse_out   the step stays in its own level of a recursion (a logpoint is hit on every level)
real, trap, crash           a real breakpoint, __debugbreak or crash on another thread during the step stops there
pause, edit, detach         during a step of 300 ms; after an edit the step still ends as one, after a detach the target lives
entry, body                 step in with a logpoint at the entered function's first instruction or its first line
void                        step over a call that returns nothing: the return address is the next line already
chain                       four steps in a row
landing                     the step ends on a line with a logpoint
same                        a plain breakpoint of the user's at the very address where the step is picked up
slow                        the logpoint's call takes 150 ms, longer than it holds the other threads
walk                        other threads run the stepped code
detach_events, detach_output  the same detach while the target sends such events every 16 ms, or debug output without a pause:
                            done within 3 s, the target alive 10 s later
events                      thread names, C++ exceptions, debug output and new threads during the step
Prints a table of results; everything but "ok" is a fault. DAPDBGENG=<exe> picks another adapter."""
import os
import random
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if os.path.getmtime(os.path.join(HERE, "steps.exe")) < os.path.getmtime(os.path.join(HERE, "steps.cpp")):
    sys.exit("steps.exe is older than steps.cpp: run build.cmd")
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "steps.cpp")
L = {}
for number, text in enumerate(open(CPP), 1):
    if "// " in text and text.rstrip().endswith(("LINE", "CALL", "AFTER", "START")):
        L[text.split("// ")[1].strip()] = number

name = sys.argv[1]
steps = int(sys.argv[2]) if len(sys.argv) > 2 else 100
EXTRA = {"trap": "trap", "crash": "crash", "walk": "walk", "events": "events", "detach_events": "events", "detach_output": "output"}.get(name, "")
WORK = "300" if name in ("pause", "edit") or name.startswith("detach") else "100" if name in ("real", "trap", "crash") else "10"
NOISE = {"line": L["NOISE LINE"], "logMessage": "LP {Count}"}
DEEP = {"line": L["DEEP LINE"], "logMessage": "LP {Count}"}
START = {"line": L["STEP LINE"]}
table, detail, targets = {}, [], []


def add(result, note=""):
    table[result] = table.get(result, 0) + 1
    if result != "ok" and len(detail) < 8:
        detail.append(f"{result} {note}")


class Target:
    def __init__(self):
        self.out = open(f"out_rules_{name}.txt", "w")
        self.p = subprocess.Popen([os.path.join(HERE, "steps.exe"), "1", "16", WORK] + ([EXTRA] if EXTRA else []), stdout=self.out)
        time.sleep(0.4)
        self.d, _, self.tid = s.start(self.p.pid)
        targets.append(self)

    def set(self, *breakpoints):
        r = self.d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": list(breakpoints)})
        assert r.get("success") and all(b["verified"] for b in r["body"]["breakpoints"]), r
        return r["body"]["breakpoints"]

    def mark(self):
        return len(self.d.events)

    def stop(self, n, timeout=10):
        e = self.d.wait_event("stopped", timeout, n)
        if not e:
            return None
        thread = e["body"].get("threadId")
        f = self.d.request("stackTrace", {"threadId": thread, "levels": 8})["body"]["stackFrames"]
        return {"thread": thread, "reason": e["body"].get("reason"), "line": f[0].get("line"), "frames": f, "n": n}

    def go(self, thread=None, timeout=10):
        n = self.mark()
        self.d.request("continue", {"threadId": thread or self.tid})
        return self.stop(n, timeout)

    def step(self, what, at, timeout=6):
        n = self.mark()
        self.d.request(what, {"threadId": at["thread"]})
        return self.stop(n, timeout)

    def value(self, at, expression, frame=0):
        r = self.d.request("evaluate", {"expression": expression, "frameId": at["frames"][frame]["id"], "context": "watch"})
        return r.get("body", {}).get("result")

    def printed(self, n):
        return [o for o in self.d.outputs(n) if o.startswith("LP") or "step lost" in o]

    def finish(self):
        begun = time.time()
        ok = self.d.request("disconnect", {"terminateDebuggee": False}, timeout=15).get("success")
        self.took = time.time() - begun
        time.sleep(10 if name.startswith("detach_") else 1)
        if EXTRA not in ("trap",) and self.p.poll() is not None:
            add("target died", f"exit {self.p.poll()}")
        if not ok:
            add("detach failed")
        self.p.kill()
        self.out.close()
        if "CORRUPT" in open(self.out.name).read():
            add("CORRUPT")


def note(at):
    return "no stop" if at is None else f"{at['reason']} at {at['line']}"


def expect(at, start, line, reason="step"):
    """The step ended right: same thread, the line, reported as a step."""
    lines = line if isinstance(line, list) else [line]
    if at is None:
        add("lost: no stop")
        return False
    good = at["thread"] == start["thread"] and at["line"] in lines and at["reason"] == reason
    add("ok" if good else "wrong: " + note(at))
    return good


def pace():
    time.sleep(random.uniform(0.05, 0.25))


def recurse(t):
    over = name == "recurse_over"
    line = L["RECURSE CALL"] if over else L["RECURSE LINE"]
    level = {"line": line, "condition": "Level == 2"}
    t.set(level, NOISE, DEEP, {"line": L["RECURSE LINE" if over else "RECURSE AFTER"], "logMessage": "LP level {Level}"})
    at = t.go()
    for _ in range(steps):
        pace()
        end = t.step("next" if over else "stepOut", at)
        wanted = L["RECURSE AFTER"] if over else [L["RECURSE CALL"]]
        if expect(end, at, wanted) and t.value(end, "Level") != ("2" if over else "3"):
            add("wrong level", t.value(end, "Level"))
        at = t.go(at["thread"])


def other_stop(t):
    """The step takes 100 ms and the other thread's stop comes in between now and then: both ends are right."""
    real = {"line": L["NOISE LINE"], "condition": "Count % 20 == 0"} if name == "real" else None
    t.set(START, DEEP, *([real] if real else [NOISE]))
    line = L[{"real": "NOISE LINE", "trap": "TRAP LINE", "crash": "CRASH LINE"}[name]]
    during = 0
    at = t.go()
    while at and (at["line"] != L["STEP LINE"]):
        at = t.go(at["thread"])
    for _ in range(steps):
        pace()
        walker = at["thread"]
        end = t.step("next", at)
        if end and end["thread"] != walker and abs(end["line"] - line) <= 1 and end["reason"] in ("breakpoint", "exception"):
            during += 1
            add("ok")
            # The step is over: continuing must not end it after all.
            at = t.go(end["thread"])
            while at and at["line"] != L["STEP LINE"]:
                if at["reason"] == "step":
                    add("wrong: the old step came back", note(at))
                at = t.go(at["thread"])
            continue
        expect(end, at, L["AFTER LINE"])
        at = t.go(walker)
        while at and at["line"] != L["STEP LINE"]:
            at = t.go(at["thread"])
    print(f"  {name}: stopped on the other thread during {during} steps")


def during_step(t):
    t.set(START, NOISE, DEEP)
    at = t.go()
    for i in range(steps):
        n = t.mark()
        t.d.request("next", {"threadId": at["thread"]})
        time.sleep(random.uniform(0.0, 0.28))
        if name == "pause":
            r = t.d.request("pause", {"threadId": at["thread"]})
            end = t.stop(n)
            if not r.get("success") and end and end["reason"] == "step":
                add("ok")  # the step had just ended
            elif end is None or end["reason"] not in ("pause", "step"):
                add("wrong: " + note(end))
            else:
                add("ok")
                time.sleep(0.05)
                if len([e for e in t.d.events[n:] if e.get("event") == "stopped"]) > 1:
                    add("wrong: two stops")
        elif name == "edit":
            for _ in range(random.randint(1, 3)):
                t.set(START, *random.choice([[NOISE, DEEP], [DEEP], [NOISE], [], [NOISE, {"line": L["AFTER LINE"], "logMessage": "LP after"}]]))
            expect(t.stop(n), at, L["AFTER LINE"])
        at = t.go(at["thread"])
        while at and at["line"] != L["STEP LINE"]:
            at = t.go(at["thread"])


def detach():
    slowest = 0
    for _ in range(steps):
        t = Target()
        t.set(START, NOISE, DEEP)
        at = t.go()
        if at:  # nonstop output can keep the target from getting there
            t.d.request("next", {"threadId": at["thread"]})
        time.sleep(random.uniform(0.0, 0.3))
        before = table.copy()
        t.finish()
        slowest = max(slowest, t.took)
        if t.took > 3:
            add("slow detach", f"{t.took:.1f} s")
        if table == before:
            add("ok")
    print(f"  {name}: slowest detach {slowest:.2f} s")


def step_in(t):
    t.set(START, NOISE, {"line": L["ENTRY LINE"] if name == "entry" else L["INNER LINE"], "logMessage": "LP in {Count}"})
    at = t.go()
    for _ in range(steps):
        pace()
        expect(t.step("stepIn", at), at, [L["ENTRY LINE"], L["ENTRY LINE"] + 1, L["INNER LINE"]])
        at = t.go(at["thread"])


def void(t):
    t.set({"line": L["VOID LINE"]}, NOISE, DEEP)
    at = t.go()
    for _ in range(steps):
        pace()
        expect(t.step("next", at), at, L["VOID AFTER"])
        at = t.go(at["thread"])


def chain(t):
    t.set({"line": L["VOID LINE"]}, NOISE, DEEP)
    at = t.go()
    for _ in range(steps):
        for line in ("VOID AFTER", "STEP LINE", "AFTER LINE", "RECURSE START"):
            time.sleep(random.uniform(0.02, 0.1))
            end = t.step("next", at)
            if not expect(end, at, L[line]):
                break
            at = end
        at = t.go(at["thread"])


def landing(t):
    t.set(START, NOISE, DEEP, {"line": L["AFTER LINE"], "logMessage": "LP after {Count}"})
    at = t.go()
    for _ in range(steps):
        pace()
        end = t.step("next", at)
        n = at["n"]
        expect(end, at, L["AFTER LINE"])
        at = t.go(at["thread"])
        count = len([o for o in t.printed(end["n"] if end else n) if "after" in o])
        if count != 1:
            add(f"landing logged {count} times")


def same(t):
    t.set(START, NOISE, DEEP)
    at = t.go()
    n = t.mark()
    # The return address of Inner: stop in it once and read its caller's instruction.
    t.set(START, NOISE, {"line": L["INNER LINE"]})
    inner = t.go(at["thread"])
    while inner["line"] != L["INNER LINE"]:  # the engine can report START a second time
        print("  same: START came again before Inner")
        inner = t.go(at["thread"])
    address = inner["frames"][1]["instructionPointerReference"]
    t.set(START, NOISE, DEEP)
    r = t.d.request("setInstructionBreakpoints", {"breakpoints": [{"instructionReference": address}]})
    assert r.get("success"), r
    at = t.go(at["thread"])
    while at["line"] != L["STEP LINE"] or at["frames"][0]["instructionPointerReference"] == address:
        at = t.go(at["thread"])
    for _ in range(steps):
        pace()
        end = t.step("next", at)
        there = end and end["frames"][0]["instructionPointerReference"] == address
        add("ok" if there and end["reason"] == "breakpoint" else "wrong: " + note(end))
        # From the breakpoint on, the step over finishes the line.
        if there:
            expect(t.step("next", end), at, L["AFTER LINE"])
        at = t.go(at["thread"])
        while at and at["frames"][0]["instructionPointerReference"] == address:
            at = t.go(at["thread"])


def calls(t):
    t.set(START, {"line": L["NOISE LINE"], "logMessage": "LP {Slow(Count)}"}, DEEP)
    at = t.go()
    for _ in range(steps):
        pace()
        expect(t.step("next", at, 10), at, L["AFTER LINE"])
        at = t.go(at["thread"])


def plain(t):
    t.set({"line": L["STEP LINE"], "condition": "Count >= 0"} if name == "walk" else START, *([] if os.environ.get("NOLOG") else [NOISE, DEEP]))
    at = t.go()
    for i in range(steps):
        pace()
        what, line = [("next", L["AFTER LINE"]), ("stepIn", [L["ENTRY LINE"], L["ENTRY LINE"] + 1, L["INNER LINE"]])][i % 2]
        before = t.value(at, "Count")
        end = t.step(what, at)
        if end and not (end["reason"] == "step" and end["line"] in (line if isinstance(line, list) else [line])):
            add(time.strftime("%X") + f"({what} from Count {before} to {t.value(end, 'Count')}, {'same' if end['thread'] == at['thread'] else 'other'} thread)")
        if expect(end, at, line) and what == "stepIn":
            expect(t.step("stepOut", end), at, [L["STEP LINE"], L["AFTER LINE"]])
        at = t.go(at["thread"])


def main():
    random.seed(2)
    def deadline():
        print(name, "DEADLINE", table, detail, flush=True)
        for t in targets:
            t.d.proc.kill()
            t.p.kill()
        os._exit(2)

    timer = threading.Timer(steps * (30 if name.startswith("detach_") else 3) + 60, deadline)
    timer.daemon = True
    timer.start()
    if name.startswith("detach"):
        detach()
    else:
        t = Target()
        try:
            {"recurse_over": recurse, "recurse_out": recurse, "real": other_stop, "trap": other_stop, "crash": other_stop,
             "pause": during_step, "edit": during_step, "entry": step_in, "body": step_in, "landing": landing, "void": void, "chain": chain, "same": same,
             "slow": calls, "walk": plain, "events": plain}[name](t)
        except Exception as e:
            add("script stopped", repr(e))
        t.finish()
    print(name, table, *detail, sep="\n    " if detail else " ", flush=True)
    timer.cancel()


main()
