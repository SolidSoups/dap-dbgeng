"""The rules for inlined helpers against the engine itself, in an editor YOU started for this (it marks objects as garbage for a moment).
usage: python -I -X utf8 engine.py <editor pid>
Weak pointers to real objects (live, garbage, unreachable, reused and empty places) are asked twice: through the rule, and through
FWeakObjectPtr::IsValid(), which has a copy in CoreUObject to call. Containers are compared with what natvis shows."""
import ctypes
import os
import random
import re
import struct
import sys
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import dbgeng_short as s

CPP = "C:/Program Files/Epic Games/UE_5.8/Engine/Source/Runtime/Engine/Private/LevelTick.cpp"
LINES = open(CPP, encoding="utf-8", errors="replace").read().splitlines()
LINE = next(n for n, t in enumerate(LINES, 1) if n > 1500 and "AWorldSettings* Info = GetWorldSettings();" in t)
GARBAGE, UNREACHABLE = 1 << 21, 1 << 28
pid = int(sys.argv[1])
k = ctypes.windll.kernel32
k.OpenProcess.restype = k.VirtualAllocEx.restype = ctypes.c_void_p
k.VirtualAllocEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_ulong, ctypes.c_ulong]
k.ReadProcessMemory.argtypes = k.WriteProcessMemory.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p]
h = k.OpenProcess(0x38, False, pid)
good = True


def read(address, size):
    b = ctypes.create_string_buffer(size)
    assert k.ReadProcessMemory(h, address, b, size, None), hex(address)
    return b.raw


def check(ok, what):
    global good
    good = good and bool(ok)
    print("  ", "ok  " if ok else "FAIL", what, flush=True)


d, _, tid = s.start(pid)


def deadline():
    print("DEADLINE, detaching", flush=True)
    d.request("disconnect", {"terminateDebuggee": False}, timeout=10)
    os._exit(2)


timer = threading.Timer(200, deadline)
timer.daemon = True
timer.start()
marker = 0


def ask(expressions, seconds=40):
    """Each expression's text at one hit of the line."""
    global marker
    out = []
    for i in range(0, len(expressions), 20):
        part, marker = expressions[i:i + 20], marker + 1
        n = len(d.events)
        d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": [
            {"line": LINE, "logMessage": f"LP{marker}~" + "~".join("{" + e + "}" for e in part) + "~"}]}, timeout=60)
        t, got = time.time(), None
        while time.time() - t < seconds and not got:
            got = next((o for o in d.outputs(n) if o.startswith(f"LP{marker}~")), None)
            time.sleep(0.01)
        out += got.rstrip("\r\n").split("~")[1:-1] if got else ["(no line)"] * len(part)
    d.request("setBreakpoints", {"source": {"path": CPP}, "breakpoints": []}, timeout=30)
    return out


