"""Import this first in a test that starts its own programs. Everything the test starts dies with it, however it ends (a Windows
job). With GENTLE=1 it also runs at below-normal priority on half the cores, so that somebody can use the PC meanwhile."""
import ctypes
import os
from ctypes import wintypes as W

k = ctypes.WinDLL("kernel32", use_last_error=True)
k.CreateJobObjectW.restype = k.GetCurrentProcess.restype = W.HANDLE
k.SetInformationJobObject.argtypes = [W.HANDLE, ctypes.c_int, ctypes.c_void_p, W.DWORD]
k.AssignProcessToJobObject.argtypes = [W.HANDLE, W.HANDLE]
k.SetPriorityClass.argtypes = [W.HANDLE, W.DWORD]
k.SetProcessAffinityMask.argtypes = [W.HANDLE, ctypes.c_size_t]
job = k.CreateJobObjectW(None, None)
limits = (ctypes.c_byte * 144)()  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
ctypes.c_uint32.from_buffer(limits, 16).value = 0x2000  # kill on close
OK = bool(k.SetInformationJobObject(job, 9, limits, 144) and k.AssignProcessToJobObject(job, k.GetCurrentProcess()))
if not OK:
    print("gentle: no job,", ctypes.get_last_error())
if os.environ.get("GENTLE") == "1":
    k.SetPriorityClass(k.GetCurrentProcess(), 0x4000)
    k.SetProcessAffinityMask(k.GetCurrentProcess(), (1 << max(1, os.cpu_count() // 2)) - 1)
