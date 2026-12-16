# Working on the adapter

## Code map

The adapter is two layers: a DAP server that answers requests, and a debugger session that owns dbgeng. All dbgeng
calls run on one dispatcher thread (`dispatcher_.invoke`), because dbgeng is not thread-safe; that thread spends
most of its time inside `WaitForEvent` while the target runs.

| Area | File |
|---|---|
| Request handlers, one per DAP request | `src/service/dap_server_<request>.cpp` |
| Event wiring: breakpoint hit, exception, stop events; condition / hit count / logpoint check on each hit | `src/service/dap_server.cpp` (`wire_debugger_session`, `try_auto_continue_conditional_breakpoint_hit`) |
| dbgeng event callbacks (`Breakpoint`, `Exception`, …) | `src/debugger/debugger_session.cpp` |
| Breakpoints, module guess (`guess_owning_module`) | `src/debugger/debugger_session_breakpoints.cpp` |
| Values through the data model (locals, watch, hover, natvis) | `src/debugger/debugger_session_model.cpp` |
| Attach, dump files, the attach break | `src/debugger/debugger_session_targets.cpp` |
| Continue / step, `WaitForEvent` | `src/debugger/debugger_session_execution.cpp` |
| Stopping a running target (pause, breakpoint edits), resuming one the engine left suspended | `src/debugger/debugger_session_break_in.cpp` |
| Picking a step up after a hit that doesn't stop | `src/debugger/debugger_session_step.cpp`, the decision in `src/util/step_plan.h` |
| Memory watchdog | `src/debugger/debugger_session_memory_guard.cpp`, job object in `src/main.cpp` |
| Hit-count parsing | `src/util/hit_condition.h` |
| Function calls in logpoints: parser, symbols (DIA), interpreter, engine | `src/util/call_expression.cpp`, `src/debugger/pdb_symbols.cpp`, `debugger_session_call_expression.cpp`, `debugger_session_calls.cpp` |
| The adapter's own crash log | `src/util/crash_log.cpp` |
| Capabilities sent to the client | `src/service/dap_server_initialize.cpp` |

## Build and unit tests

**Neovim runs `build/windows-x64-release/src/dap-dbgeng.exe`.** Only a tested build goes there, so debugging keeps working
while you change the adapter. Work in progress is built, with the unit tests, in a folder of its own:

```powershell
cmd /c build.cmd wip
```

The test scripts take that one with `DAPDBGENG=<repo>\build\wip\src\dap-dbgeng.exe`.

The `Replay` tests play recorded sessions against the adapter. They need `DAP_DBGENG_WINDBG_PATH=C:\Windows\System32\dbgeng.dll`
(forward or back slashes, the dll itself) and the sample programs in `build/windows-x64/test-targets`, where the recordings
expect them; `build.cmd wip` puts them there. **Count the skipped tests: more than 4 means something is missing.** 4 need a
kernel target or `dbgsrv.exe`. 6 fail with
System32's dbgeng, with upstream v0.3.0 too: `MemoryReadWrite`, `SetExpressionAssignsNestedField`, `FunctionBreakpointStopsInMain`,
`InstructionBreakpointStopsAtAddress`, `CppExceptionFilterStopsAndDescribesTheThrow`, `DataBreakpointFiresOnWatchedWrite`.
`LaunchConditionalBreakpoint` and `LaunchBreakpointOpenDisassembly` fail now and then, also upstream: an event and a response swap places.

Plain `build.cmd` builds only the adapter, at the installed path. For the unit tests there, from a shell where `build.cmd`'s environment is set up
(or `scripts\With-DevEnv.ps1 <command>`, which enters the Visual Studio environment for one command):

```powershell
powershell -ExecutionPolicy Bypass -File scripts\With-DevEnv.ps1 cmake --build build/windows-x64-release --target dap-dbgeng-tests
```

```powershell
powershell -ExecutionPolicy Bypass -File scripts\With-DevEnv.ps1 ctest --test-dir build/windows-x64-release -R dap-dbgeng-tests
```

16 tests that drive a real engine skip themselves without one. To run them too, build everything (leave out `--target`) and
set `DAP_DBGENG_WINDBG_PATH=C:\Windows\System32\dbgeng.dll`.

The adapter writes its log to stderr. nvim-dap shows it in `%LOCALAPPDATA%\nvim-data\dap.log` with
`:lua require("dap").set_log_level("TRACE")`; the test scripts append it to `dbgeng_stderr.txt` in the current
folder.

