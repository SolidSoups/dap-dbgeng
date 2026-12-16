"""Logpoint + breakpoint scenarios against a live Unreal editor, the way Neovim drives the adapter.

usage: python -I -X utf8 edtest.py <editor pid> scenario ...   (or "all")

Every scenario runs in its own adapter process and starts from the editor running with no breakpoints.
Per scenario, logs/<run>/<scenario>.dap.jsonl holds every DAP message (with time), <scenario>.stderr.txt the
adapter's stderr. summary.log holds one line per check. A scenario that fails, times out or throws still
detaches, checks the editor, and the next scenario starts clean. If the editor dies, the run stops: the rest
would test nothing.
"""
import ctypes
import ctypes.wintypes as wt
import json
import os
import random
import re
import subprocess
import sys
import threading
import time
import traceback

ADAPTER = os.environ.get("DAPDBGENG", r"C:\Users\elima\src\dap-dbgeng\build\windows-x64-release\src\dap-dbgeng.exe")
ENGINE = r"C:\Program Files\Epic Games\UE_5.8\Engine\Source\Runtime"
SLATE = ENGINE + r"\Slate\Private\Framework\Application\SlateApplication.cpp"
SLEEP = ENGINE + r"\Core\Private\Windows\WindowsPlatformProcess.cpp"
L_LOG = 1631      # FScopeLock in FSlateApplication::Tick, game thread, every frame (local TickType)
L_LOG2 = 1648     # if (EnumHasAnyFlags(TickType, PlatformAndInput)), same function
L_BP = 1640       # float DeltaTime = GetDeltaTime();
L_BP2 = 1678      # LastTickTime = CurrentTime; in TickTime (called from Tick)
L_SLEEP = 1876    # uint32 Milliseconds = ... in FWindowsPlatformProcess::SleepNoStats, many threads

HERE = os.path.dirname(os.path.abspath(__file__))
RUN = time.strftime("%H%M%S")
LOGDIR = os.path.join(HERE, "logs", RUN)
os.makedirs(LOGDIR, exist_ok=True)
SUMMARY = open(os.path.join(LOGDIR, "summary.log"), "a", encoding="utf-8")
T0 = time.time()


def log(msg):
    line = f"[{time.time() - T0:7.1f}s] {msg}"
    print(line, flush=True)
    SUMMARY.write(line + "\n")
    SUMMARY.flush()


# ---------------------------------------------------------------- process helpers
def alive(pid):
    h = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)
    if not h:
        return False, None
    code = wt.DWORD()
    ctypes.windll.kernel32.GetExitCodeProcess(h, ctypes.byref(code))
    ctypes.windll.kernel32.CloseHandle(h)
    return code.value == 259, code.value


def cpu_seconds(pid):
    h = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)
    if not h:
        return None
    c, e, k, u = wt.FILETIME(), wt.FILETIME(), wt.FILETIME(), wt.FILETIME()
    ctypes.windll.kernel32.GetProcessTimes(h, ctypes.byref(c), ctypes.byref(e), ctypes.byref(k), ctypes.byref(u))
    ctypes.windll.kernel32.CloseHandle(h)
    f = lambda t: (t.dwHighDateTime << 32 | t.dwLowDateTime) / 1e7
    return f(k) + f(u)


def responding(pid):
    """Main window answers messages (SendMessageTimeout on the editor's top window, 2 s)."""
    found = []

    @ctypes.WINFUNCTYPE(wt.BOOL, wt.HWND, wt.LPARAM)
    def cb(hwnd, _):
        p = wt.DWORD()
        ctypes.windll.user32.GetWindowThreadProcessId(hwnd, ctypes.byref(p))
        if p.value == pid and ctypes.windll.user32.IsWindowVisible(hwnd):
            found.append(hwnd)
        return True

    ctypes.windll.user32.EnumWindows(cb, 0)
    if not found:
        return None
    res = ctypes.c_size_t()
    ok = ctypes.windll.user32.SendMessageTimeoutW(found[0], 0, 0, 0, 0x0002, 2000, ctypes.byref(res))
    return bool(ok)


FRAME_COUNTER = 0  # address of GFrameCounter in the editor, found at the first attach


def frames(pid):
    """GFrameCounter, read from outside: it stands still when a debugger holds the editor."""
    h = ctypes.windll.kernel32.OpenProcess(0x0010, False, pid)
    v = ctypes.c_uint64()
    ok = h and ctypes.windll.kernel32.ReadProcessMemory(h, ctypes.c_void_p(FRAME_COUNTER), ctypes.byref(v), 8, None)
    if h:
        ctypes.windll.kernel32.CloseHandle(h)
    return v.value if ok else None


def editor_health(pid, label):
    ok, code = alive(pid)
    if not ok:
        log(f"  HEALTH {label}: editor DEAD exit code {code:#x}" if code is not None else f"  HEALTH {label}: editor GONE")
        return False
    for attempt in range(3):
        c0 = cpu_seconds(pid)
        f0 = frames(pid) if FRAME_COUNTER else None
        time.sleep(1.0)
        c1 = cpu_seconds(pid)
        r = responding(pid)
        moved = frames(pid) - f0 if f0 is not None else None
        log(f"  HEALTH {label}: alive, cpu {c1 - c0:.2f}s/s, window responding={r}, frames/s {moved}")
        if r is not False and c1 - c0 > 0.01 and moved != 0:
            return True
    log(f"  HEALTH {label}: editor FROZEN (not responding / no CPU)")
    return False