try:
    text = d.request("evaluate", {"expression": "x UnrealEditor_CoreUObject!GUObjectArray", "context": "repl"}, timeout=60)["body"]["result"]
    table = int(re.search(r"([0-9a-f]{8}`[0-9a-f]{8}) ", text)[1].replace("`", ""), 16)
    layout = d.request("evaluate", {"expression": "dt UnrealEditor_CoreUObject!FUObjectArray ObjObjects", "context": "repl"}, timeout=60)["body"]["result"]
    chunks, count = struct.unpack("<Qi", read(table + int(re.search(r"\+0x(\w+) ObjObjects", layout)[1], 16), 12))
    text = d.request("evaluate", {"expression": "?? sizeof(UnrealEditor_CoreUObject!FUObjectItem)", "context": "repl"}, timeout=30)["body"]["result"]
    size = int(re.search(r"0x([0-9a-f`]+)\s*$", text.strip())[1].replace("`", ""), 16)
    text = d.request("evaluate", {"expression": "dt UnrealEditor_Engine!FHitResult Component", "context": "repl"}, timeout=60)["body"]["result"]
    component = int(re.search(r"\+0x(\w+) Component", text)[1], 16)  # a TWeakObjectPtr<UPrimitiveComponent>
    text = d.request("evaluate", {"expression": "?? &UnrealEditor_Core!GConfig->KnownFiles.Branches[0].InMemoryFile", "context": "repl"}, timeout=60)["body"]["result"]
    print("      config:", text.strip()[:120])
    config = re.search(r"0x([0-9a-f`]+)", text)
    config = config and config[1].replace("`", "")
    d.request("continue", {"threadId": tid})
    print("      objects:", count, "item size", size)

    first = struct.unpack("<Q", read(struct.unpack("<Q", read(chunks, 8))[0] + size + 8, 8))[0]
    assert size == 32 or struct.unpack("<i", read(first + 12, 4))[0] == 1, "the object table isn't read right, nothing is written"

    def item(i):
        return struct.unpack("<Q", read(chunks + i // 65536 * 8, 8))[0] + i % 65536 * size

    live, empty, natural = [], [], []
    for c in range((count + 65535) // 65536):
        n = min(65536, count - c * 65536)
        raw = read(item(c * 65536), n * size)
        for i in range(n):
            flags, obj, serial = struct.unpack_from("<QQi", raw, i * size)
            if not obj:
                empty.append(c * 65536 + i)
            elif (flags >> 32) & (GARBAGE | UNREACHABLE):
                natural.append((c * 65536 + i, obj, serial))
            elif serial:
                live.append((c * 65536 + i, obj, serial))
    random.seed(4)
    random.shuffle(live)
    random.shuffle(empty)
    print("      with a weak pointer:", len(live), "empty places:", len(empty), "already garbage or unreachable:", len(natural))
    page = k.VirtualAllocEx(h, None, 65536, 0x3000, 4)
    marked = [(live[i], GARBAGE if i % 2 else UNREACHABLE) for i in range(20)]
    cases = [("marked", i, o, n) for (i, o, n), _ in marked] + [("live", i, o, n) for i, o, n in live[20:100]] + \
            [("reused", i, 0, n + 1) for i, o, n in live[100:120]] + [("empty", i, 0, 5) for i in empty[:20]] + \
            [("natural", i, o, n) for i, o, n in natural[:20] if n] + [("never set", -1, 0, 0), ("zero", 0, 0, 0)]
    k.WriteProcessMemory(h, page, b"".join(struct.pack("<ii", i, n) for _, i, _, n in cases), len(cases) * 8, None)
    rule = [f"((FHitResult*)0x{page + 8 * j - component:x})->Component.IsValid()" for j in range(len(cases))]
    truth = [f"((FWeakObjectPtr*)0x{page + 8 * j:x})->IsValid()" for j in range(len(cases))]
    get = [f"((FHitResult*)0x{page + 8 * j - component:x})->Component.Get()" for j in range(len(cases))]
    objects = [f"IsValid((AActor*)0x{o:x})" if o else "IsValid(this)" for _, _, o, _ in cases]
    for (i, _, _), flag in marked:  # bits 32 and up of FlagsAndRefCount
        old = struct.unpack("<I", read(item(i) + 4, 4))[0]
        k.WriteProcessMemory(h, item(i) + 4, struct.pack("<I", old | flag), 4, None)
    answers = [ask(e) for e in (rule[:20], truth[:20], get[:20], objects[:20])]
    for (i, _, _), flag in marked:
        old = struct.unpack("<I", read(item(i) + 4, 4))[0]
        k.WriteProcessMemory(h, item(i) + 4, struct.pack("<I", old & ~flag), 4, None)
    more = [ask(e) for e in (rule[20:], truth[20:], get[20:], objects[20:])]
    a, b, g, v = (x + y for x, y in zip(answers, more))
    tally = {}
    for (kind, i, o, n), x, y, z, w in zip(cases, a, b, g, v):
        same = x == y and x in ("true", "false") and (z == f"0x{o:016x} UPrimitiveComponent*" if x == "true" else z == "nullptr") and (w == y if o else w == "true")
        tally.setdefault(kind, {}).setdefault("right, " + x if same else "WRONG", 0)
        tally[kind]["right, " + x if same else "WRONG"] += 1
        if not same and x == y == "false" and z == "nullptr" and kind == "live":
            tally[kind].setdefault("gone since the scan", 0)
            tally[kind]["gone since the scan"] += 1
            tally[kind]["WRONG"] -= 1
        elif not same and tally[kind]["WRONG"] < 3:
            print("      ", kind, i, "rule", x, "engine", y, "Get", z, "IsValid", w)
    print("      ", tally)
    check(not any(t.get("WRONG") for t in tally.values()), f"{len(cases)} weak pointers and objects as the engine says")

    W = [("this->Levels", "Num"), ("this->ExtraReferencedObjects", "Num"), ("this->LevelCollections", "Num"),
         ]

    got = ask([f"{o}.{f}()" for o, f in W] + [o for o, _ in W])
    for (o, f), x, y in zip(W, got, got[len(W):]):
        natvis = re.search(r"Num=(\d+)", y)
        want = str(len(y.strip('"'))) if f == "Len" else natvis[1] if natvis else "0" if "Empty" in y else None
        check(want is not None and x == want, f"{o}.{f}() = {x}, natvis: {y[:70]}")
    # A filled TMap: the engine's config. Its sparse array marks the used places in a bit array, which the rule doesn't read.
    data, number, _, inline, more, bits = struct.unpack("<Qii16sQi", read(int(config, 16), 44))
    words = read(more, (bits + 31) // 32 * 4) if more else inline
    used = sum(words[i // 8] >> i % 8 & 1 for i in range(bits))
    o = f"((FConfigFile*)0x{config})->"
    got = ask([o + "Num()", o + "Pairs.IsEmpty()", o + "Pairs.Num()", o + "Num() > 0"])
    check(got == [str(used), "false", str(used), "true"] and used > 0, f"config map: {got}, used places {used} of {number}")
    rows = [("IsValid(this)", "true"), ("IsValid(this->PersistentLevel)", "true"), ("!IsValid(this->PersistentLevel)", "false"), ("this->Levels.Num() > 0", "true"),
            ("this->Levels.IsValidIndex(0)", "true"), ("this->Levels.IsValidIndex(5000)", "false"), ("this->PersistentLevel.Get() == this->PersistentLevel", "true"),
            ("IsValid(this->NetDriver)", "false"), ("this->NetDriver.Get()", "nullptr"), ("this->PersistentLevel.Get()->Actors.Num() > 0", "true"), ("this->PersistentLevel.Get()->GetWorld()", "~0x[0-9a-f]{16} UWorld\\*")]
    for (e, want), x in zip(rows, ask([e for e, _ in rows])):
        check(re.fullmatch(want[1:], x) if want[0] == "~" else x == want, f"{e} = {x}")
    # A string of our own: FString::Len() has a copy in Core, so this is a call or the rule, and both must say 5.
    k.WriteProcessMemory(h, page + 32768, struct.pack("<Qii", page + 33000, 6, 8) + "Hello\0".encode("utf-16le"), 28, None)
    print("      FString:", ask([f"((FString*)0x{page + 32768:x})->Len()", f"((FString*)0x{page + 32768:x})->IsEmpty()"]))
except Exception as x:
    check(False, repr(x))
r = d.request("disconnect", {"terminateDebuggee": False}, timeout=15)
timer.cancel()
time.sleep(5)
check(r.get("success") and s.p.alive(pid), "editor alive 5 s after detach")
print("RESULT", "PASS" if good else "FAIL")
