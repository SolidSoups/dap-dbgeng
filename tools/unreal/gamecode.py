"""Calls by name in DarkSwarm's own code, without anyone playing: starts an editor that waits for the debugger and
then runs two of the project's automation tests, which go through game functions taking structs by reference.
usage: python -I -X utf8 gamecode.py        (outer timeout: 12 min or more; it closes the editor it started)"""
import ctypes
import os
import re
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
src = open(os.path.join(HERE, "edtest.py"), encoding="utf-8").read()
ns = {"__name__": "ed", "__file__": os.path.join(HERE, "edtest.py")}
exec(compile(src[:src.rindex("\nmain()")], "edtest.py", "exec"), ns)
log = ns["log"]
GAME = r"C:\repositories\darkswarm"
EXE = r"C:\Program Files\Epic Games\UE_5.8\Engine\Binaries\Win64\UnrealEditor-Win64-DebugGame.exe"
GEOMETRY = GAME + r"\Source\DarkSwarm\MapGenerator\Solver\DS_MapSolverGeometry.cpp"
QUERIES = GAME + r"\Source\DarkSwarm\SwarmSystem\Combat\DS_SwarmQueries.cpp"


def line_of(path, text, after=""):
    lines = open(path, encoding="utf-8-sig").read().splitlines()
    start = next(i for i, l in enumerate(lines) if after in l)
    return next(i for i in range(start, len(lines)) if text in lines[i]) + 1


def targets(pid):
    """Two FDS_DamageTarget made by this script in the editor's memory: none, and crawler 3."""
    k = ctypes.windll.kernel32
    k.OpenProcess.restype = k.VirtualAllocEx.restype = ctypes.c_void_p
    k.VirtualAllocEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong]
    k.WriteProcessMemory.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p]
    h = k.OpenProcess(0x28, False, pid)
    page = k.VirtualAllocEx(h, None, 4096, 0x3000, 4)
    data = struct.pack("<Qi", 0, -1).ljust(64, b"\0") + struct.pack("<Qi", 0, 3).ljust(64, b"\0")
    assert k.WriteProcessMemory(h, page, data, len(data), None)
    return page, page + 64


editor = subprocess.Popen([EXE, GAME + r"\DarkSwarm.uproject", "-waitforattach", "-nosound",
                           "-ExecCmds=Automation RunTests DarkSwarm.SwarmV1.QueryBox+DarkSwarm.MapGenerator.Solver.BoundsOverlap"],
                          cwd=GAME)