class PMC(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD)] + [(n, ctypes.c_size_t) for n in (
        "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
        "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage", "PrivateUsage")]


def private_gb(handle):
    pmc = PMC()
    pmc.cb = ctypes.sizeof(PMC)
    ctypes.windll.psapi.GetProcessMemoryInfo(handle, ctypes.byref(pmc), pmc.cb)
    return pmc.PrivateUsage / 2**30


# ---------------------------------------------------------------- DAP client with full logging
class Dap:
    def __init__(self, name):
        self.name = name
        self.trace = open(os.path.join(LOGDIR, f"{name}.dap.jsonl"), "w", encoding="utf-8")
        self.proc = subprocess.Popen([ADAPTER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=open(os.path.join(LOGDIR, f"{name}.stderr.txt"), "wb"))
        self.handle = int(self.proc._handle)
        self.seq = 0
        self.responses = {}
        self.events = []
        self.cv = threading.Condition()
        self.lock = threading.Lock()
        threading.Thread(target=self._read, daemon=True).start()

    def _t(self, direction, msg):
        with self.lock:
            self.trace.write(json.dumps({"t": round(time.time() - T0, 3), "dir": direction, "msg": msg}) + "\n")
            self.trace.flush()

    def _read(self):
        out = self.proc.stdout
        while True:
            header = b""
            while not header.endswith(b"\r\n\r\n"):
                ch = out.read(1)
                if not ch:
                    self._t("eof", {"exit": self.proc.poll()})
                    with self.cv:
                        self.cv.notify_all()
                    return
                header += ch
            length = int(header.split(b"Content-Length:")[1].split(b"\r\n")[0])
            msg = json.loads(out.read(length))
            self._t("in", msg)
            with self.cv:
                if msg["type"] == "response":
                    self.responses[msg["request_seq"]] = msg
                elif msg["type"] == "event":
                    self.events.append(msg)
                self.cv.notify_all()

    def request(self, command, args=None, timeout=20):
        self.seq += 1
        seq = self.seq
        m = {"seq": seq, "type": "request", "command": command, "arguments": args or {}}
        self._t("out", m)
        body = json.dumps(m).encode()
        try:
            self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
            self.proc.stdin.flush()
        except OSError as e:
            return {"success": False, "message": f"write failed: {e}"}
        t = time.time()
        with self.cv:
            self.cv.wait_for(lambda: seq in self.responses or self.proc.poll() is not None, timeout)
        r = self.responses.get(seq) or {"success": False, "message": f"NO ANSWER to {command} in {timeout}s"}
        r["_secs"] = time.time() - t
        return r

    def mark(self):
        with self.cv:
            return len(self.events)

    def wait_event(self, name, timeout, after):
        with self.cv:
            self.cv.wait_for(lambda: any(e["event"] == name for e in self.events[after:]) or self.proc.poll() is not None, timeout)
            for e in self.events[after:]:
                if e["event"] == name:
                    return e
        return None

    def evs(self, after, name):
        with self.cv:
            return [e for e in self.events[after:] if e["event"] == name]

    def lp_lines(self, after, prefix="LP"):
        return [e["body"]["output"] for e in self.evs(after, "output") if e["body"].get("output", "").startswith(prefix)]


# ---------------------------------------------------------------- checks
class Fail(Exception):
    pass


class Scenario:
    def __init__(self, name, pid):
        self.name, self.pid = name, pid
        self.problems = []
        self.d = None
        self.tid = None
        self.stuck = False

    def check(self, cond, what):
        log(f"    {'ok  ' if cond else 'FAIL'} {what}")
        if not cond:
            self.problems.append(what)
        return cond

    def req(self, command, args=None, timeout=20, must=True):
        r = self.d.request(command, args, timeout)
        if must and not r.get("success"):
            self.check(False, f"{command} failed: {r.get('message')} ({r['_secs']:.1f}s)")
        elif r["_secs"] > 3:
            log(f"    slow: {command} took {r['_secs']:.1f}s")
        return r

    def attach(self):
        self.d = Dap(self.name)
        self.req("initialize", {"adapterID": "dbgeng", "linesStartAt1": True, "columnsStartAt1": True, "pathFormat": "path"}, 10)
        n = self.d.mark()
        # what lua/config/unreal.lua sends (stopAtEntry true; breakpoints after the attach stop)
        a = self.req("attach", {"processId": self.pid, "stopAtEntry": True, "dbgengPath": "C:/Windows/System32/dbgeng.dll"}, 90)
        self.req("configurationDone", timeout=10)
        s = self.d.wait_event("stopped", 60, n)
        self.check(bool(s), f"attach stop ({a['_secs']:.1f}s)")
        self.tid = s["body"].get("threadId") if s else None
        global FRAME_COUNTER
        if s and not FRAME_COUNTER:
            m = re.search(r"= ([0-9a-f]{8}`[0-9a-f]{8})", self.repl("? UnrealEditor_Core!GFrameCounter", 60))
            FRAME_COUNTER = int(m.group(1).replace("`", ""), 16) if m else 0
            self.check(FRAME_COUNTER, "found GFrameCounter")

    def set_bps(self, path, bps, label=""):
        r = self.req("setBreakpoints", {"source": {"path": path}, "breakpoints": bps}, 30)
        got = (r.get("body") or {}).get("breakpoints", [])
        ver = [b.get("verified") for b in got]
        self.check(r.get("success") and all(ver), f"setBreakpoints {label} {[b.get('line') for b in bps]} verified={ver} lines={[b.get('line') for b in got]} ({r['_secs']:.2f}s)")
        return got

    def cont(self):
        n = self.d.mark()
        r = self.req("continue", {"threadId": self.tid}, 10)
        return n

    def repl(self, cmd, timeout=20):
        r = self.req("evaluate", {"expression": cmd, "context": "repl"}, timeout, must=False)
        return (r.get("body") or {}).get("result", r.get("message", "")) or ""

    def bp_address(self, line_hint):
        out = self.repl("bl")
        # e.g. " 1 e Disable Clear  00007ffa`1234abcd     0001 (0001)  0:**** UnrealEditor_Slate!..."
        addrs = re.findall(r"\b([0-9a-f]{8}`[0-9a-f]{8})\b", out)
        return [a.replace("`", "").lstrip("0") for a in addrs], out

    def rip(self):
        out = self.repl("r rip")
        m = re.search(r"rip=([0-9a-f]+)", out)
        return m.group(1).lstrip("0") if m else None

    def wait_stop(self, n, what, timeout=15):
        s = self.d.wait_event("stopped", timeout, n)
        if not self.check(bool(s), f"{what}: stopped event"):
            return None
        self.tid = s["body"].get("threadId") or self.tid
        st = self.req("stackTrace", {"threadId": self.tid, "startFrame": 0, "levels": 20}, 20)
        frames = (st.get("body") or {}).get("stackFrames", [])
        top = frames[0] if frames else {}
        log(f"      {what}: '{s['body'].get('description')}' reason={s['body'].get('reason')} at {top.get('name', '?')[:70]} line {top.get('line')}")
        return s, top, frames

    def inspect_like_dap_view(self, top):
        """What nvim-dap + dap-view send at a stop: threads, scopes, variables, a hover."""
        self.req("threads", timeout=10)
        sc = self.req("scopes", {"frameId": top.get("id", 0)}, 20)
        for scope in (sc.get("body") or {}).get("scopes", [])[:2]:
            v = self.req("variables", {"variablesReference": scope["variablesReference"]}, 20)
            vs = (v.get("body") or {}).get("variables", [])
            if vs and vs[0].get("variablesReference"):
                self.req("variables", {"variablesReference": vs[0]["variablesReference"]}, 20)
        self.req("evaluate", {"expression": "this", "frameId": top.get("id", 0), "context": "hover"}, 20, must=False)

    def assert_at_bp(self, expected_addrs, what):
        r = self.rip()
        self.check(r is not None and r in expected_addrs, f"{what}: rip {r} is a breakpoint address {expected_addrs}")

    def run_free(self, secs, label, expect_lines=None, prefix="LP"):
        n = self.d.mark()
        f0 = frames(self.pid)
        time.sleep(secs - 0.5)
        f1 = frames(self.pid)
        time.sleep(0.5)
        f2 = frames(self.pid)
        self.check(f0 is not None and f2 > f1 > f0, f"{label}: editor still running, frames {f0} -> {f1} -> {f2}")
        lines = self.d.lp_lines(n, prefix)
        stops = [e["body"].get("description") for e in self.d.evs(n, "stopped")]
        gone = self.d.proc.poll()
        log(f"      {label}: {len(lines)} '{prefix}' lines in {secs}s, stops {stops}, adapter {private_gb(self.d.handle):.2f} GB, sample {lines[-1].strip()[:80] if lines else None!r}")
        self.check(gone is None, f"{label}: adapter still running")
        self.check(not stops, f"{label}: no unexpected stops")
        if expect_lines is not None:
            self.check(len(lines) >= expect_lines, f"{label}: at least {expect_lines} lines")
        return lines

    def teardown(self):
        if self.d is None:
            return
        if self.d.proc.poll() is None:
            r = self.d.request("disconnect", {"terminateDebuggee": False}, 20)
            self.check(r.get("success"), f"disconnect ({r['_secs']:.1f}s) {r.get('message', '')}")
            try:
                self.d.proc.wait(10)
            except subprocess.TimeoutExpired:
                log("    adapter still running 10 s after disconnect; leaving it (killing it could take the editor)")
                self.check(False, "adapter exited after disconnect")
                self.stuck = True
        else:
            self.check(False, f"adapter had exited with {self.d.proc.poll():#x} before teardown")
        time.sleep(4)


# ---------------------------------------------------------------- scenarios
def sc_log_hot(s):
    """A logpoint on a line hit every frame, 15 s."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}])
    s.cont()
    s.run_free(15, "logging", expect_lines=30)


def sc_log_then_break(s):
    """Logging, then a breakpoint added while running: stop, inspect, step over/in/out, continue to it again."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}])
    s.cont()
    s.run_free(3, "logging before the breakpoint", expect_lines=5)
    n = s.d.mark()
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}, {"line": L_BP}], "add bp while running")
    got = s.wait_stop(n, "breakpoint added while running")
    if not got:
        return
    addrs, _ = s.bp_address(L_BP)
    s.assert_at_bp(addrs, "first stop")
    s.inspect_like_dap_view(got[1])
    for i in range(3):
        n = s.d.mark()
        s.req("next", {"threadId": s.tid}, 15)
        g = s.wait_stop(n, f"step over {i + 1}")
        if g:
            s.inspect_like_dap_view(g[1])
    n = s.d.mark()
    s.req("stepIn", {"threadId": s.tid}, 15)
    s.wait_stop(n, "step in")
    n = s.d.mark()
    s.req("stepOut", {"threadId": s.tid}, 15)
    s.wait_stop(n, "step out")
    n = s.cont()
    got = s.wait_stop(n, "continue to the breakpoint again")
    if got:
        s.assert_at_bp(addrs, "second stop")
        lines = s.d.lp_lines(n)
        log(f"      logpoint lines between the two stops: {len(lines)}")
    # remove the breakpoint while stopped (F9 in Neovim), continue, logging must go on
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}], "remove bp while stopped")
    s.cont()
    s.run_free(5, "logging after removing the breakpoint", expect_lines=10)


