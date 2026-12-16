"""What a target and its adapter look like from outside while a logpoint is silent. Changes nothing in either.
report(target pid, adapter Popen, folder) returns lines of text and writes a small dump of the adapter to the folder."""
import ctypes
import os
import time
from ctypes import wintypes as wt

k = ctypes.WinDLL("kernel32", use_last_error=True)
k.OpenThread.restype = k.OpenProcess.restype = k.CreateToolhelp32Snapshot.restype = wt.HANDLE
for f in (k.SuspendThread, k.ResumeThread, k.CloseHandle):
    f.argtypes = [wt.HANDLE]
k.Thread32First.argtypes = k.Thread32Next.argtypes = [wt.HANDLE, ctypes.c_void_p]
k.GetThreadTimes.argtypes = [wt.HANDLE] + [ctypes.c_void_p] * 4


class Entry(ctypes.Structure):
    _fields_ = [("size", wt.DWORD), ("usage", wt.DWORD), ("tid", wt.DWORD), ("pid", wt.DWORD), ("base", wt.LONG), ("delta", wt.LONG), ("flags", wt.DWORD)]


def threads(pid):
    snap, e, out = k.CreateToolhelp32Snapshot(4, 0), Entry(), []
    e.size = ctypes.sizeof(e)
    more = k.Thread32First(snap, ctypes.byref(e))
    while more:
        if e.pid == pid:
            out.append(e.tid)
        more = k.Thread32Next(snap, ctypes.byref(e))
    k.CloseHandle(snap)
    return out


def cpu(h):
    t = [ctypes.c_ulonglong() for _ in range(4)]
    k.GetThreadTimes(h, *map(ctypes.byref, t))
    return (t[2].value + t[3].value) / 1e4  # ms


def registers(tid):
    """(suspend count, instruction pointer, single-step flag) of a thread."""
    h = k.OpenThread(0x4A, False, tid)
    if not h:
        return None
    b = ctypes.create_string_buffer(1232 + 16)
    at = (ctypes.addressof(b) + 15) & ~15
    ctypes.c_uint32.from_address(at + 0x30).value = 0x100001  # control registers
    count = k.SuspendThread(h)
    ok = k.GetThreadContext(wt.HANDLE(h), ctypes.c_void_p(at))
    k.ResumeThread(h)
    k.CloseHandle(h)
    return (count, ctypes.c_uint64.from_address(at + 0xF8).value, bool(ctypes.c_uint32.from_address(at + 0x44).value & 0x100)) if ok else None


def report(pid, adapter, folder):
    out, handles = [f"adapter exit code {adapter.poll()}"], {t: k.OpenThread(0x42, False, t) for t in threads(pid)}
    before = {t: cpu(h) for t, h in handles.items() if h}
    time.sleep(0.5)
    for t, h in handles.items():
        if h:
            used = cpu(h) - before[t]
            count = k.SuspendThread(h)  # the count before this call
            k.ResumeThread(h)
            out.append(f"target thread {t:#x}: suspend count {count}, {used:.0f} ms of CPU in 500 ms")
            k.CloseHandle(h)
    name = os.path.join(folder, f"adapter-{int(time.time())}.dmp")
    import msvcrt
    with open(name, "wb") as f:
        ok = ctypes.windll.dbghelp.MiniDumpWriteDump(wt.HANDLE(int(adapter._handle)), adapter.pid, wt.HANDLE(msvcrt.get_osfhandle(f.fileno())), 0x1000, None, None, None)
    out.append(f"adapter dump {name if ok else 'failed'}")
    return out