After a rebuild, Neovim picks up the new exe at the next attach. Detach first: the build can't replace an exe that's
running.

## No engine calls from another thread, SetInterrupt included

Microsoft documents `IDebugControl::SetInterrupt` as safe from any thread. It isn't. dbgeng keeps "every thread is suspended" as bit 0x2
of its global `g_EngStatus`. The thread in `WaitForEvent` changes that variable without a lock (`SuspendExecution` sets the bit,
`ResumeExecution` clears it), and `DebugClient::SetInterrupt` ends with an unlocked `bts [g_EngStatus], 7`. When a breakpoint is hit
between that instruction's read and its write, the old value goes back and the bit is gone. `ResumeExecution` returns at once when the bit is clear, so the
target never runs again: pause still stops, continue does nothing, and after a detach every thread keeps a suspend count of 1,
some with a single step pending. An Unreal editor froze that way on 2026-12-16 (System32 dbgeng 10.0.26200).

So the adapter stops a target with `DebugBreakProcess`, which does the same without that write. Every way into the engine:

| From another thread | Now |
|---|---|
| Pause, breakpoint edit, disconnect (`interrupt`) | `DebugBreakProcess`; `SetInterrupt` only for kernel and remote targets |
| The same once more when no break-in came for 500 ms (watchdog) | `DebugBreakProcess` |
| Still none after 3 s and no event for 1 s (a target stuck in the loader) | `SetInterrupt`, once: without events the engine isn't writing |
| End of the detach drain after 2 s | `DebugBreakProcess` |
| Memory guard's abort at 4 GB | `SetInterrupt(EXIT)`, only while stopped: `engine_resume_gate_` keeps the engine from entering `WaitForEvent` or detaching meanwhile |
| Everything else | goes through the dispatcher; `throw_if_disposed` logs an error if not |

Two nets under it, both logged as warnings, because neither should ever be needed: after a detach, a target whose threads all stay suspended is
resumed (`resume_target_left_suspended`), and when `WaitForEvent` fails the console says so and the target is let go (`give_up_on_target`).

To reproduce: `clear_bit.py clear` clears the bit by hand, `fail` makes the wait fail. `addhammer.py` patches a test build that breaks in every few
milliseconds, `hammer.py engine 5 150` then freezes or crashes about 1 run in 3 the old way, `hammer.py adapter 5 280` none in 66,000 break-ins.
`engine_state.py` reads `g_EngStatus` and the engine's own suspend counts from a running adapter. All in `tools/unreal`, most in `freeze/`.

## Hits that repeat while a break-in is on its way

Until the thread of a `DebugBreakProcess` has reached its int3, a thread resumed from a breakpoint runs into the same int3 again, every time (why isn't
known). `util/break_in_repeats.h` drops those hits before conditions, hit counts and messages: same thread, breakpoint, address and registers. The first one that looks alike
is let through, because in a loop that leaves every register the same a real hit looks no different.

It ends when the break-in arrives or fails, and 1 s after it was sent: one that got lost must not swallow hits for good. The user's continue and steps
start over, whatever is still on its way. **Known cost:** if the break-in is held up for another reason while such a loop really runs, its hits are lost until then. Tests: `clearhit/`.

## How a step is picked up

dbgeng keeps a step (`p`, `t`, `gu`) to itself and drops it at every break, also at one the user never sees. So:

1. `begin_step` remembers thread, line and frame. The frame is named by the stack pointer its caller has after the return:
   the same for the frame's whole life, different on every level of a recursion.
2. After a hidden stop, `resume_silently` finds that frame on the thread's stack and puts breakpoint 60000, for that thread
   only, at the return address into it, or at the thread's instruction if it is still in it. Then `g`.
3. At that breakpoint, with the stack pointer right, the step is done or the same command is issued again.

Things that aren't obvious:

- **A thread can read one byte past its instruction**: it ran into an int3 whose event is still queued. A breakpoint there
  corrupts it. `true_instruction` checks; if unsure, no breakpoint is set and the console says "step lost, press pause".
- The engine reports the breakpoint a step starts from again, up to nine times in a row in a busy editor. Same address and
  same registers: no new hit.
