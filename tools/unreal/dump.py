"""Open a crash minidump with the adapter and run engine commands on it.

usage: python -I -X utf8 dump.py <UEMinidump.dmp> [command ...]
Default commands: .ecxr, r, kn 20, .lastevent. Example for a bad pointer: ".ecxr" "dq @rsp L20" "ub @rip L12".
Unreal zeroes PE timestamps, so symbols for game modules may not load from a dump ("export symbols");
registers, stack memory and disassembly still work.
"""
import sys

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_probe as p

commands = sys.argv[2:] or [".ecxr", "r", "kn 20", ".lastevent"]
d = p.Dap()
d.request("initialize", {"adapterID": "dbgeng"}, timeout=10)
r = d.request("attach", {"dumpFile": sys.argv[1], "dbgengPath": "C:/Windows/System32/dbgeng.dll"}, timeout=120)
print("attach", r.get("success"), r.get("message"), flush=True)
d.request("configurationDone", timeout=10)
try:
    for cmd in commands:
        rr = d.request("evaluate", {"expression": cmd, "context": "repl"}, timeout=120)
        print(f"> {cmd}\n{(rr.get('body') or {}).get('result', rr.get('message'))[:6000]}", flush=True)
finally:
    d.request("disconnect", {}, timeout=30)
