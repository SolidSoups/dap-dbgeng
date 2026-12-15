"""Where an adapter dump crashed, for a crash whose stderr log is gone:
python dump_where.py <file.dmp>        (known: dbgeng.dll+0x6f37e, docs/unreal/changes.md)"""
import struct
import sys

d = open(sys.argv[1], "rb").read()
count, directory = struct.unpack_from("<II", d, 8)
streams = {}
for i in range(count):
    kind, size, at = struct.unpack_from("<III", d, directory + 12 * i)
    streams[kind] = at
modules = []
at = streams[4]
for i in range(struct.unpack_from("<I", d, at)[0]):
    base, size = struct.unpack_from("<QI", d, at + 4 + 108 * i)
    name = struct.unpack_from("<I", d, at + 4 + 108 * i + 20)[0]
    length = struct.unpack_from("<I", d, name)[0]
    modules.append((base, size, d[name + 4:name + 4 + length].decode("utf-16-le").split("\\")[-1]))


def where(address):
    return next((f"{n}+0x{address - b:x}" for b, s, n in modules if b <= address < b + s), None)


at = streams[6]
thread = struct.unpack_from("<I", d, at)[0]
code = struct.unpack_from("<I", d, at + 8)[0]
address = struct.unpack_from("<Q", d, at + 24)[0]
print(f"exception {code:#x} thread {thread:#x} at {where(address)}")
