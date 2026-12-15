"""Adds function names to "[crash] dap-dbgeng.exe+0x..." lines from stdin, with the map file of the same build."""
import bisect
import os
import re
import sys
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
m=[]
for l in open(os.path.join(ROOT, 'build', 'windows-x64-release', 'src', 'dap-dbgeng.map'), errors='replace'):
    g=re.match(r'\s+[0-9a-f]{4}:[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s',l)
    if g: m.append((int(g[2],16)-0x140000000,g[1]))
m.sort(); k=[a for a,_ in m]
for l in sys.stdin:
    g=re.search(r'dap-dbgeng\.exe\+0x([0-9a-f]+)',l)
    if g: i=bisect.bisect_right(k,int(g[1],16))-1; l=l.rstrip()+'  '+m[i][1][:110]+'\n'
    sys.stdout.write(l)