def sc_step_out_near_log(s):
    """The crash pattern: logpoint active, breakpoint, Step Out (Shift+F11) several times, continue."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}, {"line": L_BP2}])
    n = s.cont()
    got = s.wait_stop(n, "breakpoint in TickTime")
    if not got:
        return
    addrs, _ = s.bp_address(L_BP2)
    s.assert_at_bp(addrs, "stop in TickTime")
    for i in range(2):
        n = s.d.mark()
        s.req("stepOut", {"threadId": s.tid}, 15)
        g = s.wait_stop(n, f"step out {i + 1}")
        if g:
            s.inspect_like_dap_view(g[1])
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}], "remove bp")
    s.cont()
    s.run_free(5, "logging after step outs", expect_lines=10)


def sc_edit_while_running(s):
    """Editing logpoints while they fire, like typing in Neovim: 12 edits, add/remove, convert to breakpoint and back."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP v0 {TickType}"}])
    s.cont()
    s.run_free(2, "v0", expect_lines=3)
    for i in range(1, 9):
        bps = [{"line": L_LOG, "logMessage": f"LP v{i} {{TickType}}"}]
        if i % 2:
            bps.append({"line": L_LOG2, "logMessage": f"LP2 v{i} {{DeltaTime}}"})
        s.set_bps(SLATE, bps, f"edit {i}")
        time.sleep(0.4)
    lines = s.run_free(3, "after edits", expect_lines=5)
    s.check(any("v8" in l for l in lines[-5:]), "latest message (v8) is the one logged")
    # convert the logpoint line to a plain breakpoint while running: must stop there
    n = s.d.mark()
    s.set_bps(SLATE, [{"line": L_LOG}], "logpoint -> breakpoint")
    got = s.wait_stop(n, "converted breakpoint")
    if got:
        addrs, _ = s.bp_address(L_LOG)
        s.assert_at_bp(addrs, "converted stop")
        s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP back {TickType}"}], "breakpoint -> logpoint while stopped")
        s.cont()
        s.run_free(4, "back to logging", expect_lines=5)


