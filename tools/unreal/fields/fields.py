"""Setting fields, and the breakpoints that aren't on a line, on fields.exe (build.cmd first).
usage: python -I -X utf8 fields.py [set] [function] [data] [exception]        (default: all)
set: fields named like registers; the register must keep its value. function: a breakpoint by function name. data: stops
when a watched variable changes. exception: the "cpp" filter stops at a throw. DAPDBGENG=<exe> picks another adapter."""
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_short as s

CPP = os.path.join(HERE, "fields.cpp")
L = {t.split("// ")[1].strip(): n for n, t in enumerate(open(CPP), 1) if "// " in t and t.rstrip().endswith("LINE")}
good = True


def check(ok, what):
    global good
    good = good and bool(ok)
    print("  ", "ok  " if ok else "FAIL", what, flush=True)


class Target:
    def __init__(self):
        self.p = subprocess.Popen([os.path.join(HERE, "fields.exe")], stdout=subprocess.DEVNULL)
        self.d = None
        self.timer = threading.Timer(60, self.deadline)
        self.timer.daemon = True
        self.timer.start()
        time.sleep(0.4)
        self.d, _, self.tid = s.start(self.p.pid)

    def deadline(self):
        print("DEADLINE", flush=True)
        if self.d:
            self.d.proc.kill()
        self.p.kill()
        os._exit(2)

    def req(self, command, args=None):
        return self.d.request(command, args or {})

    def go(self, seconds=8):
        n = len(self.d.events)
        self.req("continue", {"threadId": self.tid})
        e = self.d.wait_event("stopped", seconds, n)
        if not e:
            return None
        self.tid = e["body"]["threadId"]
        f = self.req("stackTrace", {"threadId": self.tid, "startFrame": 0, "levels": 8})["body"]["stackFrames"]
        self.frame = f[0]["id"]
        return {"reason": e["body"]["reason"], "line": f[0]["line"], "stack": f}

    def watch(self, text):
        return (self.req("evaluate", {"expression": text, "frameId": self.frame, "context": "watch"}).get("body") or {}).get("result")

    def end(self):
        self.timer.cancel()
        self.req("disconnect", {"terminateDebuggee": False})
        time.sleep(0.5)
        check(self.p.poll() is None, "target alive after detach")
        self.p.kill()


def set_fields(t):
    t.req("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": L["STOP LINE"]}]})
    t.go()
    scope = t.req("scopes", {"frameId": t.frame})["body"]["scopes"][0]["variablesReference"]

    def children(reference):
        return {v["name"]: v for v in t.req("variables", {"variablesReference": reference})["body"]["variables"]}

    f = children(scope)["f"]["variablesReference"]
    inner = children(f)["in"]["variablesReference"]
    children(inner)  # a client can only set what it has shown
    for reference, path, name, register, value in [(f, "f.rax", "rax", "rax", "77"), (f, "f.r8", "r8", "r8", "78"), (f, "f.id", "id", None, "79"),
                                                   (inner, "f.in.cl", "cl", "rcx", "80"), (inner, "f.in.rbx", "rbx", "rbx", "2.25")]:
        before = t.d.request("evaluate", {"expression": "r " + (register or "rax"), "context": "repl"})["body"]["result"]
        r = t.req("setVariable", {"variablesReference": reference, "name": name, "value": value})
        after = t.d.request("evaluate", {"expression": "r " + (register or "rax"), "context": "repl"})["body"]["result"]
        check(r["success"] and float(t.watch(path)) == float(value), f"{path} = {value}: reads {t.watch(path)}, answer {r.get('message') or r['body'].get('value', r['body'])}")
        check(before == after, f"register {register or 'rax'} unchanged: {after.strip()}")
    r = t.req("setVariable", {"variablesReference": children(f)["next"]["variablesReference"] or 0, "name": "id", "value": "90"})
    print("      behind a pointer, Locals:", r["success"], "(an upstream limit: the engine refuses it)")
    check(t.watch("f.next->id") in ("42", "90"), "still whole")
    t.d.request("evaluate", {"expression": "?? f.next->id = 91", "context": "repl"})
    check(t.watch("f.next->id") == "91", "behind a pointer, console `?? f.next->id = 91`")
    t.d.request("evaluate", {"expression": "?? f.next->id = 42", "context": "repl"})
    check(t.watch("other.id") == "42" and t.watch("f.in.cl") == "80", "the other object is untouched")


def function(t):
    r = t.req("setFunctionBreakpoints", {"breakpoints": [{"name": "fields!Called"}]})
    print("      answer:", r["success"], (r.get("body") or {}).get("breakpoints"))
    e = t.go()
    check(e and "Called" in e["stack"][0]["name"], f"stops in Called: {e and (e['reason'], e['line'], e['stack'][0]['name'])}")


def data(t):
    t.req("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [{"line": L["STOP LINE"]}]})
    t.go()
    info = t.req("dataBreakpointInfo", {"name": "g_watched", "frameId": t.frame})
    print("      info:", info["success"], info.get("body"))
    if not (info.get("body") or {}).get("dataId"):
        return check(False, "g_watched can be watched")
    t.req("setBreakpoints", {"source": {"path": CPP}, "breakpoints": []})
    r = t.req("setDataBreakpoints", {"breakpoints": [{"dataId": info["body"]["dataId"], "accessType": "write"}]})
    print("      answer:", r["success"], (r.get("body") or {}).get("breakpoints"))
    values = []
    for _ in range(3):
        e = t.go()
        check(e and "Write" in e["stack"][0]["name"], f"stops at the write: {e and (e['reason'], e['line'], e['stack'][0]['name'])}")
        if not e:
            break
        values.append(t.watch("g_watched"))
    print("      values at the stops:", values, "(the same value is written ten times in a row)")


def exception(t):
    r = t.req("setExceptionBreakpoints", {"filters": ["cpp"]})
    e = t.go()
    check(r["success"] and e and e["reason"] == "exception" and any("Throw" in f["name"] for f in e["stack"]),
          f"stops at the throw: {e and (e['reason'], [f['name'] for f in e['stack']][:4])}")
    i = t.req("exceptionInfo", {"threadId": t.tid})
    print("      exceptionInfo:", str(i.get("body") or i.get("message"))[:200])
    t.req("setExceptionBreakpoints", {"filters": []})
    check(t.go(2) is None, "no stop with the filter off")


for what in sys.argv[1:] or ["set", "function", "data", "exception"]:
    print("==", what, flush=True)
    t = Target()
    try:
        {"set": set_fields, "function": function, "data": data, "exception": exception}[what](t)
    except Exception as x:
        check(False, repr(x))
    t.end()
print("RESULT", "PASS" if good else "FAIL")