- It sometimes ends a line step one instruction on, in the middle of the line. That step is issued again.
- A callback that answers "go on" loses the step too. During a step such events break, and the step is picked up.
- During a logpoint's call the stepping thread stays frozen, and the call gets 1 s instead of 5.
- Not covered: an exception that unwinds past the frame. The editor runs on, as before.

## Rules for inlined helpers

`src/debugger/inlined_rules.cpp` is asked only where the interpreter would say "is inlined here, no copy to call". To add one:
read the engine's code, find every field with `find()` or `integer()` **before** reading memory, return nothing if one is
missing, throw when the memory makes no sense. Then add cases to `inlined/inlined.cpp`, also one with the field missing, and
compare with the engine in `inlined/engine.py`. `IsValid` needs the object's item in `GUObjectArray`: the object's own
`RF_MirroredGarbage` misses `Unreachable`.

## Test scripts (`tools/unreal`)

Python 3, run with `-I -X utf8` (`-X utf8` because some scripts print Unicode and a cp1252 console crashes them).
They drive the adapter over DAP the way nvim-dap does, against a running editor. The adapter defaults to this
checkout's release build (`DAPDBGENG` overrides it); the engine to the 5.8 launcher install
(`UNREAL_ENGINE_ROOT` overrides it, pointing at the folder that holds `Engine\`).

| Script | Does |
|---|---|
| `launch_editor.ps1 -Project <uproject> [-Engine …] [-Exe …]` | starts a test editor, waits for its window + 30 s, prints the pid |
| `dbgeng_probe.py <pid>` | the `Dap` client class other scripts use, memory sampling, `alive(pid)`; run alone it does six basic checks |
| `dbgeng_short.py <pid> detach\|logpoint\|condition` | one small test per session; `start()` / `finish()` are the attach/detach helpers |
| `dbgeng_model.py <pid>` | locals, expansion, hover, watch through the data model |
| `dbgeng_hits.py <pid>` | hit counts and logpoints |
| `clearhit/clearhit.py`, `clearhit/hitcount.py` | on their own program (`build.cmd`): is a hit printed or counted more than once around a pause, clear or edit? Mode `core` starves the break-in thread, so it happens nearly every time |
| `dbgeng_memory.py <pid> [soft_mb] [cap_mb]` | memory guard (`700 3000` for a quick run) |
| `dbgeng_stress.py <pid> [phase …]` | the stress test: phases `cycles stops burst bad churn logpoint exits`, opt-in `unknownfile`; checks the editor after each phase |
| `killtest.py <pid>` | kills the adapter while attached: **costs you the editor**, use a throwaway one |
| `rescue.py <pid>` | unfreezes an editor left suspended by a dead adapter (only after a pause stop) |
| `dump.py <dmp> [command …]` | opens a crash minidump and runs debugger commands on it |
| `edtest.py <pid> <scenario ...>` | scenarios the way Neovim drives the adapter; the `calls*` ones need `DAPDBGENG_TEST_CALLS=1` |
| `call-engine-probe/calltest.py [scenario ...]` | function calls from logpoints on its own `ce.exe` (`build.cmd` first); needs no editor |
| `call-engine-probe/names.py [scenario ...]` | calls by name and their results on `names.exe` (`build.cmd` first); `baseline OLD_ADAPTER` compares expressions without a call with an older build |
| `human/human.py [edits] [bursts]` | breakpoint edits at a person's pace on `human.exe` (`build.cmd` first): run it on every change to the wait loop or breakpoints. `CALLS=1` puts a call in each logpoint |
| `steps/steps.py <step> <kind> <where>` | how many steps are lost to hits that don't stop, through the adapter (`build.cmd` first) |
| `steps/stepprobe.sh <mode> <step> <where> <steps> <threads> <period> <work>` | the same straight on dbgeng, with three ways to finish the step; no adapter involved |
| `steps/rules.py <scenario> [steps]` | what a step must do besides: recursion, real stops, pause, edits, detach, step in at the entry, slow calls. `detach_output` takes about 24 s a round, so give it a long enough time limit |
| `edtest.py <pid> session` | five minutes of a user's debugging in the editor (`SESSION_S` seconds); every step is checked |
| `steps/repeats.py <free\|step\|pause> [seconds]` | does a logpoint print every hit exactly once? counted against the program's own counters |
| `inlined/inlined.py` | the rules for inlined helpers on two small programs, one with layouts they must refuse (`build.cmd` first) |
| `inlined/engine.py <pid>` | the same rules against the engine's own answers; marks objects as garbage for a moment, so only in an editor started for it |
| `fields/fields.py` | setting fields, function and data breakpoints, the C++ exception filter (`build.cmd` first) |
| `gamecode.py` | calls on the DarkSwarm project's own code; starts and closes its own editor |
| `crash_names.py`, `dump_where.py <dmp>` | function names for the `[crash]` lines of an adapter that crashed; the crash address of its dump |
| `root-cause-26/` | the open crash: test programs and the instruction-pointer check (below) |

All engine-line tests use `Engine/Source/Runtime/Slate/Private/Framework/Application/SlateApplication.cpp:1631`
in `FSlateApplication::Tick`: hit every frame on the game thread, with a local `TickType`. If the engine version
moves that line, update `SLATE_LINE` in `dbgeng_probe.py`.

### Rules that keep the test editor alive

- **Never kill a script that owns an attached adapter**: no Task Manager, no `timeout`, no tool that kills the
  process tree. The adapter dies with the script, and an editor stopped at a breakpoint is then lost. Let a stuck
  script finish, or close its stdin.
- **Every script must detach**, also when it fails: wrap the body in `try/finally: finish()`.
- **"Is it running?"**: `(Get-Process -Id <pid>).Responding`. A stopped or frozen editor's window stops answering.
  CPU-time deltas don't tell them apart.
- **Leaked suspend counts**: attach, run `~` in the Repl, read `Suspend: N`. All threads at 1 is only your session;
  2 or more means an earlier adapter died attached.
- **Use a throwaway editor**, never the one with your unsaved work.
- The editor process is `UnrealEditor-Win64-DebugGame` (DebugGame) or `UnrealEditor` (Development).
- Since `7934333` an attach reports exactly one stop ("Paused after attach."). Older scripts that continued past an
  "early" stop leave the editor running and their next `continue` fails with "The debuggee is already running."

### Reading a crash dump

```powershell
python -I -X utf8 tools\unreal\dump.py "<Project>\Saved\Crashes\UECC-…\UEMinidump.dmp" ".ecxr" "r" "kn 10" "dq @rsp L20" "ub @rip L12"
```

`.ecxr` switches to the crashing thread's context. Unreal zeroes PE timestamps, so game-module symbols often don't
load from a dump (names come out as the nearest export, which is misleading). Registers, stack memory and
disassembly are still right. For line numbers, read the PDB directly:
`llvm-pdbutil dump -modules <pdb>` to find the `.obj`'s module index, then `llvm-pdbutil dump -l -modi=<n> <pdb>`.
Offsets there are section-relative: section 1 usually starts at RVA `0x1000`.

### Root cause 26 tests

Build the test programs from a Visual Studio developer prompt, in `tools/unreal/root-cause-26`:

```powershell
cl /nologo /Od /Zi /EHsc target.cpp /link /DEBUG
```

```powershell
cl /nologo /Od /Zi /EHsc target_mt.cpp /link /DEBUG
```

`target.cpp` copies the crash's call shape: a by-reference argument built from `rax`, with data above 4 GB, so a
one-byte skip prints `CORRUPT` and exits with code 3. `target_mt.cpp` runs it on four threads.

- `skiptest.py [scenario …]` / `skiptest_mt.py`: plain, condition true/false, step in/out, continue, hit count.
- `editor_rip.py <pid> [rounds]`: against an editor: conditional stops with one-instruction steps, then step in →
  step out → continue, then false-condition hits, then detach. Flags any stop whose `rip` isn't the breakpoint
  address.

## Ideas not done yet

- Move the condition / logpoint check out of dbgeng's Breakpoint callback (root cause 26, suspect 2).
- Advertise `supportsEvaluateForHovers = true` in `dap_server_initialize.cpp`; the Neovim config patches it
  client-side today.
- Header breakpoints in every module that has the line, not just the guessed one.
- Retry unverified breakpoints when their module loads.
- A picker in `:UnrealAttach` when several editors run.
- Measure logpoint cost per hit (~6/s seen; editor frame rate or adapter overhead is unknown).

## Upstream

Keep `origin` pointing at your fork and add upstream to pull its fixes:

```powershell
git remote add upstream https://github.com/svnscha/dap-dbgeng.git
```

```powershell
git fetch upstream; git merge upstream/main
```

Upstream's own docs are in `docs/` (MkDocs); this folder is ours and isn't in their site's nav.