def sc_pause_while_logging(s):
    """Pause (F6) and continue five times while a logpoint fires."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}])
    s.cont()
    s.run_free(2, "logging", expect_lines=3)
    for i in range(5):
        n = s.d.mark()
        s.req("pause", {"threadId": s.tid or 1}, 10)
        got = s.wait_stop(n, f"pause {i + 1}")
        if got:
            s.inspect_like_dap_view(got[1])
        s.cont()
        s.run_free(1.5, f"after pause {i + 1}", expect_lines=1)


def sc_multithread_log(s):
    """A logpoint on a line many threads run (FWindowsPlatformProcess::SleepNoStats), with pause/continue and removal."""
    got = s.set_bps(SLEEP, [{"line": L_SLEEP, "logMessage": "LPS s={Seconds}"}])
    s.cont()
    lines = s.run_free(8, "multi-thread logging", prefix="LPS")
    log(f"      distinct texts: {len(set(lines))}; first {lines[:2]}")
    for i in range(2):
        n = s.d.mark()
        s.req("pause", {"threadId": s.tid or 1}, 10)
        g = s.wait_stop(n, f"pause {i + 1}")
        s.cont()
        s.run_free(2, f"after pause {i + 1}", prefix="LPS")
    s.set_bps(SLEEP, [], "remove while running")
    s.run_free(4, "after removal", prefix="LPS")


def sc_condition_and_log(s):
    """Old path next to the new one: a false condition (still in the callback) plus a logpoint, 10 s."""
    # 1640 is inside inlined GetDeltaTime, where TickType is optimized out: a
    # condition there can't be evaluated and stops by design. 1631 reads it.
    s.set_bps(SLATE, [{"line": L_LOG, "condition": "TickType == 99"},
                      {"line": L_LOG2, "logMessage": "LP tick={TickType}"}])
    s.cont()
    s.run_free(10, "logpoint + false condition", expect_lines=20)


def sc_detach_while_logging(s):
    """Detach (Shift+F5) with a logpoint still set and firing; the next scenario reattaches."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP tick={TickType}"}])
    s.cont()
    s.run_free(3, "logging before detach", expect_lines=5)


