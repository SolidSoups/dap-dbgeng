"""Finds the adapter crash under fast breakpoint edits: 1500 edits a run on a fresh names.exe.
usage: python -I -X utf8 edits.py <label> <runs>     (DAPDBGENG=<exe> picks another adapter build)
A crashed adapter's log is kept as crash<run>.txt; its [crash] lines go through ../crash_names.py."""
import os
import sys
HERE = os.path.dirname(os.path.abspath(__file__))
which, runs = sys.argv[1], int(sys.argv[2])
__file__ = os.path.join(HERE, "names.py")
exec(compile(open(__file__, encoding="utf-8").read().replace("\nmain()\n", "\n"), __file__, "exec"))
for j in range(runs):
    r = Run("ed" + which, limit=50)
    try:
        sc_edits(r)
        r.finish()
    except Exception as e:
        time.sleep(1)
        code = r.d.proc.poll()
        print(which, "adapter exit", hex(code & 0xffffffff) if code is not None else None, repr(e), "target", r.t.poll())
        r.timer.cancel()
        r.d.proc.kill()
        r.t.kill()
        shutil.copy(ERR, f"crash{j}.txt")
