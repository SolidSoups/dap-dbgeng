# What the fork changes, and why

Upstream: [svnscha/dap-dbgeng](https://github.com/svnscha/dap-dbgeng) v0.3.0 (MIT). All changes are on branch
`unreal-fixes`. Measured on a DarkSwarm DebugGame editor (UE 5.8, ~1,150 modules), adapter private memory.

## Before and after

| Situation | Upstream v0.3.0 | This fork |
|---|---|---|
| Attach | 0.3 s, 0.03 GB | same; the first attach to a fresh editor can take ~17 s (symbol cache) |
| First stop at a breakpoint, stack shown | 0.69 GB | 0.13–0.69 GB (depends on modules in the stack) |
| Breakpoint set after attach | hang, 9.7 GB after 9 min, never answered | 0.0–0.1 s |
| Breakpoints saved before attaching | (same hang) | verified; first stop 4 s after `F5`, 251 MB peak |
| Condition false / true | never answered (same hang) | no stop / stop in 0.2 s |
| Logpoint | rejected | works, ~6 lines/s on a per-frame line, 0.14 GB flat |
| Hover | always empty | `TickType` → `PlatformAndInput (0x2)` in 0.0 s |
| Locals | eager tree, `class FString` | 0.1 s, natvis, children read on expand |
| `ld *` (every module's symbols) | 9.7 GB | aborted at the soft limit |
| Client gone without `disconnect` | editor killed | editor detached, keeps running |
| Adapter killed while attached | editor dies | editor survives (frozen if it was stopped; see troubleshooting) |
| Stress test (52 checks) | several hangs | 52/52 |

## Patches, by commit

| Commit | Change | Files |
|---|---|---|
| `cb06c64` | **Module-qualified breakpoints**: guess the module from the file's folders (`Runtime/Slate/…` → `UnrealEditor_Slate`), `ld` it, then `` bu `module!path:line` ``. **No `/w` conditions**: the adapter already evaluates conditions on hit. **Logpoints** (`logMessage`, `{expr}`, `{{`/`}}`). **Detach on exit**: `AddProcessOptions(DEBUG_PROCESS_DETACH_ON_EXIT)` after every wait, so a dead adapter no longer kills the editor | `debugger_session_breakpoints.cpp`, `dap_server_set_breakpoints.cpp`, `dap_server.cpp`, `debugger_session_execution.cpp` |
| `9628a1a` | **Data model values**: locals, watch, hover, logpoint values and expansion read through `IDataModelManager`, so natvis applies; `Unreal.natvis` loaded automatically from the engine the modules come from (`DAPDBGENG_NATVIS` for more). Locals walked by key, never evaluated by name (by-name lookups fell back to a 4-CPU-minute all-symbol search). **Hover** evaluates expressions only. **Hit counts** with Visual Studio's rules. **Detach on dispose** instead of terminate | `debugger_session_model.cpp`, `util/hit_condition.h`, `dap_server_evaluate.cpp` |
| `5d9e423` | **Memory cap**: `SYMOPT_NO_UNQUALIFIED_LOADS`; a watchdog that interrupts engine work above 4096 MB (`DAPDBGENG_MEMORY_SOFT_MB`); a job object hard cap of 5120 MB (`DAPDBGENG_MEMORY_CAP_MB`) | `debugger_session_memory_guard.cpp`, `main.cpp` |
| `7a39902` | **Stress-test fixes**: a breakpoint in a file no loaded module owns is refused instead of searching all modules (4+ min, 3.6 GB); the destructor interrupts a running target before teardown (it used to stay attached); a watch never runs its text as a debugger command (a watch of `bc *` cleared all breakpoints); `continue` ignores a dead thread id | `debugger_session_breakpoints.cpp`, `dap_server.cpp`, `dap_server_evaluate.cpp`, `dap_server_continue.cpp` |
| `9059cf1` | **Thread-name exceptions** (`0x406D1388`, raised by Unreal for every new thread) are passed to the program instead of stopping, which stopped every PIE start. **Config-suffixed modules**: `UnrealEditor_DarkSwarm_Win64_DebugGame` matches folder `DarkSwarm`. **Empty scopes** (frames without symbols) left out | `debugger_session.cpp`, `debugger_session_breakpoints.cpp`, `dap_server_scopes.cpp` |
| `7934333` | **Finish the attach at the break-in**: `attach()` waits for the attach break (30 s limit), so breakpoints saved before attaching see every module. Before, they went out with 0 modules known as unqualified breakpoints; dbgeng then retried them against each of ~850 loading modules, reached 5.1 GB and died of a stack overflow | `debugger_session_targets.cpp` |
| (this commit) | `build.cmd` finds Visual Studio by itself; these docs; test scripts in `tools/unreal` | |
| (2026-12-14) | **UTF-8 output**: engine output is converted from the ANSI code page to UTF-8, and DAP messages are serialized with `error_handler_t::replace`. A Danish audio device name (`Højttalere`) in an Unreal log line arrived as the byte `0xF8`; the strict `dump()` threw on the writer thread and ended the adapter (`0xC0000409`), and the editor crashed at the next breakpoint hit | `debugger_session.cpp`, `dap_server.cpp`, `dap_trace_recorder.cpp` |
| (2026-12-14) | **Logpoints leave the Breakpoint callback**: the callback records the hit and lets dbgeng break; the wait loop formats the message and resumes with `g` once `WaitForEvent` has returned, the same state a user's Continue starts from. First step toward function calls in logpoints (a call has to run the target, which can't happen inside the callback). Conditions and hit counts still run in the callback | `dap_server.cpp`, `dap_server.h`, `dap_server_session_events.cpp` |
| (2026-12-14) | **Pause and breakpoint updates during a logpoint's silent stop** claim that stop instead of calling `SetInterrupt`, which is lost when nothing is running; the wait loop hands the stop over instead of resuming. Without this a breakpoint edit while a slow logpoint fired hung the adapter and froze the editor. Editor harness `tools/unreal/edtest.py` (one adapter per scenario, every DAP message logged, stops when the editor freezes) | `dap_server.cpp`, `dap_server.h`, `dap_server_pause.cpp`, `tools/unreal/edtest.py` |
| (2026-12-15) | **Conditions and hit counts leave the Breakpoint callback too**: the callback only records any hit with a condition, hit condition or log message; the wait loop decides condition → hit count → log or stop (Visual Studio's order) after `WaitForEvent` returns. No `g` inside the callback any more (the root cause 26 suspect). Conditions fall back from `dx` to `??` when `dx` gives no true/false (enum compared with a number, `TickType == 99`). **Known gap, unchanged**: a skipped hit inside a call you step over drops the step (the target runs to the next stop); tried GO status, `gc` in the callback, `gc` from the wait loop and a `"gc"` breakpoint command, none kept the step inside the adapter (notes, debugger-dbgeng.md). **Disconnect claims a hit being decided** (it called `SetInterrupt` directly, lost while nothing runs: adapter hung on a disconnect during a slow logpoint); the wait loop holds the gate through `continue_()`. Editor scenarios for conditions, hit counts and stepping added to `edtest.py` | `dap_server.cpp`, `dap_server.h`, `dap_server_session_events.cpp`, `tools/unreal/edtest.py` |
| (2026-12-15) | **Stray int3s and detach**: a `0x80000003` that reaches the Exception callback is classified (`util/stray_break.h`, logged as `int3 <kind> …`). A late hit on a removed adapter breakpoint is continued as handled; an engine break-in only when no pause/update/attach wants a stop; a user int3 (`__debugbreak`, `ensure`, `check`) always stops. **Detach drains** queued events first (run until 200 ms quiet, 2 s cap, every stop continued): a queued late hit at detach was unhandled and killed the editor (exit code 3). Test program `tools/unreal/stray-int3/` | `debugger_session.cpp`, `debugger_session_execution.cpp`, `debugger_session_command.cpp`, `debugger_session_breakpoints.cpp`, `dap_server.cpp`, `util/stray_break.h`, `tests/util/stray_break_tests.cpp` |
| (2026-12-15) | **No silent freeze after a continued int3**: the engine's own int3 filter (`sxd bpe`) is off, so it no longer stops on a late hit the callback continued; if it still stops on a continued break-in, `wait_for_event` resumes. **Lost interrupts** are sent again after 500 ms (a breakpoint edit or pause used to wait forever). The engine status is set back to GO after a timed-out wait. Test: `tools/unreal/stray-int3/latehit.py` | `debugger_session.cpp`, `debugger_session_execution.cpp`, `debugger_session_memory_guard.cpp`, `debugger_session_targets.cpp`, `debugger_session_command.cpp` |
| (2026-12-15) | **Call engine, no user syntax yet**: `call_function` (`debugger_session_calls.cpp`) runs a function on the thread stopped at a breakpoint through a small code page in the target (`util/call_stub.h`) and restores every register. Other threads are frozen for 100 ms, then run; after 5 s, or on a pause, edit, disconnect or another thread's real stop, the call is left running and its thread is restored when it returns. A call that crashed is disabled until the breakpoint is edited. Test hook only: start the adapter with `DAPDBGENG_TEST_CALLS` set and write `{$call module!function int i:1}` in a log message |
| (2026-12-15) | **Crash log**: an adapter that crashes writes `[crash]` lines with the stack to stderr and `%TEMP%\dap-dbgeng-<pid>.dmp`. `tools/unreal/crash_names.py` adds function names from the map file of the same build. **Stress test at a person's pace**: `tools/unreal/human/` (edits 0.3-2 s apart, and the clear-all burst of one request per file) | `util/crash_log.h/.cpp`, `main.cpp`, `tools/unreal/human/` |
| (2026-12-15) | **Function calls by name in logpoints**: `{Request.Target.GetKind()}`, arguments, chains, `!`, one comparison ([using.md](using.md#calling-functions-in-logpoints)). Symbols come from the PDBs through DIA (`msdia140.dll`, copied next to the exe by the build), used only when the PDB matches the loaded module. Anything uncertain is refused with a reason. A failed expression is remembered until the breakpoint is edited or a module loads, so it costs its search once. Tests: `tools/unreal/call-engine-probe/names.py`, `gamecode.py` | `util/call_expression.h/.cpp`, `pdb_symbols.h/.cpp`, `debugger_session_call_expression.cpp`, `dap_server_calls.cpp`, `debugger_session_model.cpp` |
| (2026-12-16) | **A step survives hits that don't stop.** The engine forgets its step at every break, and a logpoint, a false condition, a continued int3 or another thread's C++ exception or thread name is one: 80-100 of 100 steps were lost with a logpoint in the stepped call or on a busy line. The adapter now remembers the step and, after such a hit, picks it up with a one-shot breakpoint for that thread (how: [development.md](development.md#how-a-step-is-picked-up)). Also during a breakpoint edit. Step out reports "step", and a `__debugbreak` or crash during a step "exception". Tests: `tools/unreal/steps/`, `edtest.py session` | `debugger_session_step.cpp`, `util/step_plan.h`, `debugger_session.cpp`, `debugger_session_execution.cpp`, `dap_server.cpp` |
| (2026-12-16) | **Detach ends within about 2 s, whatever the target sends.** The wait for late int3s counted every debug event, so an editor that logs or starts threads all the time could keep it waiting forever | `debugger_session_command.cpp` |
| (2026-12-16) | **Four of five repeated hits are dropped.** To leave a breakpoint the engine steps the thread over it; another thread's event in between cancels that and the thread hits again. Dropped only if the thread was seen still standing on the breakpoint at the next event, and its registers are the same. A repeat with no other event in between can't be told from a loop that counts in memory only, so it is still reported. Test: `tools/unreal/steps/repeats.py` | `debugger_session_repeats.cpp` |
| (2026-12-16) | **Struct fields can be set again, and locals have an address again.** Both broke on 2026-12-12 when values moved to the data model (`9628a1a`): `setVariable` on a field ran `r <field>=<value>`, the register command, and stack locals lost their `memoryReference`. A computed entry ("[Raw View]", a natvis item named like a field) is refused | `dap_server_set_variable.cpp`, `debugger_session_model.cpp` |
| (2026-12-16) | **Unreal's inlined helpers work in logpoints**: `Num()`, `IsEmpty()`, `IsValidIndex(i)`, `Len()`, `IsValid(Ptr)`, `Weak.IsValid()`, `.Get()`. There is no function left to call, so a rule reads the same fields the engine's code reads. A field, enum value or global that the PDB doesn't have: no rule, "is inlined here" as before | `inlined_rules.cpp`, `debugger_session_call_expression.cpp`, `pdb_symbols.cpp` |
| (2026-12-16) | **No editor left frozen after a pause**: a pause, breakpoint edit or detach no longer calls `SetInterrupt`, which races with the engine (see "No engine calls from another thread" in development.md). A target the engine left suspended is resumed after the detach; when the engine loses the target, the console says so and the target is let go | `debugger_session_break_in.cpp`, `debugger_session_command.cpp`, `dap_server_session_events.cpp` |
| (2026-12-16) | **A hit no longer repeats during a pause or breakpoint edit**: while a break-in is on its way the engine reports one hit again and again; logpoints printed it up to 2,115 times and hit counts stopped early. Dropped after the first | `util/break_in_repeats.h`, `debugger_session_repeats.cpp`, `debugger_session_break_in.cpp` |

## Neovim side (in the windows-nvim config)

| Piece | Where | Why |
|---|---|---|
| `dap.adapters.dbgeng`, `disconnect_timeout_sec = 15` | `dap.lua` | nvim-dap kills the adapter when `disconnect` isn't answered in time; detaching takes up to ~1.5 s |
| Attach config: `type = "dbgeng"`, `processId`, `stopAtEntry = false`, `dbgengPath` | `unreal.lua` `attach_to` | the adapter can't find `dbgeng.dll` by itself |
| `listeners.after.initialize["unreal_hover"]` sets `supportsEvaluateForHovers = true` | `dap.lua` | the adapter reports `false` (upstream default), so nvim-dap and dap-view hover with context `repl`, which runs the word as a debugger command. The clean fix is `supports_evaluate_for_hovers = true` in `dap_server_initialize.cpp` |
| `listeners.after.event_stopped["unreal_attach_break"]` | `dap.lua` | continued the attach break; never fires since `7934333`, can go |
| Exit hook on `ExitPre`, waits up to 20 s for the detach | `unreal.lua` | nvim-dap's own `ExitPre` hook kills attached adapters 0.1 s into the detach, which left every editor thread suspended once more: a frozen editor after every Neovim exit. Ours is registered before nvim-dap loads, so it runs first |
| Pause sends a thread id | `dap.lua` | without one nvim-dap opens a picker of ~90 threads |
| `<leader>dH`, `<leader>dl` | `dap.lua` | hit counts and logpoints |

## Root causes worth knowing

These shaped the design; each cost time to find.

- **Bare-path breakpoints search every module.** `` bu `C:\full\path.cpp:line` `` makes dbgeng load every module's
  line tables: minutes, gigabytes. That was the "conditional breakpoint hang"; conditions had nothing to do with it.
- **`IDebugSymbolGroup2` ignores natvis.** Only the data model (`dx`, `IDataModelManager`) applies it.
- **The data model evaluator is plain C++**, not `dx`: it rejects `@$curframe`, `Debugger.Sessions` and
  `Module!symbol`. The fork rewrites `Module!sym` to `ld Module` + `sym`.
- **Unreal zeroes PE timestamps.** Symbols matched at attach through the module's file handle; once unloaded
  (`.reload /u`) they never come back with full symbols. So the memory guard aborts work instead of unloading.
- **Kill-on-exit**: a debugger dying kills its debuggee. `DebugSetProcessKillOnExit(FALSE)` doesn't cover dbgeng's
  own debug object; `DEBUG_PROCESS_DETACH_ON_EXIT` does.
- **An adapter killed while the editor is stopped at a breakpoint dooms the editor**: the breakpoint exception is
  never answered and is unhandled once threads resume (`0x80000003`).
- **An adapter that dies while the editor runs dooms it too, later**: detach-on-exit keeps the editor alive, but
  the breakpoint bytes stay in its code, and the next hit is an unhandled `0x80000003`. Anything that ends the
  adapter early matters, such as a log line that isn't UTF-8.
- **The Breakpoint event callback always returns `DEBUG_STATUS_BREAK`** (`debugger_session.cpp`), overriding the
  engine. Engine-side `bp … "gc"` typed in the Repl always stops. Not changed; DAP breakpoints don't need it.
- **Column breakpoints are impossible**: MSVC PDBs have no column data.
- **Headers span modules**: an engine header's lines appear in many modules; the module guess picks one.

## Root cause 26

**Editor crashed during Step Out after a conditional breakpoint (2026-12-13). Not yet reproduced.**

The user set the condition `Request.Target.Actor.DebugPtr != 0` on the line above a call to
`FDS_DamageShape::Single(...)` in game code (DebugGame, unoptimized), stopped, stepped into `Single`, pressed Step
Out: `EXCEPTION_ACCESS_VIOLATION reading 0x6997bef8` inside `Single`.

From the minidump:

- `Single`'s fourth by-reference argument held `00000000'6997bef8`; the real address was `000001e3'6997bef8` (that
  memory holds a unit vector, and the other three arguments are `000001e3'…`).
- The breakpoint's line starts with `48 8b 84 24 68 03 00 00`, `mov rax,[rsp+368h]` (load `&Request`), followed by
  `add rax,30h` and `mov [rsp+20h],rax` (the stack argument). Only that argument comes from `rax`.
- Run from one byte later, the bytes decode as `mov eax,[rsp+368h]`, which zeroes the upper half of `rax`. That's
  the exact damage. So the thread resumed at the breakpoint address **+1** after the original byte was restored:
  the trap was handled like a hard-coded `int 3`, which debuggers skip.

Not reproduced so far:

- Test program with the same call shape (`tools/unreal/root-cause-26/target.cpp`), one thread: plain, condition
  true and false, step in, step out, continue, breakpoint changes while running. All clean; the instruction pointer
  equals the breakpoint address at every stop.
- Same program with four threads on one breakpoint (`target_mt.cpp`): steps get cut short by other threads' hits,
  and the cut-short thread later reports "Paused on exception 0x80000004". The program dies after detach in 4 of 5
  scenarios. A real bug in the same family, but no byte skip.
- Test editor, engine line `SlateApplication.cpp:1631`, condition `(int)TickType >= 0`, 30 stops with instruction
  steps and step in → step out → continue, 10 s of false-condition hits, detach (`editor_rip.py`). All clean.

**Lead (2026-12-13, found while writing these docs):** on the single-threaded `target.exe`, attached and stopped
before the breakpoint is set (the current `dbgeng_short.start()`), **Step In from a conditional breakpoint was
reported as a new hit of the same breakpoint at the same address in 2 of 4 runs**, instead of entering `Single`.
Plain breakpoints never did that (0 of 7). So stepping off a conditional breakpoint can be swallowed into a fresh
hit: the condition is checked again inside the Breakpoint callback in the middle of dbgeng's step-off. That is the
path suspect 2 below names. Reproduce: `skiptest.py cond_true_step` a few times, look for
`stepIn: breakpoint 'Paused on breakpoint 0.'`.

Suspects, untested:

1. A stale breakpoint trap from the multi-thread family above.
2. The condition (`dx`) and the follow-up `g` both run **inside dbgeng's Breakpoint event callback**
   (`dap_server.cpp`, `on_breakpoint_hit` → `try_auto_continue_conditional_breakpoint_hit` →
   `auto_continue_after_hit`), before dbgeng has finished handling the hit. dbgeng doesn't document running
   execution commands from inside an event callback. Moving the check out of the callback (return `BREAK`, evaluate
   on the dispatcher thread after `WaitForEvent` returns, then `g`) would rule this out.

Not covered yet: a game-module line with PIE running, a condition through natvis (`TObjectPtr`'s `DebugPtr`), and
nvim-dap's requests during the stop (dap-view's scopes, hover, watches). Next step: reproduce on the real line with
`dap.set_log_level("TRACE")` on, and check `rip` against the breakpoint address at each stop.