def sc_slow_eval_edits(s):
    """Trigger of the 2026-12-14 hang: a logpoint whose expression fails slowly, edited and paused while it fires."""
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LP ok {TickType}"},
                      {"line": L_LOG2, "logMessage": "LP2 bad {DeltaTime}"}])
    s.cont()
    s.run_free(3, "slow logpoint firing")
    for i in range(6):
        bps = [{"line": L_LOG, "logMessage": f"LP e{i} {{TickType}}"}, {"line": L_LOG2, "logMessage": f"LP2 bad{i} {{DeltaTime}}"}]
        s.set_bps(SLATE, bps, f"edit {i}")
        time.sleep(0.3)
    for i in range(3):
        n = s.d.mark()
        s.req("pause", {"threadId": s.tid or 1}, 10)
        g = s.wait_stop(n, f"pause {i + 1}")
        if g:
            s.inspect_like_dap_view(g[1])
        s.cont()
        time.sleep(1)
    s.set_bps(SLATE, [], "clear while running")
    s.run_free(2, "after clearing")


def sc_cond_true_rip(s):
    """Root cause 26 pattern: a true condition, 10 stops; at each: rip = bp address, inspect, Step Out, continue."""
    s.set_bps(SLATE, [{"line": L_LOG, "condition": "TickType != 99"}])
    addrs = None
    for i in range(10):
        n = s.cont()
        g = s.wait_stop(n, f"true condition stop {i + 1}")
        if not g:
            return
        if addrs is None:
            addrs, _ = s.bp_address(L_LOG)
        s.assert_at_bp(addrs, f"stop {i + 1}")
        s.inspect_like_dap_view(g[1])
        if i % 3 == 0:
            n = s.d.mark()
            s.req("stepOut", {"threadId": s.tid}, 15)
            s.wait_stop(n, f"step out after stop {i + 1}")
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after clearing")


def sc_cond_false_run(s):
    """A false condition on an every-frame line for 15 s, then make it true while running: must stop at once."""
    s.set_bps(SLATE, [{"line": L_LOG, "condition": "TickType == 99"}])
    s.cont()
    s.run_free(15, "false condition (enum vs number, needs the ?? fallback)")
    n = s.d.mark()
    s.set_bps(SLATE, [{"line": L_LOG, "condition": "TickType != 99"}], "make it true while running")
    g = s.wait_stop(n, "now-true condition")
    if g:
        addrs, _ = s.bp_address(L_LOG)
        s.assert_at_bp(addrs, "now-true stop")
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after clearing")


def sc_hit_count(s):
    """Hit count 25 on an every-frame line, then '% 10' for 6 stops."""
    s.set_bps(SLATE, [{"line": L_BP, "hitCondition": "25"}])
    n = s.cont()
    g = s.wait_stop(n, "hit 25", timeout=30)
    s.set_bps(SLATE, [{"line": L_BP, "hitCondition": "% 10"}], "% 10")
    for i in range(6):
        n = s.cont()
        s.wait_stop(n, f"every 10th, stop {i + 1}", timeout=20)
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after clearing")


def sc_step_over_skipped(s):
    """Step over TickTime() while a false condition sits inside it (a lost step until 2026-12-16)."""
    s.set_bps(SLATE, [{"line": 1655}, {"line": L_BP2, "condition": "CurrentTime < 0"}])
    n = s.cont()
    g = s.wait_stop(n, "stop on the TickTime() call")
    if not g:
        return
    n = s.d.mark()
    s.req("next", {"threadId": s.tid}, 15)
    g = s.wait_stop(n, "step over TickTime()")
    if g:
        s.check(g[1].get("line") == 1658 and g[0]["body"].get("reason") == "step", "step over ended as a step at line 1658")
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after clearing")


def sc_set_fields(s):
    """Fields of `this`: set in the console, read back, put back. (From Locals the engine refuses fields behind a pointer.)"""
    s.set_bps(SLATE, [{"line": L_LOG}])
    n = s.cont()
    if not s.wait_stop(n, "stop in FSlateApplication::Tick"):
        return
    frame = s.req("stackTrace", {"threadId": s.tid, "startFrame": 0, "levels": 1})["body"]["stackFrames"][0]["id"]
    this = s.req("evaluate", {"expression": "this", "frameId": frame, "context": "watch"})["body"]

    def fields(reference):
        return s.req("variables", {"variablesReference": reference}, 60)["body"]["variables"]

    children = fields(this["variablesReference"])
    s.check(any(v.get("memoryReference") for v in children), "fields have an address")
    for name, new in [("Scale", "2"), ("DragTriggerDistance", "7"), ("bRenderOffScreen", "1")]:
        read = lambda: s.req("evaluate", {"expression": "this->" + name, "frameId": frame, "context": "watch"})["body"]["result"]
        old = read()
        s.repl(f"?? this->{name} = {new}")
        now = read()
        s.repl(f"?? this->{name} = {dict(true='1', false='0').get(old, old)}")
        s.check(now != old and read() == old, f"console `?? this->{name} = {new}`: {old} -> {now} -> {read()}")
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after setting fields")