log(f"editor {editor.pid}")
time.sleep(5)
s = ns["Scenario"]("gamecode", editor.pid)
timer = ns["guard"](s, 540)
ok = False
try:
    s.d = ns["Dap"]("gamecode")
    s.req("initialize", {"adapterID": "dbgeng", "linesStartAt1": True, "columnsStartAt1": True, "pathFormat": "path"}, 10)
    n = s.d.mark()
    s.req("attach", {"processId": editor.pid, "stopAtEntry": True, "dbgengPath": "C:/Windows/System32/dbgeng.dll"}, 90)
    s.req("configurationDone", timeout=10)
    s.tid = s.d.wait_event("stopped", 60, n)["body"].get("threadId")
    none, crawler = targets(editor.pid)
    T = "((FDS_DamageTarget*)0x%x)"
    query = ["Center.IsZero()", "HalfExtent.IsZero()", "Extent.IsZero()", "HalfExtent.X", "Context.Storage.CountOccupied()",
             "Context.Storage.AliveCount", "Context.Storage.GetNumAlive()", (T % none) + "->GetKind()", (T % crawler) + "->GetKind()",
             (T % crawler) + "->GetKind() != EDS_DamageTargetKind::None", (T % none) + "->GetKind() != EDS_DamageTargetKind::None",
             (T % crawler) + "->IsValid()", (T % crawler) + "->Crawler.Slot"]
    bounds = ["A.Center.IsZero()", "A.Center.X", "A.Center.Y", "B.Center.IsZero()", "B.Center.X", "B.Center.Y", "B"]
    todo = []
    for path, line, es in [(QUERIES, line_of(QUERIES, "Context.Grid.ForEachInBounds", "::QueryBox("), query),
                           (GEOMETRY, line_of(GEOMETRY, "{", "::DoBoundsOverlap(") + 1, bounds)]:
        todo.append((path, line, "LPG" + os.path.basename(path)[3:4] + " " + " | ".join("{" + e + "}" for e in es)))
    n = s.cont()
    t0, quiet = time.time(), None
    while time.time() - t0 < 420 and editor.poll() is None:
        time.sleep(1)
        if todo:  # refused until the game's module is loaded
            path, line, text = todo[0]
            a = s.req("setBreakpoints", {"source": {"path": path}, "breakpoints": [{"line": line, "logMessage": text}]}, 60)
            if ((a.get("body") or {}).get("breakpoints") or [{}])[0].get("verified"):
                log(f"  logpoint at {os.path.basename(path)}:{line} after {time.time() - t0:.0f}s")
                todo.pop(0)
        stops = s.d.evs(n, "stopped")
        if stops:
            log(f"  stop: {stops[-1]['body'].get('description')}")
            s.tid = stops[-1]["body"].get("threadId") or s.tid
            n2 = s.cont()
            s.first = getattr(s, "first", n)
            n = n2
        if len(s.d.lp_lines(0, "LPG")) >= 13 and quiet is None:
            quiet = time.time()
        if quiet and time.time() - quiet > 10:
            break
    lines = s.d.lp_lines(0, "LPG")
    log(f"  {len(lines)} lines after {time.time() - t0:.0f}s")
    qs = [l[5:].strip().split(" | ") for l in lines if l.startswith("LPGS")]
    bs = [l[5:].strip().split(" | ") for l in lines if l.startswith("LPGM")]
    for q in qs:
        log("   Q " + str(dict(zip(query, q))))
    for b in bs[:4]:
        log("   B " + str(dict(zip(bounds, b))))
    s.check(len(qs) >= 3 and all(q[0] == "true" and q[1] == q[2] == "false" for q in qs), "FVector::IsZero on reference arguments and a local")
    s.check(len(qs) >= 3 and all(q[4] == q[5] for q in qs) and len({q[4] for q in qs}) == 2, "CountOccupied() equals AliveCount, 8 then 7")
    s.check(all("inlined here" in q[6] and "inlined here" in q[11] for q in qs), "GetNumAlive and IsValid: inlined")
    s.check(all("None" in q[7] and "Crawler" in q[8] and q[9] == "true" and q[10] == "false" for q in qs), "GetKind by name, and compared")
    zero = lambda x, y: "true" if float(x) == 0 and float(y) == 0 else "false"
    s.check(len(bs) >= 8 and all(b[0] == zero(b[1], b[2]) and b[3] == zero(b[4], b[5]) for b in bs) and len({b[3] for b in bs}) == 2,
            f"FVector2D::IsZero equals the fields in {len(bs)} hits")
finally:
    timer.cancel()
    timer = ns["guard"](s, 45)
    s.teardown()
    timer.cancel()
    ok = not s.problems
    ns["editor_health"](editor.pid, "after detach")
    subprocess.run(["powershell", "-NoProfile", "-Command",
                    f"$p = Get-Process -Id {editor.pid} -EA SilentlyContinue; if ($p) {{ [void]$p.CloseMainWindow(); [void]$p.WaitForExit(90000); $p.HasExited }}"])
    if editor.poll() is None:
        log("  the editor didn't close; ending the one this script started")
        editor.kill()
    log(f"== gamecode: {'PASS' if ok else 'FAIL ' + str(s.problems)}; editor exit {editor.wait(30)}")
