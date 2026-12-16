"""Calls by name in logpoints, {Request.Target.IsValid()}, through the real adapter on names.exe (build.cmd).
usage: python -I -X utf8 names.py [scenario ...]        (default: all)
       python -I -X utf8 names.py baseline OLD_ADAPTER  compares every expression without a call with an older build
Each scenario starts its own names.exe. A deadline detaches and kills it if anything hangs.
logs/<time>-<pid>/ keeps every run: run.txt, and per scenario the adapter's stderr, all DAP messages, and the state of
adapter and target at the first silent logpoints."""
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_probe
import dbgeng_short as s
import silence

dbgeng_probe.ADAPTER = os.path.abspath(dbgeng_probe.ADAPTER)  # each scenario runs in its own folder

CPP, OPT = os.path.join(HERE, "names.cpp"), os.path.join(HERE, "names_opt.cpp")
ERR = "dbgeng_stderr.txt"  # in the scenario's log folder
LOGS = os.path.join(HERE, "logs", time.strftime("%m%d-%H%M%S-") + str(os.getpid()))


def line_of(path, text):
    return next(i for i, l in enumerate(open(path), 1) if text in l)


WORK, NAMESPACE, ABSTRACT = (line_of(CPP, "// " + t) for t in ("WORK LINE", "NAMESPACE LINE", "ABSTRACT LINE"))
EARLY, LATE, END = (line_of(OPT, "// OPT " + t) for t in ("EARLY", "LATE", "END"))


class Run:
    def __init__(self, name, *args, exe="names.exe", limit=240):
        self.name, self.fails, self.done = name, [], False
        self.logs, self.silent = os.path.join(LOGS, name), 0
        os.makedirs(self.logs, exist_ok=True)
        os.chdir(self.logs)  # the adapter's stderr goes to the current folder
        self.out = os.path.join(HERE, f"out_names_{name}.txt")
        self.t = subprocess.Popen([os.path.join(HERE, exe), *args], stdout=open(self.out, "w"))
        self.d = None
        self.timer = threading.Timer(limit, self.deadline)
        self.timer.daemon = True
        self.timer.start()
        time.sleep(0.5)
        self.d, _, self.tid = s.start(self.t.pid)

    def save(self):
        if self.d:
            with self.d.cv:
                messages = [{"at": a, "seq": q, "request": c, "arguments": g} for a, q, c, g in self.d.sent] + self.d.events
                answers = list(self.d.responses.values())
            with open(os.path.join(self.logs, "dap.jsonl"), "w", encoding="utf-8") as f:
                f.writelines(json.dumps(m) + "\n" for m in sorted(messages, key=lambda m: m["at"]) + answers)

    def deadline(self):
        self.save()
        print(f"    FAIL deadline: {self.name} hangs, detaching", flush=True)
        self.fails.append("deadline")
        if self.d:
            try:
                self.d.request("disconnect", {"terminateDebuggee": False}, timeout=8)
            except Exception:
                pass
            self.d.proc.kill()
        self.t.kill()

    def check(self, ok, what):
        if not ok:
            self.fails.append(what)
        print(f"    {'ok  ' if ok else 'FAIL'} {what}", flush=True)

    def go(self):
        self.d.request("continue", {"threadId": self.tid}, timeout=20)

    def bps(self, path, bps):
        return self.d.request("setBreakpoints", {"source": {"path": path}, "breakpoints": bps}, timeout=60)

    def lines(self, n):
        return [o[3:-1] for o in self.d.outputs(n) if o.startswith("LP ")]

    def value(self, message, line, path=CPP, count=2, timeout=8, keep=False):
        """The first `count` lines of a logpoint, and seconds until the first."""
        n = len(self.d.events)
        t0, first = time.time(), None
        self.bps(path, [{"line": line, "logMessage": "LP " + message}])
        while time.time() - t0 < timeout:
            got = self.lines(n)
            if got and first is None:
                first = time.time() - t0
            if len(got) >= count:
                break
            time.sleep(0.003)
        if len(self.lines(n)) < count:
            self.silent += 1
            if self.silent < 4:
                print(f"    SILENT {message!r} at {time.strftime('%H:%M:%S')}: {self.lines(n)}", *silence.report(self.t.pid, self.d.proc, self.logs), sep="\n      ", flush=True)
                self.save()
        if not keep:
            self.bps(path, [])
        stops = [e["body"].get("description") for e in self.d.events[n:] if e.get("event") == "stopped"]
        if stops:
            self.check(False, f"{message}: unexpected stop {stops}")
        return self.lines(n)[:count], first

    def table(self, rows, line, path=CPP):
        good = 0
        for expression, want in rows:
            got, _ = self.value("{" + expression + "}", line, path)
            ok = len(got) == 2 and all(re.fullmatch(want[1:], g) if want.startswith("~") else g == want for g in got)
            good += ok
            if not ok:
                self.check(False, f"{expression}\n           got  {got[:2]}\n           want {want}")
        self.check(good == len(rows), f"{good} of {len(rows)} expressions right")

    def finish(self):
        self.d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
        time.sleep(1.5)
        self.check(self.t.poll() is None, f"target alive after detach (exit {self.t.poll()})")
        self.t.kill()
        self.t.wait(5)
        self.save()
        self.check("CORRUPT" not in open(self.out).read(), "no CORRUPT")
        self.timer.cancel()


