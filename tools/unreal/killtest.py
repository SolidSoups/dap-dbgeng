import sys, time
sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.abspath(__file__)))
import dbgeng_probe as p, dbgeng_short as s
pid = int(sys.argv[1])
print("== kill-on-exit: kill the adapter while attached and stopped")
d, h, tid = s.start(pid)
d.proc.kill(); time.sleep(5)
print(f"  editor alive 5s after adapter kill: {p.alive(pid)}")
if not p.alive(pid): sys.exit()
print("== unconditional breakpoint set after the real attach")
d, h, tid = s.start(pid)
t = time.time()
r = d.request("setBreakpoints", {"source": {"path": p.SLATE}, "breakpoints": [{"line": p.SLATE_LINE}]}, timeout=20)
print(f"  ok={r.get('success')} in {time.time()-t:.1f}s, adapter {p.private_gb(h):.2f} GB")
if not r.get("success"):
    d.proc.kill(); time.sleep(5); print(f"  killed stuck adapter; editor alive: {p.alive(pid)}")
else:
    s.finish(d, pid)
