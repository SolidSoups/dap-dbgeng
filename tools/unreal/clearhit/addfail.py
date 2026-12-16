"""Test only: makes the adapter's break-ins fail while a file called "failbreak" is in its folder. Used by failed_break_in.py.
usage: python -I -X utf8 addfail.py      patches src; build and copy the exe
       python -I -X utf8 addfail.py off  takes the patch out again"""
import os
import sys

p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "..", "src", "debugger", "debugger_session_break_in.cpp")
s = open(p, encoding="utf-8", newline="").read()
plain = "if (!::DebugBreakProcess(process))"
patched = ('if ((::GetFileAttributesA("failbreak") != INVALID_FILE_ATTRIBUTES && (::SetLastError(5), true)) || '
           "!::DebugBreakProcess(process))")
a, b = (patched, plain) if sys.argv[1:] == ["off"] else (plain, patched)
assert s.count(a) == 1
open(p, "w", encoding="utf-8", newline="").write(s.replace(a, b))