H = "0x[0-9a-f]{16}"
VALUES = [
    # the logpoint this is all about, and the one for the real build
    ("Request.Target.IsValid()", "true"), ("Other->Target.IsValid()", "false"), ("Request.Target.GetKind()", "Crawler (0x2)"),
    ("Other->Target.GetKind()", "None (0x0)"), ("Request.Target.GetKind() != EKind::None", "true"),
    ("Other->Target.GetKind() != EKind::None", "false"), ("Request.Target.GetKind() == EKind::Crawler", "true"),
    ("!Request.Target.IsValid()", "false"), ("Request.Target.Crawler.IsValid()", "true"),
    ("Request.Target.NeverUsed()", "<error: NeverUsed is inlined here, no copy to call>"),
    # every return type
    ("True()", "true"), ("this->False()", "false"), ("I8()", "-8"), ("U8()", "250"), ("I16()", "-1600"), ("U16()", "65000"),
    ("I32()", "-32"), ("U32()", "4000000000"), ("I64()", "-5000000000"), ("U64()", "18000000000000000000"),
    ("F32()", "0.25"), ("F64()", "-2.5"), ("OldOf()", "OldMinus (0xfffffffb)"), ("EnumOf(1)", "Actor (0x1)"), ("EnumOf(9)", "9"),
    ("Nothing()", "(void)"), ("Pointer()", "~" + H + r" Derived\*"), ("NullPointer()", "nullptr"),
    ("IntReference()", "5"), ("VecReference().Y", "2"), ("VecReference().IsZero()", "false"),
    ("Reference()", "~(" + H + r" Derived|\{.*\})"),
    # objects: fields, pointers, references, bases, virtual functions
    ("Location.IsZero()", "false"), ("Zero.IsZero()", "true"), ("Vec.IsZero()", "false"), ("Location.Dot(Vec)", "32"),
    ("Vec.Dot(Location) > 31.5", "true"), ("Obj->V()", "44"), ("Object->W()", "55"), ("Obj->W(5)", "~<error: W needs 0 arguments, 1 given.*>"), ("Obj->Second()->W(5)", "27"),
    ("Obj->PlainB1()", "1011"), ("Obj->PlainB2()", "2022"), ("Obj->Second()->W()", "55"), ("Obj->Second()->PlainB2()", "2022"),
    ("Obj->Self()->Self()->Self()->V()", "44"), ("Obj->Self()->d", "33"), ("Obj->Hidden(1.0)", "2.5"),
    ("Smart->V()", "44"), ("(*Object).V()", "44"), ("((Base1*)Object)->PlainB1()", "1011"), ("Box.Get()", "55"),
    ("TBox<int>::Size()", "4"), ("TBox<char>::Size()", "1"), ("Lib.Get()", "78"), ("Lib.Virtual()", "79"),
    # free and static functions
    ("Twice(4)", "8"), ("Twice(Local)", "24"), ("::Twice(-4)", "-8"), ("Twice(g_seven)", "14"), ("FileStatic(1)", "10"),
    ("ns::InSpace(1)", "2"), ("ns::Tool::Static(5)", "15"), ("LibFree(3)", "300"), ("LibHidden(1)", "1000"),
    # arguments and overloads
    ("Over(1)", "1"), ("Over(Local)", "1"), ("Over(1.5)", "2"), ("Over(Number)", "2"), ("Over(1, 2)", "3"), ("Over(Obj)", "4"),
    ("Both()", "2"), ("ThreeArgs(1, 2, 3)", "123"), ("Floats(1.5f, 2, 0.25)", "170.25"), ("Floats(Local, Number, 1)", "1216"),
    ("TakeU8(255)", "255"), ("TakeU8(Byte)", "200"), ("TakeEnum(EKind::Crawler)", "72"), ("TakeEnum(Kind)", "72"),
    ("TakeBase2(Object)", "22"), ("TakeBase2(nullptr)", "-1"), ("TakeBase2(Null)", "-1"), ("TakeBase2(Smart)", "22"),
    ("TakeRef(*Object)", "22"), ("TakeIntRef(Local)", "12"), ("TakeVoid(Object)", "1"), ("TakeVoid(0)", "0"),
    ("TakeBool(Flag)", "false"), ("TakeBool(false)", "true"),
    # comparisons
    ("I32() < 0", "true"), ("U64() > 5", "true"), ("I32() == -32", "true"), ("I32() < U32()", "~<error: a call on both.*"),
    ("Pointer() == Object", "true"), ("NullPointer() == nullptr", "true"), ("!Pointer()", "false"), ("F32() == 0.25f", "true"),
    ("I32() < Number", "true"), ("True() == Flag", "true"), ("Pointer()->b1 >= 11", "true"),
    # not a C++ call: what the debugger's own objects and casts did before
    ("Numbers.Count()", "<error: Numbers.Count()>"), ("sizeof(Local)", "0x4"), ("Numbers.Count() > 3 && 1 == 1", "~(true|1|<error: .*)"),
]
REFUSED = [
    ("Request.Nope.IsValid()", "<error: Unable to bind name 'Nope'>"),
    ("Null->V()", "<error: Derived pointer is null>"), ("NullVec->IsZero()", "<error: FVec pointer is null>"),
    ("Garbage->V()", "<error: Derived can't be read>"), ("NoTable->V()", "<error: there is no valid Derived at that address>"),
    ("NoTable->PlainB1()", "<error: there is no valid Derived at that address>"),
    ("Unresolved->V()", "<error: the object isn't loaded yet (unresolved TObjectPtr)>"),
    ("NullPointer()->V()", "<error: Derived pointer is null>"), ("Location.Twice()", "<error: Twice returns FVec by value, that isn't supported>"),
    ("TakeVec(Location)", "<error: argument 1: FVec by value isn't supported>"),
    ("VirtualBase.PlainV()", "~<error: .*virtual base class>"), ("Location.Nope()", "<error: no function Nope in FVec>"),
    ("Nope()", "<error: no function Nope>"), ("Nope.IsValid()", "<error: no Nope here>"), ("Twice(Nope)", "<error: no Nope here>"),
    ("ns::Tool::NotStatic()", "<error: NotStatic isn't static, it needs an object>"),
    ("Default(1)", "<error: Default needs 2 arguments, 1 given (default arguments count too)>"),
    ("FourArgs(1,2,3,4)", "<error: FourArgs takes too many arguments (4 at most, the object included)>"),
    ("Amb(1)", "~<error: Amb is ambiguous: Api::Amb\\(.*\\) const; Api::Amb\\(.*\\) const>"),
    ("TakeU8(256)", "<error: argument 1: the number doesn't fit in uint8>"),
    ("TakeU8(-1)", "<error: argument 1: the number doesn't fit in uint8>"),
    ("TakeEnum(1)", "~<error: argument 1: can't pass int as EKind>"), ("TakeEnum(EKind::Nope)", "<error: no Nope in EKind>"),
    ("TakeIntRef(5)", "<error: argument 1: int& needs a variable>"), ("TakeBool(1)", "~<error: argument 1: can't pass int as bool>"),
    ("TakeBase2(this)", "~<error: argument 1: can't pass Api\\* as const Base2\\*>"), ("Printf(\"x\")", "~<error: .*>"),
    ("Object.V()", "<error: use -> on a pointer>"), ("Location->IsZero()", "~<error: .*-> needs a pointer.*>"),
    ("Twice(Twice(1))", "<error: a call as an argument isn't supported>"), ("Twice(1) + 1", "~<error: .*>"),
    ("True() && False()", "~<error: .*>"), ("Nothing() == 1", "~<error: .*>"), ("Pointer() == 5", "~<error: can't compare.*>"),
    ("Throws()", "<call failed: C++ exception>"),
]
PLAIN = [
    "Local", "Number", "Request.Target.Crawler.Slot", "Request.Damage", "Request", "Request.Target", "Other", "Other->Target",
    "Obj", "Obj->d", "Obj->b1", "Object->b2", "NullVec", "NullVec->X", "Vec", "Vec.X", "Location", "Location.Y", "this", "this->Field",
    "Field", "Bits", "Byte", "Flag", "Kind", "Old", "Request.Target.Actor", "Numbers", "Numbers[2]", "Numbers[Local-10]", "Lib.Value",
    "g_seven", "g_seven * 2", "names!g_seven", "Local + 1", "Local == 12", "Local > 5 && Flag", "(Local + 1) * 2", "*Obj", "&Local",
    "(int)Number", "(int)(Number)", "sizeof(Local)", "sizeof (FVec)", "Local ? 1 : 2", "!Flag", "-Local", "Garbage->d", "Null->d",
    "Nope", "Nope.X", "Location.Nope", "Kind == 2", "EKind::Actor", "ns::Tool", "\"text\"", "1 +", "", " ", "0x10", "Smart", "Box.Value",
    "Numbers.Count()", "Local < 20", "a < b", "Object->Nope", "this->Location.Z", "Local,x", "static_cast<int>(Number)",
]


