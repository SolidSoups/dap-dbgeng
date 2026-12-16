"""Runs the six dap-dbgeng tests against a running Unreal editor in one session.

usage: dbgeng_probe.py <pid>
"""
import ctypes
import ctypes.wintypes as wt
import json
import subprocess
import sys
import threading
import time

_REPO = __import__("os").path.abspath(__import__("os").path.join(__import__("os").path.dirname(__file__), "..", ".."))
# DAPDBGENG overrides the adapter; default is this checkout's release build
ADAPTER = __import__("os").environ.get("DAPDBGENG", __import__("os").path.join(_REPO, "build", "windows-x64-release", "src", "dap-dbgeng.exe"))
# UNREAL_ENGINE_ROOT is the folder that holds Engine\ (default: the 5.8 launcher install)
ENGINE = __import__("os").environ.get("UNREAL_ENGINE_ROOT", r"C:\Program Files\Epic Games\UE_5.8")
SLATE = ENGINE + r"\Engine\Source\Runtime\Slate\Private\Framework\Application\SlateApplication.cpp"
SLATE_LINE = 1631
NATVIS = ENGINE + r"\Engine\Extras\VisualStudioDebugging\Unreal.natvis"


class PMC(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("PageFaultCount", wt.DWORD)] + [
        (n, ctypes.c_size_t)
        for n in ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
                  "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage",
                  "PrivateUsage")
    ]


def private_gb(handle):
    pmc = PMC()
    pmc.cb = ctypes.sizeof(PMC)
    ctypes.windll.psapi.GetProcessMemoryInfo(handle, ctypes.byref(pmc), pmc.cb)
    return pmc.PrivateUsage / 2**30


def alive(pid):
    h = ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)
    if not h:
        return False
    code = wt.DWORD()
    ctypes.windll.kernel32.GetExitCodeProcess(h, ctypes.byref(code))
    ctypes.windll.kernel32.CloseHandle(h)
    return code.value == 259


