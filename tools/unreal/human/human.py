"""Breakpoint edits at the pace of a person, through the real adapter on human.exe (build.cmd).
usage: python -I -X utf8 human.py [edits[:seconds]] [bursts[:rounds]]     (DAPDBGENG=<exe> picks another adapter)
edits:  one action every 0.3-2 s for 5 minutes on a busy logpoint: change, remove or set it, pause and go on,
        step, a plain breakpoint that stops.
bursts: what the clear-all key causes. nvim-dap sends one setBreakpoints per buffer without waiting for answers;
        here 10 and 20 files are set and cleared that way, 30 times each, 1-2 s apart.
A step lost to a logpoint hit is counted, not failed (known gap, docs/unreal/changes.md).
After every action the target must run, and a logpoint that should print must print within 2 s."""
import ctypes
import os
import random
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
import dbgeng_probe
import dbgeng_short as s

PACE = float(os.environ.get("PACE", "1"))  # under 1: faster than a person, only for hunting a known fault

CALLS = os.environ.get("CALLS") == "1"  # every logpoint of `edits` calls a function


def nap(low, high):
    time.sleep(random.uniform(low, high) * PACE)


def threads(pid):
    """(thread id, suspend count, instruction) of every thread."""
    k = ctypes.windll.kernel32
    k.CreateToolhelp32Snapshot.restype = k.OpenThread.restype = ctypes.c_void_p
    snap = ctypes.c_void_p(k.CreateToolhelp32Snapshot(4, 0))
    entry, out = (ctypes.c_ulong * 7)(28), []
    more = k.Thread32First(snap, entry)
    while more:
        if entry[3] == pid:
            h = ctypes.c_void_p(k.OpenThread(0x5A, False, entry[2]))
            count = k.SuspendThread(h)
            raw = ctypes.create_string_buffer(1232 + 16)
            at = (ctypes.addressof(raw) + 15) & ~15
            ctypes.c_ulong.from_address(at + 0x30).value = 0x100003
            k.GetThreadContext(h, ctypes.c_void_p(at))
            k.ResumeThread(h)
            k.CloseHandle(h)
            out.append((hex(entry[2]), count, hex(ctypes.c_uint64.from_address(at + 0xF8).value)))
        more = k.Thread32Next(snap, entry)
    k.CloseHandle(snap)
    return out


CPP = os.path.join(HERE, "human.cpp")
BUSY = next(i for i, l in enumerate(open(CPP), 1) if "// BUSY LINE" in l)
FILES = [os.path.join(HERE, f"file{i}.cpp") for i in range(1, 21)]
ERR = os.path.join(os.getcwd(), "dbgeng_stderr.txt")


class Human:
    def __init__(self, name, limit):
        self.name, self.fails, self.slowest, self.checks = name, [], 0.0, 0
        open(ERR, "w").close()
        self.out = os.path.abspath(f"out_{name}.txt")
        self.t = subprocess.Popen([os.path.join(HERE, "human.exe")], stdout=open(self.out, "w"))
        self.d = None
        self.timer = threading.Timer(limit, self.deadline)
        self.timer.daemon = True
        self.timer.start()
        time.sleep(0.5)
        self.d, _, self.tid = s.start(self.t.pid)
        self.ok(self.d.request("continue", {"threadId": self.tid}), "continue")

    def deadline(self):
        self.fail("deadline, detaching")
        if self.d:
            try:
                self.d.request("disconnect", {"terminateDebuggee": False}, timeout=8)
            except Exception:
                pass
            self.d.proc.kill()
        self.t.kill()

    def fail(self, what):
        self.fails.append(what)
        print(f"    FAIL {time.strftime('%H:%M:%S')} {what}", flush=True)

    def ok(self, answer, what):
        if not answer.get("success"):
            self.fail(f"{what} refused: {answer.get('message')}")
        return answer

    def mark(self):
        return len(self.d.events)

    def send(self, path, bps):
        return self.d.send("setBreakpoints", {"source": {"path": path}, "breakpoints": bps})

    def answered(self, seqs, what):
        with self.d.cv:
            done = self.d.cv.wait_for(lambda: all(q in self.d.responses for q in seqs), 10)
        if not done:
            self.fail(f"{what}: no answer in 10 s")
        for q in seqs:
            if q in self.d.responses:
                self.ok(self.d.responses[q], what)

    def prints(self, n, texts, what):
        """Every text is printed within 2 s."""
        t0, left = time.time(), set(texts)
        while left and time.time() - t0 < 10:
            left -= {o.strip() for o in self.d.outputs(n)}
            time.sleep(0.005)
        took = time.time() - t0
        self.slowest = max(self.slowest, took)
        self.checks += 1
        if took > 2:
            self.fail(f"{what}: " + (f"{len(left)} silent for 10 s {sorted(left)[:3]}" if left else f"took {took:.1f} s"))

    def runs(self, what):
        """The target counts on within 2 s."""
        size, t0 = os.path.getsize(self.out), time.time()
        while os.path.getsize(self.out) == size:
            if time.time() - t0 > 2:
                self.fail(f"{what}: target stands still (exit {self.t.poll()}, adapter {self.d.proc.poll()}), "
                          f"thread, suspend count, instruction: {threads(self.t.pid)}")
                return
            time.sleep(0.01)
        self.checks += 1

    def no_stop(self, n, what):
        stops = [e["body"].get("description") or e["body"].get("reason") for e in self.d.events[n:] if e["event"] == "stopped"]
        if stops:
            self.fail(f"{what}: stray stop {stops}")
            self.d.request("continue", {"threadId": self.tid})

    def stopped(self, n, what):
        e = self.d.wait_event("stopped", 5, n)
        if not e:
            self.fail(f"{what}: no stop in 5 s")
            return False
        self.tid = e["body"].get("threadId", self.tid)
        return True

    def finish(self):
        self.ok(self.d.request("disconnect", {"terminateDebuggee": False}, timeout=15), "disconnect")
        time.sleep(1)
        self.runs("after detach")
        if self.t.poll() is not None or "CORRUPT" in open(self.out).read():
            self.fail(f"target broken, exit {self.t.poll()}")
        self.t.kill()
        self.t.wait(5)
        self.timer.cancel()
        log = open(ERR, encoding="utf-8", errors="replace").read()
        print(f"    {self.checks} checks, slowest logpoint {self.slowest:.2f} s, interrupts {log.count('] interrupt ') or log.count(' sent, waiting')}, "
              f"resent {log.count('no break-in')}, refused {log.count('tried again')}, crash {log.count('[crash] exception')}")