def sc_values(r):
    r.go()
    r.table(VALUES, WORK)


def sc_refused(r):
    r.go()
    r.table(REFUSED, WORK)


def sc_places(r):
    """Names as the function at the breakpoint sees them: a namespace, a constructor, optimized code."""
    r.go()
    r.table([("InSpace(a)", "~\\d+"), ("Tool::Static(2)", "6"), ("True()", "<error: no function True>")], NAMESPACE)
    r.table([("P()", "~<error: P has no implementation in this object>"), ("this->P()", "~<error: P has no implementation.*>")], ABSTRACT)
    r.table([("this->Get()", "31"), ("Get()", "31")], EARLY, OPT)
    for line in (LATE, END):
        for e in ("this->Get()", "Get()", "Twice(input)", "Twice(doubled)"):
            got, _ = r.value("{" + e + "}", line, OPT)
            right = {"Twice(input)": "8", "Twice(doubled)": "78"}.get(e, "31")
            r.check(bool(got) and all(g == right or g.startswith("<error") for g in got), f"optimized line {line}: {e} = {got[:1]}")


def sc_crash(r):
    """One crash, then the call is off until the breakpoint is edited."""
    r.go()
    for _ in range(2):
        got, _ = r.value("{Crashes()} {Twice(2)}", WORK, count=4)
        r.check(got == ["<call failed: access violation> 4"] + ["<call disabled: crashed earlier> 4"] * 3, f"{got}")


