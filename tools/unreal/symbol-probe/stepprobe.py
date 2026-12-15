"""Research for function calls in logpoints: calls two of the user's functions and times the evaluator.
usage: DAPDBGENG_TEST_CALLS=1 python -I -X utf8 stepprobe.py <editor pid>"""
import os
import sys
import time
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
pid = sys.argv[1]
sys.argv = [sys.argv[0], pid, "none"]
import importlib.util
src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "edtest.py"), encoding="utf-8").read()
src = src[:src.rindex("\nmain()")]
ns = {"__name__": "ed", "__file__": os.path.abspath(__file__)}
exec(compile(src, "edtest.py", "exec"), ns)
s = ns["Scenario"]("stepprobe", int(pid))
timer = ns["guard"](s, 150)  # run it with an outer timeout of 210 s or more
try:
    s.attach()
    game = "UnrealEditor_DarkSwarm_Win64_DebugGame"
    V = "UnrealEditor_Core!UE::Math::TVector<double>::"
    calls = [f"$call {game}!ADS_CrawlerGroup::GetNumCrawlersAlive int i:0",
             f"$call {V}IsZero int p:{V}ZeroVector", f"$call {V}IsZero int p:{V}OneVector"]
    s.set_bps(ns["SLATE"], [{"line": 1631, "logMessage": "LP " + " | ".join("{" + c + "}" for c in calls)}])
    n = s.cont()
    time.sleep(3)
    ls = s.d.lp_lines(n)
    print("CALLS", len(ls), "lines:", sorted(set(ls)), flush=True)
    n = s.d.mark()
    s.set_bps(ns["SLATE"], [{"line": 1631}])
    g = s.wait_stop(n, "stop")
    fid, t0 = g[1].get("id", 0), time.time()
    R = f"{game}!Z_Registration_Info_UClass_ADS_CrawlerGroup"
    for e, times in [("TickType", 3), ("this", 2), (R, 2), (f"{R}.OuterSingleton", 1), (f"{R}.OuterSingleton->ClassDefaultObject", 1),
                     (f"({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject", 3),
                     (f"(({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject)->Crawlers", 3),
                     (f"(({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject)->Manager", 2),
                     (f"(({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject)->Crawlers.Num()", 2),
                     (f"(({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject)->Crawlers.Count()", 2),
                     (f"(({game}!ADS_CrawlerGroup*){R}.OuterSingleton->ClassDefaultObject)->GetNumCrawlersAlive()", 2),
                     (f"{V}OneVector", 2), (f"{V}OneVector.X > 0.5", 2), ("(int)TickType", 2), ("sizeof(TickType)", 2),
                     (f"{V}IsZero", 1), ("$TID", 2), ("NoSuchName", 2)]:
        if time.time() - t0 > 60:
            print("out of time before", e)
            break
        out = []
        for _ in range(times):
            t = time.time()
            r = s.d.request("evaluate", {"expression": e, "frameId": fid, "context": "watch"}, 40)
            out.append(round((time.time() - t) * 1000, 1))
        b = r.get("body") or {}
        text = b.get("result") or (b.get("error") or {}).get("format") or r.get("message") or ""
        print(f"  {e!r}: {out} ms -> {text[:110]!r} type {b.get('type')} mem {b.get('memoryReference')}", flush=True)
except Exception as e:
    print("ERROR", repr(e), flush=True)
finally:
    timer.cancel()
    timer = ns["guard"](s, 45)
    s.set_bps(ns["SLATE"], [])
    s.cont()
    s.teardown()
    timer.cancel()
    print("health", ns["editor_health"](int(pid), "end"))
