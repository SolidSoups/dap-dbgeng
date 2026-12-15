"""Function calls from logpoints, through the real adapter and its test hook ($call), on ce.exe.
usage: python -I -X utf8 calltest.py [scenario ...]      (default: all; build ce.exe with build.cmd first)
Every scenario has its own ce.exe and adapter. ce.exe checks every register after the hot breakpoint and prints
CORRUPT on a mismatch. Each scenario ends with a detach, then the target must run on for 8 s without CORRUPT or
CRASH."""
import os
import re
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
os.environ["DAPDBGENG_TEST_CALLS"] = "1"
import dbgeng_short as s

CPP, ASM = os.path.join(HERE, "ce.cpp"), os.path.join(HERE, "hot.asm")
ERR = os.path.join(os.getcwd(), "dbgeng_stderr.txt")


def line_of(path, text):
    return next(i for i, l in enumerate(open(path), 1) if text in l)


HOT, WORK, PLAIN = line_of(ASM, "the breakpoint: must run"), line_of(CPP, "// WORK LINE"), line_of(CPP, "// PLAIN LINE")
SKIPPED = "<call skipped: earlier call still running>"


class Run:
    def __init__(self, name):
        self.name, self.fails = name, []
        open(ERR, "w").close()
        self.out = os.path.join(HERE, f"out_{name}.txt")
        self.t = subprocess.Popen([os.path.join(HERE, "ce.exe"), "2", "12" if name == "nine" else "3"], stdout=open(self.out, "w"))
        time.sleep(0.7)
        self.d, _, self.tid = s.start(self.t.pid)

    def check(self, ok, what):
        print(f"    {'ok  ' if ok else 'FAIL'} {what}", flush=True)
        if not ok:
            self.fails.append(what)
        return ok

    def req(self, cmd, args, limit=2.0):
        t0 = time.time()
        r = self.d.request(cmd, args, timeout=20)
        dt = time.time() - t0
        if not r.get("success") or dt > limit:
            self.check(False, f"{cmd}: ok={r.get('success')} {r.get('message', '')} in {dt:.1f}s")
        self.last = dt
        return r

    def bps(self, path, bps, limit=2.0):
        self.req("setBreakpoints", {"source": {"path": path}, "breakpoints": bps}, limit)

    def log(self, path, line, text):
        self.bps(path, [{"line": line, "logMessage": "LP " + text}])

    def cont(self):
        n = len(self.d.events)
        self.req("continue", {"threadId": self.tid})
        return n

    def lines(self, n):
        return [o for o in self.d.outputs(n) if o.startswith("LP ")]

    def stops(self, n):
        return [e["body"] for e in self.d.events[n:] if e.get("event") == "stopped"]

    def stop(self, n, what, timeout=3):
        t0 = time.time()
        e = self.d.wait_event("stopped", timeout, n)
        self.check(bool(e), f"{what}: stopped after {time.time() - t0:.2f}s {e['body'].get('description') if e else ''}")
        if e:
            self.tid = e["body"].get("threadId") or self.tid
        return e["body"] if e else {}

    def wait_line(self, n, text, timeout):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if any(text in l for l in self.lines(n)):
                return time.time() - t0
            time.sleep(0.02)
        return None

    def hot(self):
        v = re.findall(r"hot (\d+)", open(self.out).read())
        return int(v[-1]) if v else 0

    def running(self, what):
        a = self.hot()
        time.sleep(2.2)
        b = self.hot()
        self.check(b > a, f"{what}: target runs (hot {a} -> {b})")

    def late_return(self, n, timeout=12):
        """Waits until a left-running call is back, then 0.5 s more: no stop may come from it."""
        t0 = time.time()
        while time.time() - t0 < timeout and " returned after " not in open(ERR).read():
            time.sleep(0.05)
        time.sleep(0.5)
        text = open(ERR).read()
        self.check("thread restored: true" in text and "thread restored: false" not in text,
                   f"late return restored its thread ({time.time() - t0:.1f}s later)")
        self.check(not self.stops(n), f"the return is silent {[b.get('description') for b in self.stops(n)]}")

    def stack(self, tid):
        r = self.req("stackTrace", {"threadId": tid, "levels": 20})
        return [(f.get("name") or "?") for f in (r.get("body") or {}).get("stackFrames", [])]

    def finish(self, detach=True):
        if detach:
            self.req("disconnect", {"terminateDebuggee": False}, 6)
        time.sleep(8)
        self.check(self.t.poll() is None, f"alive 8 s after detach (exit {self.t.poll()})")
        if self.t.poll() is None:
            self.running("after detach")
        text = open(self.out).read()
        bad = [l for l in text.splitlines() if "CORRUPT" in l or "CRASH" in l]
        self.check(not bad, f"no CORRUPT or CRASH {bad[:3]}")
        self.t.kill()


