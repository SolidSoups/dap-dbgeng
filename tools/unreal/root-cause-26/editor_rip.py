"""Does a conditional breakpoint ever resume one byte late on the editor's game thread?
usage: python -I -X utf8 editor_rip.py <pid> [rounds]"""
import re
import subprocess
import sys
import time

sys.path.insert(0, __import__("os").path.dirname(__import__("os").path.dirname(__import__("os").path.abspath(__file__))))
import dbgeng_probe as p
import dbgeng_short as s

say = s.say
pid = int(sys.argv[1])
rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 15
SRC, LINE = p.SLATE, p.SLATE_LINE


def responding():
    out = subprocess.run(["powershell", "-NoProfile", "-Command", f"(Get-Process -Id {pid}).Responding"],
                         capture_output=True, text=True, timeout=30).stdout.strip()
    return out


def repl(d, c):
    n0 = len(d.events)
    r = d.request("evaluate", {"expression": c, "context": "repl"}, timeout=30)
    time.sleep(0.1)
    return (r.get("body") or {}).get("result", r.get("message", "")) + " ".join(d.outputs(n0))


def rip(d):
    m = re.search(r"rip=([0-9a-f]+)", repl(d, "r rip"))
    return int(m.group(1), 16) if m else None


def wait_stop(d, n, timeout=10):
    e = d.wait_event("stopped", timeout, n)
    return e


def req_stop(d, cmd, args, timeout=10):
    n = len(d.events)
    r = d.request(cmd, args, timeout=10)
    if not r.get("success"):
        return None, f"{cmd} failed: {r}"
    return wait_stop(d, n, timeout), None


def setbp(d, cond):
    bp = {"line": LINE}
    if cond:
        bp["condition"] = cond
    r = d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": [bp]}, timeout=60)
    return [b.get("verified") for b in (r.get("body") or {}).get("breakpoints", [])]


d, h, tid = s.start(pid)
repl(d, "ld UnrealEditor_Slate")
odd = 0
n = len(d.events)
say(f"  setBreakpoints (true condition): {setbp(d, '(int)TickType >= 0')}")
cr = d.request("continue", {"threadId": tid}, timeout=10)
e, err = wait_stop(d, n, 15), f"continue: {cr.get('success')} {cr.get('message')}"
if not e:
    say(f"  no first stop ({err}); pausing and leaving; last events {[(x['event'], (x.get('body') or {}).get('description') or (x.get('body') or {}).get('reason')) for x in d.events[-8:]]}")
    s.pause(d, tid)
    setbp(d, None) if False else d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": []}, timeout=30)
    s.finish(d, pid)
    sys.exit(1)
tid = e["body"]["threadId"]
addr = rip(d)
nxt = re.findall(r"\n([0-9a-f]{8}`[0-9a-f]{8})", repl(d, f"u {addr:x} L2"))
length = (int(nxt[1].replace("`", ""), 16) - addr) if len(nxt) > 1 else None
say(f"  first stop {e['body'].get('description')} tid {tid}: rip {addr:x}, first instruction {length} bytes")
say(f"  {p.short(repl(d, f'u {addr:x} L1'), 160)}")

# A: stop, one instruction step, continue to the next conditional stop. rip must be addr, then addr+length.
for i in range(rounds):
    e2, err = req_stop(d, "stepIn", {"threadId": tid, "granularity": "instruction"})
    r2 = rip(d) if e2 else None
    good = e2 and e2["body"].get("reason") == "step" and r2 == addr + length
    if not good or i < 2:
        say(f"  A{i}: step -> {(e2 or {}).get('body', {}).get('description', err)} rip {r2 and hex(r2)} {'OK' if good else 'ODD'}")
    odd += not good
    e, err = req_stop(d, "continue", {"threadId": tid})
    if not e:
        say(f"  A{i}: no stop after continue ({err})")
        break
    tid = e["body"]["threadId"]
    r1 = rip(d)
    if r1 != addr or e["body"].get("reason") != "breakpoint":
        odd += 1
        say(f"  A{i}: stop {e['body'].get('description')} rip {r1 and hex(r1)} ODD")
say(f"  A done, odd so far {odd}, adapter {p.private_gb(h):.2f} GB")

# B: the user's flow: stop, step in (line), step out, continue.
for i in range(rounds):
    e2, err = req_stop(d, "stepIn", {"threadId": tid})
    e3, err3 = req_stop(d, "stepOut", {"threadId": tid}) if e2 else (None, err)
    if i < 2 or not (e2 and e3):
        st = d.request("stackTrace", {"threadId": tid, "levels": 1}, timeout=10)
        f = ((st.get("body") or {}).get("stackFrames") or [{}])[0]
        say(f"  B{i}: stepIn {(e2 or {}).get('body', {}).get('description', err)}; stepOut {(e3 or {}).get('body', {}).get('description', err3)}; now {f.get('name', '?')[:50]}:{f.get('line')}")
    e, err = req_stop(d, "continue", {"threadId": tid})
    if not e:
        say(f"  B{i}: no stop after continue ({err})")
        break
    tid = e["body"]["threadId"]
    r1 = rip(d)
    if r1 != addr or e["body"].get("reason") != "breakpoint":
        odd += 1
        say(f"  B{i}: stop {e['body'].get('description')} rip {r1 and hex(r1)} ODD")
say(f"  B done, odd so far {odd}, responding {responding()}")

# C: false condition for 10 s (every hit evaluated and auto-continued inside the callback).
say(f"  setBreakpoints (false condition): {setbp(d, '(int)TickType == 99')}")
n = len(d.events)
d.request("continue", {"threadId": tid}, timeout=10)
time.sleep(10)
stray = [(ev["body"].get("reason"), ev["body"].get("description")) for ev in d.events[n:] if ev["event"] == "stopped"]
say(f"  C: stops during 10 s of false hits: {stray[:5]}; alive {p.alive(pid)}")
stops = [ev for ev in d.events[n:] if ev["event"] == "stopped"]
tid = stops[-1]["body"].get("threadId", tid) if stops else s.pause(d, tid)
d.request("setBreakpoints", {"source": {"path": SRC}, "breakpoints": []}, timeout=30)
n = len(d.events)
d.request("continue", {"threadId": tid}, timeout=10)
time.sleep(5)
stray = [(ev["body"].get("reason"), ev["body"].get("description")) for ev in d.events[n:] if ev["event"] == "stopped"]
say(f"  running free 5 s, stray stops {stray[:5]}, responding {responding()}")
if stray:
    tid = s.pause(d, tid)
    say("  paused again before detach")
s.finish(d, pid)
time.sleep(5)
say(f"  RESULT: odd {odd}; editor alive {p.alive(pid)}, responding {responding()}")