def next_lines(line, platform):
    """Where a step over from a line of FSlateApplication::Tick may end. Slate ticks the platform part and the time part
    in turns, or both: without the first (platform False) the second must run."""
    return {1640: [1648], 1648: [1650, 1653], 1650: [1653], 1653: [1655, 1658] if platform else [1655], 1655: [1658],
            1658: [1664], 1664: [1666]}.get(line)


def sc_session(s):
    """Five minutes of a user's debugging: a logpoint with a call in stepped code, one that many threads run, and step
    over/in/out, pause, continue and edits at a person's pace. Every step must end on its line, as a step."""
    rnd = random.Random(int(os.environ.get("SEED", "1")))
    busy = [{"line": L_BP2, "logMessage": "LP {IsTicking()}"}]
    stop_here = {"line": L_BP, "condition": "(int)TickType == 255"} if os.environ.get("CONDITIONAL") else {"line": L_BP}
    sleep_log = [{"line": L_SLEEP, "logMessage": "LP sleep {Seconds}"}]
    s.set_bps(SLEEP, sleep_log, "many threads")
    s.set_bps(SLATE, busy + [stop_here])
    counts, wrong = {}, []

    def count(what):
        counts[what] = counts.get(what, 0) + 1

    def step(command, lines, what, edit=False):
        n = s.d.mark()
        s.req(command, {"threadId": s.tid}, 15)
        if edit:
            s.set_bps(SLATE, busy + [stop_here] + ([{"line": 1658, "logMessage": "LP landed"}] if rnd.random() < 0.5 else []), "during a step")
        walker = s.tid
        g = s.wait_stop(n, what, 20)
        good = g and g[1].get("line") in lines and g[0]["body"].get("reason") == "step" and s.tid == walker
        count(what if good else "WRONG " + what)
        if not good:
            wrong.append(f"{time.strftime('%X')} {what} from {line}: {g and (g[1].get('line'), g[0]['body'].get('reason'))}, not {lines}")
        return g[1].get("line") if good else None

    end = time.time() + float(os.environ.get("SESSION_S", "300"))
    n = s.cont()
    while time.time() < end:
        at = s.wait_stop(n, "breakpoint", 30)
        if not at:
            return
        count("breakpoint")
        line = L_BP
        platform = False
        while line and next_lines(line, platform) and (line != 1664 or not platform):
            time.sleep(rnd.uniform(0.2, 0.8))
            if line == 1655 and rnd.random() < 0.5:
                if step("stepIn", [1676, 1677, 1678], "step in"):
                    time.sleep(rnd.uniform(0.2, 0.6))
                    line = step("stepOut", [1655, 1658], "step out")
                else:
                    line = None
            else:
                edit = rnd.random() < 0.2
                line = step("next", next_lines(line, platform), "step over, edited" if edit else "step over", edit)
            platform = platform or line == 1650
            if line and rnd.random() < 0.08:
                break
        if rnd.random() < float(os.environ.get("PAUSES", "0.4")):
            s.set_bps(SLATE, busy, "breakpoint off")
            n = s.cont()
            time.sleep(rnd.uniform(0.5, 2))
            n = s.d.mark()
            s.req("pause", {"threadId": s.tid}, 15)
            s.wait_stop(n, "pause", 15)
            count("pause")
            time.sleep(rnd.uniform(0.2, 0.6))
            s.set_bps(SLATE, busy + [stop_here], "breakpoint on")
        n = s.cont()
    s.wait_stop(n, "last breakpoint", 30)
    lines = s.d.lp_lines(0)
    log(f"      {counts}, {len(lines)} log lines, {len([l for l in lines if 'sleep' not in l])} with a call")
    lost = [e["body"]["output"] for e in s.d.evs(0, "output") if "step lost" in e["body"].get("output", "")]
    s.check(not wrong, f"every step ended right: {wrong[:6]}")
    s.check(not lost, f"no step was given up: {len(lost)}")
    s.check(any("true" in l or "false" in l for l in lines if "sleep" not in l), "the call printed values")
    s.set_bps(SLEEP, [], "clear")
    s.set_bps(SLATE, [], "clear")
    s.cont()
    s.run_free(3, "free after the session")


sc_session.seconds = 480


def sc_mt_condition(s):
    """Many threads through a conditional breakpoint (SleepNoStats, false), pause/continue, clear, 10 s."""
    s.set_bps(SLEEP, [{"line": L_SLEEP, "condition": "Seconds < 0"}])
    s.cont()
    s.run_free(8, "false condition, many threads", prefix="none")
    for i in range(2):
        n = s.d.mark()
        s.req("pause", {"threadId": s.tid or 1}, 10)
        s.wait_stop(n, f"pause {i + 1}")
        s.cont()
        s.run_free(2, f"after pause {i + 1}", prefix="none")
    s.set_bps(SLEEP, [], "clear while running")
    s.run_free(3, "after clearing", prefix="none")


# Function calls, through the adapter's test hook (start this script with DAPDBGENG_TEST_CALLS=1).
CORE = "UnrealEditor_Core!"
MALLOC = "{$call " + CORE + "FMemory::Malloc ptr i:64 i:0}"  # leaks 64 bytes a hit
UELOG = "{$call " + CORE + "FGenericPlatformMemory::GetConstants ptr}"  # does a UE_LOG
NAP = "{$call " + CORE + "FWindowsPlatformProcess::SleepNoStats void f:%s}"