def each_result(r, call, want, secs=2.5, line=HOT, path=ASM, least=10):
    r.bps(path, [])  # lines of the previous message may still come in until this is answered
    n = len(r.d.events)
    r.log(path, line, "{" + call + "}|")
    time.sleep(secs)
    got = r.lines(n)
    wrong = [l for l in got if l != f"LP {want}|\n"]
    r.check(len(got) >= least and not wrong, f"{call}: {len(got)} lines, wrong {wrong[:2]}")
    r.check(not r.stops(n), f"{call}: no stops {[b.get('description') for b in r.stops(n)][:3]}")


def sc_values(r):
    r.cont()
    for call, want in [("$call ce!Twice int i:21", "42"), ("$call ce!Mix f64 i:1 d:2.5 p:ce!g_seven f:0.25", "10.75"),
                       ("$call ce!DirtyAll int", "7"), ("$call ce!ThrowCatch int", "13"), ("$call ce!HitsBp int", "17"),
                       ("$call ce!LockFn int", "11"), ("$call ce!SrwFn int", "12"),
                       ("$call ce!ThrowOut int i:1", "<call failed: C++ exception>"),
                       ("$call ce!Twice int i:21}{$call ce!Twice int i:4", "428")]:
        each_result(r, call, want)


def sc_speed(r):
    """How many calls a second two hot threads get."""
    r.cont()
    each_result(r, "$call ce!Twice int i:21", "42", 4)


def sc_crash(r):
    """Access violation, __debugbreak, fast fail: one report, then disabled; an edit enables it again."""
    r.cont()
    for call, want in [("$call ce!Av int i:0", "access violation"), ("$call ce!Brk int i:1", "__debugbreak, ensure or check"),
                       ("$call ce!FastFail int", "fast fail")]:
        for attempt in ("first", "after an edit"):
            r.bps(ASM, [])
            n = len(r.d.events)
            r.log(ASM, HOT, "{" + call + "}|")
            time.sleep(1)
            got = r.lines(n)
            rest = {l for l in got[1:]}
            r.check(got[:1] == [f"LP <call failed: {want}>|\n"] and rest == {"LP <call disabled: crashed earlier>|\n"},
                    f"{call} {attempt}: {got[:2]} and {len(got)} lines")
            r.check(not r.stops(n), f"{call}: no stops")
    r.running("after crashes")


def sc_limit(r):
    """A 7 s call: reported at 5 s, others skip at once, an edit and a pause work meanwhile, its return is silent."""
    n = r.cont()
    r.log(ASM, HOT, "{$call ce!Long int i:7000}|")
    took = r.wait_line(n, "still running>", 7)
    r.check(took is not None and 4.5 < took < 5.6, f"reported after {took}")
    n = len(r.d.events)
    time.sleep(0.5)
    got = r.lines(n)
    r.check(len(got) > 5 and set(got) == {f"LP {SKIPPED}|\n"}, f"others skip at once: {len(got)} lines {set(got)}")
    r.log(CPP, WORK, "work {$call ce!Twice int i:3}")
    n = len(r.d.events)
    time.sleep(0.4)
    r.check("LP work 6\n" in r.lines(n), "another logpoint still makes calls")
    r.req("pause", {"threadId": r.tid})
    r.stop(n, "pause with a call out")
    n = r.cont()
    r.late_return(n)
    r.bps(ASM, [])
    r.running("after the late return")