def edits(h, seconds):
    count, number, text = {}, 0, None

    def logpoint():
        nonlocal number, text
        number += 1
        text = f"LP{number}"
        return [{"line": BUSY, "logMessage": text + (" {File1(Count - Count)}" if CALLS else random.choice(["", "", "", " {Count - Count}"]))}]

    def shown():
        return [bp["logMessage"].replace("{Count - Count}", "0").replace("{File1(Count - Count)}", "1") for bp in current]

    current = logpoint()
    h.answered([h.send(CPP, current)], "first")
    end = time.time() + seconds
    while time.time() < end and h.d.proc.poll() is None:
        nap(0.3, 2)
        what = random.choice(["change", "change", "remove", "pause", "step", "stop"])
        count[what] = count.get(what, 0) + 1
        n = h.mark()
        if what in ("change", "remove"):
            current = logpoint() if what == "change" or not current else []
            h.answered([h.send(CPP, current)], what)
            h.no_stop(n, what)
        else:
            if what == "stop":
                h.answered([h.send(CPP, [{"line": BUSY}])], what)
            else:
                h.ok(h.d.request("pause", {"threadId": h.tid}), what)
            if h.stopped(n, what):
                if what == "step":
                    # One step may run into a sleep; it comes back on its own.
                    for _ in range(random.randint(1, 3)):
                        nap(0.3, 0.8)
                        m = h.mark()
                        h.ok(h.d.request("next", {"threadId": h.tid}), what)
                        if current and not h.d.wait_event("stopped", 2, m):
                            # Known gap: a logpoint hit in between drops the step and the target runs on.
                            # Without a logpoint this is a fault. A person pauses again.
                            count["step lost to a logpoint"] = count.get("step lost to a logpoint", 0) + 1
                            h.ok(h.d.request("pause", {"threadId": h.tid}), what)
                        if not h.stopped(m, what):
                            break
                nap(0.3, 1)
                if what == "stop" or random.random() < 0.3:
                    current = logpoint()
                    h.answered([h.send(CPP, current)], what)
            n = h.mark()
            h.ok(h.d.request("continue", {"threadId": h.tid}), what)
        n = h.mark()
        h.runs(what)
        if current:
            h.prints(n, shown(), what)
    print("   ", count)


def bursts(h, rounds):
    number = 0
    for files in (FILES[:10], FILES):
        for i in range(rounds):
            if h.d.proc.poll() is not None:
                h.fail(f"adapter gone, exit {h.d.proc.poll():#x}")
                return
            number += 1
            n = h.mark()
            texts = [f"LP{number}.{j}" for j in range(len(files) + 1)]
            h.answered([h.send(p, [{"line": 3, "logMessage": t}]) for p, t in zip(files, texts)]
                       + [h.send(CPP, [{"line": BUSY, "logMessage": texts[-1]}])], "set")
            h.prints(n, texts, f"set {len(files)}, round {i + 1}")
            h.runs("set")
            if h.fails:
                return
            nap(1, 2)
            h.answered([h.send(p, []) for p in files + [CPP]], "clear")
            h.no_stop(n, "burst")
            n = h.mark()
            h.runs("clear")
            nap(1, 2)
            late = [o for o in h.d.outputs(n) if o.startswith("LP")]
            if late:
                h.fail(f"{len(late)} lines after clearing, first {late[0]!r}")


if __name__ == "__main__":
    random.seed(int(os.environ.get("SEED", "1")))
    results = {}
    for arg in sys.argv[1:] or ["edits", "bursts"]:
        name, _, amount = arg.partition(":")
        print(f"== {name}, adapter {dbgeng_probe.ADAPTER}", flush=True)
        amount = int(amount or (300 if name == "edits" else 30))
        h = Human(name, (amount + 90) if name == "edits" else amount * 12 + 60)
        try:
            (edits if name == "edits" else bursts)(h, amount)
            h.finish()
        except OSError as e:
            time.sleep(1)
            h.fail(f"adapter gone, exit {h.d.proc.poll()}: {e!r}")
            h.timer.cancel()
            h.t.kill()
        results[name] = "FAIL" if h.fails else "PASS"
    print("RESULTS", results)