def check_pointers(s, lines, what):
    bad = [l for l in lines if not re.fullmatch(r"LPC 0x[0-9a-f]{6,}\n", l)]
    s.check(lines and not bad, f"{what}: {len(lines)} calls, {len(set(lines))} different results, wrong {bad[:3]}")


def sc_calls(s):
    """A logpoint on the game thread every frame that allocates with the engine's allocator, then one that logs with UE_LOG."""
    s.cont()
    for what, call in [("FMemory::Malloc", MALLOC), ("UE_LOG", UELOG)]:
        s.set_bps(SLATE, [], "clear")
        s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LPC " + call}], what)
        check_pointers(s, s.run_free(8, what, expect_lines=30, prefix="LPC"), what)


def sc_calls_threads(s):
    """Allocator calls from a line many threads run, with pauses and a breakpoint on the game thread meanwhile."""
    s.set_bps(SLEEP, [{"line": L_SLEEP, "logMessage": "LPC " + MALLOC}])
    s.cont()
    check_pointers(s, s.run_free(8, "many threads", expect_lines=30, prefix="LPC"), "many threads")
    for i in range(3):
        n = s.d.mark()
        s.req("pause", {"threadId": s.tid or 1}, 10)
        s.wait_stop(n, f"pause {i + 1}")
        s.cont()
        s.run_free(2, f"after pause {i + 1}", prefix="LPC")
    n = s.d.mark()
    s.set_bps(SLATE, [{"line": L_BP}], "breakpoint meanwhile")
    s.wait_stop(n, "breakpoint on the game thread")
    s.set_bps(SLATE, [], "remove it")
    s.cont()
    s.run_free(3, "after the breakpoint", prefix="LPC")


def sc_calls_left_running(s):
    """A 2 s call on the game thread, paused in the middle: labelled stack, continue, the editor goes on."""
    n = s.cont()
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LPC " + NAP % "2.0"}])
    time.sleep(1)
    s.req("pause", {"threadId": s.tid or 1}, 10)
    s.wait_stop(n, "pause during the call")
    s.check("LPC <call failed: interrupted>\n" in s.d.lp_lines(n, "LPC"), f"line {s.d.lp_lines(n, 'LPC')}")
    th = (s.req("threads", timeout=10).get("body") or {}).get("threads", [])
    main_thread = min(th, key=lambda t: t["id"])["id"]
    for tid in [main_thread] + [t["id"] for t in th]:
        fr = (s.req("stackTrace", {"threadId": tid, "levels": 60}, 20).get("body") or {}).get("stackFrames", [])
        names = [(f.get("name") or "?") for f in fr]
        at = next((i for i, f in enumerate(names) if "function call made by" in f), None)
        if at is not None:
            break
    if s.check(at is not None, "a thread shows the labelled frame"):
        log(f"      stack: {names[max(0, at - 1):at + 5]} ... {len(names)} frames, last {names[-1]}")
        s.check("Tick" in names[at + 1], "the frame under it is the function with the logpoint")
        s.check(len(names) > at + 8, "the callers below it are there")
    s.set_bps(SLATE, [], "remove while the call is out")
    s.cont()
    time.sleep(2.5)
    s.run_free(4, "after the call returned", prefix="LPC")


def sc_calls_detach(s):
    """Detach in the middle of a 2 s call on the game thread."""
    s.cont()
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LPC " + NAP % "2.0"}])
    time.sleep(1)


def guard(s, seconds):
    """A script killed from outside while the editor is stopped leaves it frozen (it happened 2026-12-15), so
    every script ends itself first: detach, then exit. Give the outer timeout at least 60 s more than this."""
    def expire():
        log(f"  DEADLINE: {s.name} took over {seconds} s; detaching and ending the run")
        try:
            s.teardown()
        finally:
            os._exit(3)
    timer = threading.Timer(seconds, expire)
    timer.daemon = True
    timer.start()
    return timer


def values_of(s, expression, secs=1.5):
    """Runs {expression} at the game thread line: its distinct values, lines per second, time to the first line."""
    s.set_bps(SLATE, [])
    n, t = s.d.mark(), time.time()
    s.set_bps(SLATE, [{"line": L_LOG, "logMessage": "LPN " + expression}])
    s.d.wait_event("output", 40, n)
    while not s.d.lp_lines(n, "LPN") and time.time() - t < 40:
        time.sleep(0.01)
    first = time.time() - t
    m = len(s.d.lp_lines(n, "LPN"))
    time.sleep(secs)
    got = [l[4:].strip() for l in s.d.lp_lines(n, "LPN")]
    log(f"      {expression}: {sorted(set(got))[:4]}, first after {first:.2f}s, {(len(got) - m) / secs:.0f} a second")
    return set(got), (len(got) - m) / secs, first