def sc_nine(r):
    """Eight calls that don't come back: the ninth is refused, logging goes on."""
    r.cont()
    for i in range(9):
        n = len(r.d.events)
        r.log(ASM, HOT, "{$call ce!Long int i:%d}|" % (70000 + i))
        want = "still running>" if i < 8 else "too many earlier calls are still running>"
        took = r.wait_line(n, "<call failed: " + want, 8)
        r.check(took is not None, f"call {i + 1}: {want} after {took}")
    n = len(r.d.events)
    r.log(ASM, HOT, "plain")
    time.sleep(0.5)
    r.check(len(r.lines(n)) > 5, "a logpoint without a call still logs")


def sc_notice(r):
    """Hits that pass during a call are reported, at most once a second."""
    n = r.cont()
    r.log(ASM, HOT, "{$call ce!HitsBp int}|")
    time.sleep(4.5)
    notes = [o for o in r.d.outputs(n) if "passed while a function call ran" in o]
    print("      ", notes[:2])
    r.check(2 <= len(notes) <= 6, f"{len(notes)} notices in 4.5 s for {len(r.lines(n))} lines")


def sc_never(r):
    """A call that never returns, then detach."""
    n = r.cont()
    r.log(ASM, HOT, "{$call ce!Never int}|")
    r.check(r.wait_line(n, "still running>", 7) is not None, "reported")
    r.bps(ASM, [])
    r.running("other threads run on")


def sc_pause(r):
    """Pause in the middle of a call: quick, and the stack under the call is the user's."""
    n = r.cont()
    r.log(CPP, WORK, "{$call ce!Long int i:2500}|")
    time.sleep(0.8)
    r.req("pause", {"threadId": r.tid}, 1.0)
    r.stop(n, "pause during a call", 1.5)
    r.check(any("interrupted" in l for l in r.lines(n)), f"line says interrupted {r.lines(n)}")
    th = (r.req("threads", {}).get("body") or {}).get("threads", [])
    stacks = [r.stack(t["id"]) for t in th]
    call = next((k for k in stacks if any("function call made by" in f for f in k)), [])
    print("      stack:", call)
    at = next((i for i, f in enumerate(call) if "function call made by" in f), 0)
    r.check(at > 0 and any("Long" in f for f in call[:at]) and "Work" in "".join(call[at + 1:at + 2]) and
            any("WorkLoop" in f for f in call[at + 1:]), "labelled frame, with Work and WorkLoop below it")
    n = r.cont()
    r.late_return(n)
    r.running("after")


def sc_edit(r):
    """Edit the breakpoint in the middle of a call."""
    n = r.cont()
    r.log(ASM, HOT, "{$call ce!Long int i:2500}|")
    time.sleep(0.8)
    r.log(ASM, HOT, "{$call ce!Twice int i:5}|")
    print(f"      edit took {r.last:.2f}s")
    m = len(r.d.events)
    time.sleep(3)
    got = r.lines(m)
    bad = [l for l in got if l != "LP 10|\n"]
    r.check(len(got) > 30 and not bad, f"new message at work: {len(got)} lines, others {bad[:2]}")
    r.late_return(n)


def sc_detach(r):
    """Detach in the middle of a call: the thread restores itself."""
    r.cont()
    r.log(ASM, HOT, "{$call ce!Long int i:2500}|")
    time.sleep(0.8)
    r.req("disconnect", {"terminateDebuggee": False}, 3)
    print(f"      detach took {r.last:.2f}s")


def sc_plain(r):
    """A plain breakpoint on another thread during a call: the stop must come, at that line."""
    n = r.cont()
    r.bps(CPP, [{"line": WORK, "logMessage": "LP {$call ce!Long int i:2500}|"}, {"line": PLAIN}])
    r.stop(n, "plain breakpoint during a call")
    top = r.stack(r.tid)[:1]
    r.check("Plain" in "".join(top), f"stopped in {top}")
    time.sleep(0.2)
    print("      lines:", r.lines(n))
    for i in range(3):
        n = len(r.d.events)
        r.req("next", {"threadId": r.tid})
        r.stop(n, f"step over {i + 1} with a call out")
    r.bps(CPP, [])
    n = r.cont()
    r.late_return(n)
    r.running("after")