def sc_limit(r):
    """5 s for all calls of a line, not for each."""
    r.go()
    t0 = time.time()
    got, first = r.value("{Slow(3000)} {Slow(3001)} {Twice(1)}", WORK, count=1, timeout=12)
    r.check(bool(got) and got[0].startswith("3000 <call failed: still running> <") and 4.5 < first < 6, f"{got} after {first}")
    time.sleep(3)


def sc_cost(r):
    """The first hit, later hits, and an unknown name."""
    r.go()
    for e in ("Request.Target.IsValid()", "Location.Dot(Vec)", "Nope.IsValid()", "Nope"):
        n = len(r.d.events)
        _, first = r.value("{" + e + "}", WORK, count=1, timeout=30, keep=True)
        a = len(r.lines(n))
        time.sleep(2)
        rate = (len(r.lines(n)) - a) / 2
        r.bps(CPP, [])
        r.check(first is not None and first < 2 and rate > 60, f"{e}: first line after {first:.2f}s, then {rate:.0f} a second")
    notes = [o for o in r.d.outputs(0) if "looking for" in o]
    r.check(notes == ["Logpoint: looking for Nope in every module, this can take a while.\n"], f"{notes}")


def sc_edits(r):
    """1500 breakpoint edits in a row, with hits in between: none refused, no stray stop."""
    r.go()
    n, bad = len(r.d.events), []
    for i in range(1500):
        a = r.bps(CPP, [{"line": WORK, "logMessage": "LP {Local} " + str(i)}] if i % 2 else [])
        if not a.get("success"):
            bad.append((i, a.get("message")))
    stops = [e for e in r.d.events[n:] if e.get("event") == "stopped"]
    r.check(not bad and not stops, f"refused {bad[:3]}, stops {len(stops)}")
    r.check(len(r.value("{Local}", WORK)[0]) == 2, "logpoint still works")
    log = open(ERR, encoding="utf-8", errors="replace").read()
    print("      engine refused an interrupt", log.count("tried again"), "times; resent", log.count("no break-in"))


