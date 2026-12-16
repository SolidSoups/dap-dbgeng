"""The rules for Unreal's inlined helpers (src/debugger/inlined_rules.cpp) on inlined.exe and other.exe (build.cmd first).
usage: python -I -X utf8 inlined.py        DAPDBGENG=<exe> picks another adapter"""
import os
import re
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "inlined.cpp")
LINE = next(n for n, t in enumerate(open(CPP), 1) if "// LOOP LINE" in t)
P = "~0x[0-9a-f]{16} AActor\\*"
INLINED = lambda name: f"<error: {name} is inlined here, no copy to call>"
INVALID = "~<error: there is no valid .*>"
RIGHT = [
    ("Empty.Num()", "0"), ("One.Num()", "1"), ("Items.Num()", "5"), ("Big.Num()", "5000000000"), ("Inline.Num()", "3"),
    ("Broken.Num()", INVALID), ("Empty.IsEmpty()", "true"), ("Items.IsEmpty()", "false"), ("!Items.IsEmpty()", "true"),
    ("Items.Num() > 0", "true"), ("Empty.Num() > 0", "false"), ("Items.Num() == 5", "true"), ("Items.Num() == One.Num()", "~<error: .*"),
    ("Items.IsValidIndex(0)", "true"), ("Items.IsValidIndex(4)", "true"), ("Items.IsValidIndex(5)", "false"),
    ("Items.IsValidIndex(-1)", "false"), ("Empty.IsValidIndex(0)", "false"), ("Big.IsValidIndex(4999999999)", "true"),
    ("Items.Max()", INLINED("Max")),
    ("Set.Num()", "4"), ("SetEmpty.Num()", "0"), ("SetHoles.Num()", "7"), ("SetGone.Num()", "0"), ("SetGone.IsEmpty()", "true"),
    ("SetHoles.IsEmpty()", "false"), ("Map.Num()", "7"), ("MapGone.Num()", "0"), ("MapGone.IsEmpty()", "true"), ("Map.IsEmpty()", "false"),
    ("Text.Len()", "5"), ("NoText.Len()", "0"), ("OnlyZero.Len()", "0"), ("Text.IsEmpty()", "false"), ("NoText.IsEmpty()", "true"),
    ("OnlyZero.IsEmpty()", "true"),
    ("IsValid(Live)", "true"), ("::IsValid(Live)", "true"), ("!IsValid(Live)", "false"), ("IsValid(Far)", "true"), ("IsValid(Garbage)", "false"),
    ("!IsValid(Garbage)", "true"), ("IsValid(Unreachable)", "false"), ("IsValid(Rooted)", "true"), ("IsValid(Null)", "false"),
    ("IsValid(Wrong)", INVALID), ("IsValid(Unknown)", INVALID), ("IsValid(OutOfRange)", INVALID), ("IsValid(NoChunk)", INVALID),
    ("IsValid(NotObject)", "~<error: .*"), ("IsValid(Target.Actor)", "true"), ("IsValid(Dead.Actor)", "false"), ("IsValid(Nobody.Actor)", "false"),
    ("IsValid(Unresolved.Actor)", "~<error: the object isn't loaded yet.*"), ("IsValid(Live) == true", "true"),
    ("Target.Weak.IsValid()", "true"), ("Dead.Weak.IsValid()", "false"), ("Nobody.Weak.IsValid()", "false"), ("Stale.IsValid()", "false"),
    ("Gone.IsValid()", "false"), ("FarWeak.IsValid()", "true"), ("Lost.IsValid()", "false"), ("Unresolved.Weak.IsValid()", INVALID),
    ("Stale.IsStale()", INLINED("IsStale")), ("Stale.Get(true)", INLINED("Get")),
    ("Target.Weak.Get()", P), ("Target.Weak.Get() == Live", "true"), ("FarWeak.Get() == Far", "true"), ("Dead.Weak.Get()", "nullptr"),
    ("Stale.Get()", "nullptr"), ("Target.Weak.Get()->GetHealth()", "100"), ("Target.Weak.Get()->Health", "100"),
    ("Stale.Get()->GetHealth()", "<error: AActor pointer is null>"), ("Stale.Get()->Health", "<error: AActor pointer is null>"),
    ("Target.Actor.Get()", P), ("Target.Actor.Get() == Live", "true"), ("Target.Actor.Get()->GetHealth()", "100"), ("Nobody.Actor.Get()", "nullptr"),
    ("Nobody.Actor.Get()->GetHealth()", "<error: AActor pointer is null>"), ("Unresolved.Actor.Get()", "~<error: the object isn't loaded yet.*"),
    ("Target.IsValid()", INLINED("IsValid")),
]
OTHER = [(e, INLINED(re.search(r"(\w+)\(", e)[1])) for e in (
    "Items.Num()", "Items.IsEmpty()", "Items.IsValidIndex(0)", "Text.Len()", "Set.Num()", "Set.IsEmpty()", "Map.Num()", "Target.Weak.IsValid()",
    "Target.Weak.Get()")] + [("IsValid(Live)", "true")]


def run(exe, rows):
    t = subprocess.Popen([os.path.join(HERE, exe)])
    d = None

    def deadline():
        print("DEADLINE", flush=True)
        if d:
            d.proc.kill()
        t.kill()
        os._exit(2)

    timer = threading.Timer(120, deadline)
    timer.daemon = True
    timer.start()
    time.sleep(0.4)
    d, _, tid = s.start(t.pid)
    d.request("continue", {"threadId": tid})
    wrong, slowest = 0, 0
    for number, (expression, want) in enumerate(rows):
        n = len(d.events)
        d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": LINE, "logMessage":  f"LP{number} " + "{" + expression + "}|"}]}, timeout=30)
        begin, got = time.time(), []
        while time.time() - begin < 8 and len(got) < 3:
            got = [o.strip().split(" ", 1)[1][:-1] for o in d.outputs(n) if o.startswith(f"LP{number} ")]
            time.sleep(0.005)
        slowest = max(slowest, time.time() - begin)
        if len(got) < 3 or not all(re.fullmatch(want[1:], g) if want[0] == "~" else g == want for g in got):
            wrong += 1
            print(f"    WRONG {expression}: {got[:2]}, want {want}", flush=True)
    d.request("disconnect", {"terminateDebuggee": False})
    time.sleep(0.5)
    print(f"{exe}: {len(rows) - wrong} of {len(rows)} right, slowest {slowest:.2f} s, target {'alive' if t.poll() is None else 'DEAD'}", flush=True)
    timer.cancel()
    t.kill()


run("inlined.exe", RIGHT)
run("other.exe", OTHER)