def sc_other_break(r):
    """A real __debugbreak on another thread during a call must stop."""
    n = r.cont()
    r.log(CPP, WORK, "{$call ce!LongAndSignal int i:2000}|")
    b = r.stop(n, "__debugbreak on another thread during a call")
    r.check("80000003" in b.get("description", ""), "reported as an exception")
    r.bps(CPP, [])
    for _ in range(3):
        n = r.cont()
        time.sleep(1)
        if not r.stops(n):
            break
    r.late_return(len(r.d.events))
    r.running("after")


def sc_stress(r, secs=75):
    """Random pauses, edits and continues against calls of 0 to 400 ms on two threads, for 75 s."""
    import random
    seed = int(os.environ.get("SEED", "1"))
    rnd = random.Random(seed)
    calls = ["$call ce!Twice int i:21", "$call ce!Long int i:40", "$call ce!Long int i:150", "$call ce!Long int i:400",
             "$call ce!LockFn int", "$call ce!ThrowOut int i:1"]
    allowed = {"42", "14", "11", "17", "<call failed: C++ exception>", "<call failed: interrupted>", SKIPPED}
    if seed % 2:
        # It runs into the hot breakpoint itself; when left running, as a hit on a thread that is in a call.
        calls.append("$call ce!HitsBp int")
        allowed.add("<call failed: an earlier call is still running on this thread>")
    start = r.cont()
    pauses = edits = 0
    t0 = time.time()
    while time.time() - t0 < secs and not r.fails:
        if rnd.random() < 0.5:
            hot, work = rnd.choice(calls), rnd.choice(calls)
            r.log(ASM, HOT, "{" + hot + "}|")
            r.log(CPP, WORK, "{" + work + "}|")
            edits += 2
        time.sleep(rnd.random() * 0.5)
        n = len(r.d.events)
        if rnd.random() < 0.6:
            r.req("pause", {"threadId": r.tid})
            e = r.d.wait_event("stopped", 3, n)
            if not r.check(bool(e), "pause") or not r.check("paused" in e["body"].get("description", ""), str(e["body"])):
                break
            pauses += 1
            r.cont()
    got = r.lines(start)
    bad = [l for l in got if l[3:-2] not in allowed]
    r.check(not bad, f"{pauses} pauses, {edits} edits, {len(got)} lines, unexpected {bad[:3]}")
    r.check(len(r.stops(start)) == pauses, f"{len(r.stops(start))} stops for {pauses} pauses")
    err = open(ERR).read()
    r.check("restored: false" not in err and "could not restore" not in err,
            f"{err.count('returned after')} left-running calls restored")
    r.bps(ASM, [])
    r.bps(CPP, [])
    time.sleep(1.5)
    err = open(ERR).read()
    left, back = len(re.findall(r"status [34] ", err)), err.count("returned after")
    r.check(left == back, f"calls left running {left}, returned {back}")


def main():
    all_ = {k[3:]: v for k, v in globals().items() if k.startswith("sc_")}
    results = {}
    for name in sys.argv[1:] or all_:
        print(f"== {name}: {(all_[name].__doc__ or '').strip()}", flush=True)
        r = Run(name)
        t0 = time.time()
        try:
            all_[name](r)
            r.finish(detach=name != "detach")
        except Exception as e:
            r.check(False, f"harness: {e!r}")
            r.t.kill()
        err = open(ERR, encoding="utf-8", errors="replace").read()
        skipped = sum(int(x) for x in re.findall(r"hits skipped (\d+)", err))
        print(f"   skipped hits {skipped}, resent interrupts {err.count('no break-in')}, errors {err.count('[error]')}")
        results[name] = "PASS" if not r.fails else r.fails
        print(f"== {name}: {'PASS' if not r.fails else 'FAIL'} in {time.time() - t0:.0f}s", flush=True)
    print("RESULTS", results)


main()