def sc_mismatch(r):
    """names_lib.pdb from another build: nothing is called from that DLL, the rest works."""
    r.go()
    r.table([("Lib.Get()", "<error: Get is inlined here, no copy to call>"), ("LibFree(3)", "<error: no function LibFree>"),
             ("Lib.Value", "77"), ("Twice(4)", "8")], WORK)
    r.check("the PDB doesn't match names_lib.dll" in open(ERR, encoding="utf-8", errors="replace").read(), "mismatch noticed")


def sc_patched(r):
    """A function that Live Coding replaced: its first instruction jumps to the new code."""
    r.go()
    r.table([("Patched(1)", "501"), ("PatchedNew(1)", "501")], WORK)


def baseline(old):
    """Same process, old adapter then new: every expression without a call prints the same text."""
    texts = {}
    t = None
    for name, exe in (("old", old), ("new", dbgeng_probe.ADAPTER)):
        dbgeng_probe.ADAPTER = exe
        r = Run.__new__(Run)
        if t is None:
            r.__init__("baseline")
            t = r.t
        else:
            r.name, r.fails, r.t, r.out = "baseline", [], t, os.path.join(HERE, "out_names_baseline.txt")
            r.timer = threading.Timer(240, r.deadline)
            r.timer.daemon = True
            r.timer.start()
            r.d, _, r.tid = s.start(t.pid)
        r.go()
        texts[name] = {(l, e): r.value("a{" + e + "}b{{}}", l, p, count=2, timeout=40)[0]
                       for l, p, es in ((WORK, CPP, PLAIN), (LATE, OPT, ["this", "input", "doubled", "this->Field", "i"]))
                       for e in es}
        r.d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
        r.timer.cancel()
        time.sleep(1)
    different = [(k, v, texts["new"][k]) for k, v in texts["old"].items() if v != texts["new"][k] or len(v) != 2]
    for d in different:
        print("    FAIL", d)
    print(f"RESULTS baseline: {len(texts['old'])} expressions, {len(different)} different; alive {t.poll() is None}")
    t.kill()


class Tee:
    def __init__(self, *files):
        self.files = files

    def write(self, text):
        for f in self.files:
            f.write(text)

    def flush(self):
        for f in self.files:
            f.flush()


def main():
    sys.argv[2:] = [os.path.abspath(a) if a.endswith(".exe") else a for a in sys.argv[2:]]
    os.makedirs(LOGS)
    sys.stdout = Tee(sys.stdout, open(os.path.join(LOGS, "run.txt"), "w", encoding="utf-8"))
    print("adapter", dbgeng_probe.ADAPTER)
    if sys.argv[1:2] == ["baseline"]:
        return baseline(sys.argv[2])
    all_ = {k[3:]: v for k, v in globals().items() if k.startswith("sc_")}
    results = {}
    for name in sys.argv[1:] or all_:
        print(f"== {name}: {(all_[name].__doc__ or '').strip()}", flush=True)
        if name == "mismatch":
            shutil.copy(os.path.join(HERE, "names_lib.pdb"), os.path.join(HERE, "names_lib.keep"))
            shutil.copy(os.path.join(HERE, "names.pdb"), os.path.join(HERE, "names_lib.pdb"))
        r = Run(name, *(["patched"] if name == "patched" else []))
        t0 = time.time()
        try:
            all_[name](r)
            r.finish()
        except Exception as e:
            r.check(False, f"harness: {e!r}")
            r.deadline()
            r.timer.cancel()
        if name == "mismatch":
            shutil.move(os.path.join(HERE, "names_lib.keep"), os.path.join(HERE, "names_lib.pdb"))
        results[name] = "PASS" if not r.fails else f"{len(r.fails)} FAIL"
        print(f"== {name}: {results[name]} in {time.time() - t0:.0f}s", flush=True)
    print("RESULTS", results)


if __name__ == "__main__":
    main()
