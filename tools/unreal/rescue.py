"""Unfreeze an editor left suspended by a dead adapter: undo the extra suspend counts, then detach."""
import re
import sys

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_short as s

pid = int(sys.argv[1])
d, h, tid = s.start(pid)
try:
    out = s.repl(d, "~", timeout=30)
    text = (out.get("body") or {}).get("result", "")
    counts = [int(x) for x in re.findall(r"Suspend:\s*(\d+)", text)]
    print("suspend counts seen:", sorted(set(counts)), "threads:", len(counts), flush=True)
    extra = max(counts) - 1 if counts else 0
    for _ in range(extra):
        s.repl(d, "~*m", timeout=30)
    out = s.repl(d, "~", timeout=30)
    print("after:", sorted(set(int(x) for x in re.findall(r"Suspend:\s*(\d+)", (out.get("body") or {}).get("result", "")))), flush=True)
finally:
    s.finish(d, pid)
