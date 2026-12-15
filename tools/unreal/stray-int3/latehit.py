"""Late hits: after each one the target must still run, pause must work and a new breakpoint must hit.
usage: python -I -X utf8 latehit.py [late hits wanted, default 25] [minutes, default 7]
One session. Each round: logpoint on a line 4 threads hit, clear it while running, then
  calls advancing, pause -> stop -> continue, plain breakpoint -> stop, clear while stopped, continue, advancing.
Every 5th round: a real __debugbreak must stop; and 5 pauses race a plain breakpoint (extra engine break-ins).
A request over 5 s or a round over 20 s dumps the adapter's stacks (cdb, non-invasive) before going on."""
import os, re, subprocess, sys, time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import dbgeng_short as s

HERE = os.path.dirname(os.path.abspath(__file__))
SRC, FLAG, LINE = os.path.join(HERE, "target_i3.cpp"), os.path.join(HERE, "debugbreak.flag"), 34
ERR, OUT = os.path.join(os.getcwd(), "dbgeng_stderr.txt"), os.path.join(HERE, "out_latehit.txt")
CDB = r"C:\Program Files\WindowsApps\Microsoft.WinDbg_1.2612.1001.0_x64__8wekyb3d8bbwe\amd64\cdb.exe"
WANT, MINUTES = int((sys.argv[1:] or [25])[0]), float((sys.argv[2:] or [7])[0])
fails = []


def check(ok, what):
    if not ok:
        fails.append(what)
        s.say(f"    FAIL {what}")
    return ok


def counts():
    t = open(ERR, encoding="utf-8", errors="replace").read()
    return len(re.findall(r"int3 late-hit .*-> continue", t)), len(re.findall(r"int3 engine-break-in .*-> continue", t))


def calls():
    v = re.findall(r"CALLS (\d+)\r?\n", open(OUT, errors="replace").read())
    return int(v[-1]) if v else 0


def advancing(what):
    a = calls()
    time.sleep(0.5)
    b = calls()
    return check(b > a, f"{what}: target still running (calls {a} -> {b})")


def stacks(d, why):
    s.say(f"    SLOW: {why}; adapter stacks:")
    try:
        r = subprocess.run([CDB, "-pv", "-p", str(d.proc.pid), "-c", "~*k 12; qd"], capture_output=True, text=True, timeout=40)
        s.say(r.stdout[-6000:])
    except Exception as e:
        s.say(f"    no stacks: {e!r}")


open(ERR, "w").close()
if os.path.exists(FLAG):
    os.remove(FLAG)
t = subprocess.Popen([os.path.join(HERE, "target_i3.exe")], stdout=open(OUT, "w"))
try:
    time.sleep(0.5)
    d, h, tid = s.start(t.pid)

    def req(cmd, args, must=True):
        t0 = time.time()
        r = d.request(cmd, args, timeout=20)
        if time.time() - t0 > 5:
            stacks(d, f"{cmd} took {time.time() - t0:.1f} s")
        if must:
            check(r.get("success"), f"{cmd}: {r.get('message')}")
        return r

    def bps(b):
        req("setBreakpoints", {"source": {"path": SRC}, "breakpoints": b})

    def stop(n, what):
        global tid
        e = d.wait_event("stopped", 5, n)
        if check(e, f"{what}: no stop"):
            tid = e["body"].get("threadId") or tid
            return e["body"]
        return {}

    def cont():
        n = len(d.events)
        req("continue", {"threadId": tid})
        return n

    cont()
    begin, rounds, real, doubled = time.time(), 0, 0, 0
    while counts()[0] < WANT and time.time() - begin < MINUTES * 60 and not fails:
        rounds += 1
        r0, l0 = time.time(), counts()[0]
        n = len(d.events)
        bps([{"line": LINE, "logMessage": "LP {r.Amount}"}])
        time.sleep(0.3)
        check(any(o.startswith("LP ") for o in d.outputs(n)), "logpoint logged")
        n = len(d.events)
        bps([])
        time.sleep(0.1)
        hit = counts()[0] - l0
        ok = advancing(f"round {rounds} after clearing ({hit} late hits)")
        stray = [e["body"].get("description") for e in d.events[n:] if e.get("event") == "stopped"]
        check(not stray, f"round {rounds}: unexpected stops {stray}")
        if not ok:
            break
        n = len(d.events)
        req("pause", {"threadId": tid})
        stop(n, "pause")
        cont()
        n = len(d.events)
        bps([{"line": LINE}])
        check("breakpoint" in stop(n, "new breakpoint").get("description", ""), "new breakpoint is what stopped")
        if rounds % 5 == 0:
            for _ in range(5):
                n = cont()
                req("pause", {"threadId": tid}, must=False)  # refused when the breakpoint won the race
                stop(n, "pause against a breakpoint")
        bps([])
        n = cont()
        advancing(f"round {rounds} after the breakpoint")
        extra = [e["body"].get("description") for e in d.events[n:] if e.get("event") == "stopped"]
        check(not extra, f"round {rounds}: stray stop after continue {extra}")
        if rounds % 5 == 0:
            n = len(d.events)
            open(FLAG, "w").close()
            b = stop(n, "real __debugbreak")
            check("80000003" in b.get("description", ""), f"real __debugbreak stopped as an exception ({b.get('description')})")
            real += 1
            n = cont()
            again = d.wait_event("stopped", 0.3, n)
            if again and "80000003" in again["body"].get("description", ""):
                doubled += 1  # visible, and a second continue clears it (about 1 in 19, 2026-12-15)
                cont()
            advancing(f"round {rounds} after __debugbreak")
        if time.time() - r0 > 20:
            stacks(d, f"round {rounds} took {time.time() - r0:.0f} s")
    late, brk = counts()
    r = d.request("disconnect", {"terminateDebuggee": False}, timeout=20)
    check(r.get("success"), "disconnect")
    time.sleep(10)
    if check(t.poll() is None, f"alive 10 s after detach (exit {t.poll()})"):
        advancing("after detach")
    check("CORRUPT" not in open(OUT).read(), "no CORRUPT")
    s.say(f"RESULT {'PASS' if not fails else 'FAIL'}: {rounds} rounds in {time.time() - begin:.0f} s, late hits {late}, extra break-ins continued {brk}, real __debugbreak {real} (reported twice: {doubled}); {fails}")
finally:
    t.kill()