def cost_ms(s, expression, count=100):
    """Milliseconds one {expression} takes: from a logpoint on the statement before to one with `count` of them. An editor in the background runs
    at about 3 frames a second, so lines per second say nothing."""
    spans = []
    for text in ("", ("{" + expression + "}") * count):
        s.set_bps(SLATE, [])
        n = s.d.mark()
        s.set_bps(SLATE, [{"line": L_LOG - 2, "logMessage": "LPA"}, {"line": L_LOG, "logMessage": "LPN " + text}])
        t = time.time()
        times, seen = [], 0
        while len(times) < 5 and time.time() - t < 25:
            got = len(s.d.lp_lines(n, "LP"))
            if got > seen:
                times.append(time.time())
                seen = got
            time.sleep(0.002)
        s.set_bps(SLATE, [])
        evs = [json.loads(l) for l in open(s.d.trace.name, encoding="utf-8")]
        outs = [(e["t"], e["msg"]["body"]["output"][:3]) for e in evs if e["msg"].get("event") == "output" and e["msg"]["body"]["output"].startswith("LP")][-12:]
        spans.append(min((b[0] - a[0] for a, b in zip(outs, outs[1:]) if b[1] == "LPN"), default=0))
        if not spans[-1]:
            s.check(False, f"no pair of lines for {expression}")
    ms = (spans[1] - spans[0]) * 1000 / count
    log(f"      {expression}: {ms:.2f} ms")
    return ms


def sc_names_cost(s):
    """What one expression costs at every hit."""
    s.cont()
    for e in ("TickType", "this->CursorRadius", "IsTicking()", "GetCursorRadius()", "this->GetUserIndexForController(3)"):
        s.check(0 <= cost_ms(s, e) < 10, f"{e} under 10 ms")
    log(f"      a bare member: {cost_ms(s, 'CursorRadius', 3):.0f} ms")


def sc_names(s):
    """Calls by name on FSlateApplication: methods that read the object, checked against the field itself."""
    s.cont()
    for call, field in [("GetCursorRadius()", "this->CursorRadius"), ("this->GetDragTriggerDistance()", "this->DragTriggerDistance"),
                        ("IsTicking()", "this->bIsTicking"), ("GetUserIndexForController(3)", None)]:
        got, rate, first = values_of(s, "{" + call + "}" + (" = {" + field + "}" if field else " = 3"))
        pairs = [g.split(" = ") for g in got]
        same = pairs and all(len(p) == 2 and (p[0] == p[1] or abs(float(p[0]) - float(p[1])) < 1e-3) for p in pairs)
        s.check(same, f"{call} equals {field or 3}: {got}")
        s.check(first < 2, f"first hit after {first:.2f}s")
    for e in ("{NoSuchName.IsValid()}", "{NoSuchFunction()}", "{GetCursorRadius(1)}", "{this->Nope()}"):
        got, rate, first = values_of(s, e)
        s.check(got and all("<error: " in g for g in got) and first < 2, f"{e} refused at once")
    n = s.d.mark()
    got, rate, first = values_of(s, "{NoSuchName}")
    notes = [l for l in s.d.lp_lines(n, "Logpoint: ")]
    s.check(got == {"<error: NoSuchName>"} and rate >= 1, f"unknown plain name: first after {first:.1f}s, then {rate:.0f} a second")
    s.check(len(notes) == 1 and "NoSuchName" in notes[0], f"said so before: {notes}")
    s.set_bps(SLATE, [])


SCENARIOS = {f.__name__[3:]: f for f in [sc_set_fields, sc_log_hot, sc_log_then_break, sc_step_out_near_log, sc_edit_while_running,
                                          sc_pause_while_logging, sc_multithread_log, sc_condition_and_log,
                                          sc_detach_while_logging, sc_slow_eval_edits, sc_cond_true_rip, sc_cond_false_run, sc_hit_count, sc_step_over_skipped, sc_session, sc_mt_condition,
                                          sc_names, sc_names_cost, sc_calls, sc_calls_threads, sc_calls_left_running, sc_calls_detach]}


def main():
    pid = int(sys.argv[1])
    names = list(SCENARIOS) if sys.argv[2:] == ["all"] else sys.argv[2:]
    log(f"run {RUN}: adapter {ADAPTER}, editor {pid}, scenarios {names}")
    results = {}
    for name in names:
        log(f"== {name}: {SCENARIOS[name].__doc__.strip()}")
        if not editor_health(pid, "before"):
            log("   editor gone; stopping the run")
            break
        s = Scenario(name, pid)
        t = time.time()
        timer = guard(s, getattr(SCENARIOS[name], "seconds", 200))
        try:
            s.attach()
            if s.tid is not None:
                SCENARIOS[name](s)
        except Exception as e:
            s.check(False, f"harness exception {e!r}")
            log(traceback.format_exc())
        finally:
            try:
                s.teardown()
            except Exception as e:
                s.check(False, f"teardown exception {e!r}")
            timer.cancel()
        # The 2026-12-15 death came 1-2 s after detach: wait before judging.
        time.sleep(float(os.environ.get("EDTEST_POST_DETACH_S", "10")))
        ok = editor_health(pid, "after detach")
        if not ok:
            s.problems.append("editor died or froze")
        if s.stuck:
            log("   adapter stuck attached: stopping the run, later scenarios would only test the wreck")
            ok = False
        results[name] = s.problems
        log(f"== {name}: {'PASS' if not s.problems else 'FAIL ' + str(s.problems)} in {time.time() - t:.0f}s")
        if not ok:
            break
    log("RESULTS " + json.dumps({k: ("PASS" if not v else v) for k, v in results.items()}))


main()