class Dap:
    def __init__(self):
        self.proc = subprocess.Popen([ADAPTER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=open("dbgeng_stderr.txt", "ab"))  # append: a later session must not erase a stuck one's log
        self.seq = 0
        self.sent = []
        self.responses = {}
        self.events = []
        self.cv = threading.Condition()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        out = self.proc.stdout
        while True:
            header = b""
            while not header.endswith(b"\r\n\r\n"):
                ch = out.read(1)
                if not ch:
                    return
                header += ch
            length = int(header.split(b"Content-Length:")[1].split(b"\r\n")[0])
            msg = json.loads(out.read(length))
            with self.cv:
                if msg["type"] == "response":
                    self.responses[msg["request_seq"]] = msg
                elif msg["type"] == "event":
                    msg["at"] = round(time.time(), 4)
                    self.events.append(msg)
                self.cv.notify_all()

    def send(self, command, args=None):
        self.seq += 1
        self.sent.append((round(time.time(), 4), self.seq, command, args))
        body = json.dumps({"seq": self.seq, "type": "request", "command": command, "arguments": args or {}}).encode()
        self.proc.stdin.write(b"Content-Length: %d\r\n\r\n" % len(body) + body)
        self.proc.stdin.flush()
        return self.seq

    def request(self, command, args=None, timeout=30):
        seq = self.send(command, args)
        with self.cv:
            self.cv.wait_for(lambda: seq in self.responses, timeout)
        return self.responses.get(seq) or {"success": False, "message": f"no answer to {command} in {timeout}s"}

    def wait_event(self, name, timeout, after):
        with self.cv:
            self.cv.wait_for(lambda: any(e["event"] == name for e in self.events[after:]), timeout)
            for e in self.events[after:]:
                if e["event"] == name:
                    return e
        return None

    def outputs(self, after):
        with self.cv:
            return [e["body"].get("output", "") for e in self.events[after:] if e["event"] == "output"]


def say(*a):
    print(*a, flush=True)


def short(s, n=300):
    s = " ".join(str(s).split())
    return s if len(s) <= n else s[:n] + " ..."


def main():
    pid = int(sys.argv[1])
    dap = Dap()
    handle = int(dap.proc._handle)
    t0 = time.time()
    peak = [0.0]
    stop_sampler = [False]

    def sample():
        last = 0
        while dap.proc.poll() is None and not stop_sampler[0]:
            m = private_gb(handle)
            peak[0] = max(peak[0], m)
            if time.time() - last >= 5:
                last = time.time()
                say(f"    [{time.time() - t0:4.0f}s] adapter private={m:5.2f} GB  editor_alive={alive(pid)}")
            time.sleep(0.25)
    threading.Thread(target=sample, daemon=True).start()

    # ---------------- 1. attach
    say("== TEST 1: attach")
    init = dap.request("initialize", {"adapterID": "dbgeng", "linesStartAt1": True, "columnsStartAt1": True,
                                      "pathFormat": "path", "supportsVariableType": True})
    caps = init.get("body") or {}
    say("  capabilities:", {k: v for k, v in caps.items() if k.startswith("supports") and v})
    a = dap.request("attach", {"processId": pid, "stopAtEntry": False, "dbgengPath": "C:/Windows/System32/dbgeng.dll"}, timeout=300)
    say(f"  attach response: success={a.get('success')} {short(a.get('body', ''))} at {time.time() - t0:.1f}s")
    r = dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": SLATE_LINE}]})
    say(f"  setBreakpoints: {short(r.get('body', r))}  at {time.time() - t0:.1f}s")
    dap.request("configurationDone")
    say(f"  ATTACHED in {time.time() - t0:.1f}s, adapter private={private_gb(handle):.2f} GB, peak={peak[0]:.2f} GB")

    # attaching makes Windows inject a thread that stops in ntdll!DbgBreakPoint; skip that and wait for ours
    n = 0
    frames = None
    for _ in range(5):
        stopped = dap.wait_event("stopped", 60, n)
        if not stopped:
            say("  never stopped at the unconditional Slate breakpoint in 60s; giving up")
            say("  outputs:", [short(o, 200) for o in dap.outputs(0)][-10:])
            return
        n = dap.events.index(stopped) + 1
        tid = stopped["body"].get("threadId")
        st = dap.request("stackTrace", {"threadId": tid, "levels": 20}, timeout=30)
        frames = st["body"]["stackFrames"]
        say(f"  stop: reason={stopped['body'].get('reason')} in {frames[0]['name'][:70]} ({time.time() - t0:.1f}s, adapter {private_gb(handle):.2f} GB)")
        if "SlateApplication" in frames[0]["name"] or frames[0].get("line") == SLATE_LINE:
            break
        dap.request("continue", {"threadId": tid}, timeout=30)
    fid = frames[0]["id"]
    say(f"  stopped: {frames[0]['name']} line {frames[0].get('line')}  ({time.time() - t0:.1f}s)")
    say("  stack:", [f["name"][:60] for f in frames[:6]])
    say(f"  adapter private after first stop={private_gb(handle):.2f} GB")

    # ---------------- 3. hover (do it while stopped)
    say("== TEST 3: hover / watch evaluate")
    for ctx in ("hover", "watch", "repl"):
        ev = dap.request("evaluate", {"expression": "TickType", "frameId": fid, "context": ctx})
        say(f"  evaluate TickType ctx={ctx}: success={ev.get('success')} result={short((ev.get('body') or {}).get('result', ev.get('message')))}")
    ev = dap.request("evaluate", {"expression": "TickType", "frameId": fid, "context": "watch"})
    tick_value = (ev.get("body") or {}).get("result", "")

    sc = dap.request("scopes", {"frameId": fid})
    for scope in (sc.get("body") or {}).get("scopes", [])[:2]:
        v = dap.request("variables", {"variablesReference": scope["variablesReference"]})
        names = [(x["name"], short(x.get("value", ""), 60)) for x in (v.get("body") or {}).get("variables", [])[:8]]
        say(f"  scope {scope['name']}: {names}")

    # ---------------- 5. types
    say("== TEST 5: Unreal types")
    for expr in ("GEngineIni", "this->SlateWindows", "this->SlateWindows.ArrayNum"):
        ev = dap.request("evaluate", {"expression": expr, "frameId": fid, "context": "watch"})
        say(f"  {expr}: success={ev.get('success')} -> {short((ev.get('body') or {}).get('result', ev.get('message')), 200)}")
    n = len(dap.events)
    ev = dap.request("evaluate", {"expression": f'.nvload "{NATVIS}"', "frameId": fid, "context": "repl"})
    say(f"  .nvload: success={ev.get('success')} -> {short((ev.get('body') or {}).get('result', ev.get('message')), 200)} outputs={[short(o, 150) for o in dap.outputs(n)]}")
    for expr in ("GEngineIni", "this->SlateWindows"):
        ev = dap.request("evaluate", {"expression": expr, "frameId": fid, "context": "watch"})
        body = ev.get("body") or {}
        say(f"  after natvis {expr}: -> {short(body.get('result', ev.get('message')), 200)}")
        ref = body.get("variablesReference")
        if ref:
            v = dap.request("variables", {"variablesReference": ref})
            say(f"    children: {[(x['name'], short(x.get('value', ''), 50)) for x in (v.get('body') or {}).get('variables', [])[:6]]}")

    # ---------------- 2. conditional breakpoints
    say(f"== TEST 2: conditional breakpoints (TickType first hit = {tick_value!r})")
    # TickType is an enum class; compare through its integer value
    r = dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": SLATE_LINE, "condition": "(int)TickType == 99"}]})
    say("  set never-true condition:", short(r.get("body", r), 200))
    n = len(dap.events)
    dap.request("continue", {"threadId": tid})
    s = dap.wait_event("stopped", 10, n)
    say(f"  never-true condition: {'STOPPED (bad)' if s else 'no stop in 10s (good)'}; editor_alive={alive(pid)}")
    if s:
        tid = s["body"].get("threadId")
    else:
        dap.request("pause", {"threadId": tid})
        s = dap.wait_event("stopped", 15, n)
        tid = s["body"].get("threadId") if s else tid
    r = dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": SLATE_LINE, "condition": "(int)TickType != 99"}]})
    say("  set always-true condition:", short(r.get("body", r), 200))
    n = len(dap.events)
    dap.request("continue", {"threadId": tid})
    s = dap.wait_event("stopped", 15, n)
    say(f"  always-true condition: {'stopped (good), reason=' + s['body'].get('reason', '') if s else 'NO STOP in 15s (bad)'}")
    if s:
        tid = s["body"].get("threadId")

    # ---------------- 4. logpoints
    say("== TEST 4: logpoints")
    r = dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": SLATE_LINE, "logMessage": "DAP logpoint TickType={TickType}"}]})
    say("  DAP logMessage breakpoint:", short(r.get("body", r), 200))
    n = len(dap.events)
    dap.request("continue", {"threadId": tid})
    time.sleep(5)
    outs = dap.outputs(n)
    stops = [e for e in dap.events[n:] if e["event"] == "stopped"]
    say(f"  DAP logMessage, 5s: {len([o for o in outs if 'DAP logpoint' in o])} log lines, {len(stops)} stops; sample={[short(o, 100) for o in outs[:3]]}")
    if stops:
        tid = stops[-1]["body"].get("threadId")
    else:
        dap.request("pause", {"threadId": tid})
        s = dap.wait_event("stopped", 15, n)
        tid = s["body"].get("threadId") if s else tid
    # engine-side: drop the DAP breakpoint and set an engine breakpoint that prints and continues
    dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": []})
    st = dap.request("stackTrace", {"threadId": tid, "levels": 1})
    fid = st["body"]["stackFrames"][0]["id"] if st.get("success") else None
    cmd = 'bp `SlateApplication.cpp:1631` ".printf \\"ENGINE logpoint TickType=%d\\\\n\\", @@c++((int)TickType); gc"'
    n = len(dap.events)
    ev = dap.request("evaluate", {"expression": cmd, "frameId": fid, "context": "repl"})
    say(f"  engine bp command: success={ev.get('success')} -> {short((ev.get('body') or {}).get('result', ev.get('message')), 200)}")
    ev = dap.request("evaluate", {"expression": "bl", "frameId": fid, "context": "repl"})
    say(f"  bl: {short((ev.get('body') or {}).get('result', ev.get('message')), 300)} {[short(o, 200) for o in dap.outputs(n)]}")
    n = len(dap.events)
    t1 = time.time()
    dap.request("continue", {"threadId": tid})
    time.sleep(5)
    outs = dap.outputs(n)
    stops = [e for e in dap.events[n:] if e["event"] == "stopped"]
    lines = sum(o.count("ENGINE logpoint") for o in outs)
    say(f"  engine logpoint, 5s: {lines} log lines ({lines / (time.time() - t1):.1f}/s), {len(stops)} stops, editor_alive={alive(pid)}")
    say(f"  sample output: {[short(o, 120) for o in outs[:3]]}")
    if stops:
        tid = stops[-1]["body"].get("threadId")
    else:
        dap.request("pause", {"threadId": tid})
        s = dap.wait_event("stopped", 15, len(dap.events) - 1)
        tid = s["body"].get("threadId") if s else tid
    ev = dap.request("evaluate", {"expression": "bc *", "frameId": None, "context": "repl"})
    say(f"  bc *: {ev.get('success')}")

    # ---------------- 6. detach the way nvim-dap does: while stopped, breakpoint set, then kill the adapter
    say("== TEST 6: detach (stopped, with a breakpoint set, adapter killed right after the answer)")
    dap.request("setBreakpoints", {"source": {"path": SLATE}, "breakpoints": [{"line": SLATE_LINE}]})
    say(f"  adapter private before detach={private_gb(handle):.2f} GB, peak={peak[0]:.2f} GB")
    r = dap.request("disconnect", {"terminateDebuggee": False}, timeout=60)
    say(f"  disconnect: success={r.get('success')} {short(r.get('message', ''))}")
    stop_sampler[0] = True
    dap.proc.kill()
    for i in range(20):
        time.sleep(1)
        if not alive(pid):
            say(f"  EDITOR DIED {i + 1}s after detach")
            return
    say("  editor alive 20s after detach")


if __name__ == "__main__":
    main()
