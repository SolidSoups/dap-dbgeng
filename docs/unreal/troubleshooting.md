# Troubleshooting

## Build

**`vswhere.exe not found` / `No Visual Studio with the C++ x64 tools found`.** Install Visual Studio 2022 or newer
with the "Desktop development with C++" workload.

**`vcpkg not found`.** In the Visual Studio Installer, Modify → Individual components → "vcpkg package manager".
Or point `VCPKG_ROOT` at your own vcpkg clone before running `build.cmd`.

**vcpkg fails to download.** The first build fetches fmt, spdlog, nlohmann-json and gtest from GitHub. Behind a
proxy, set `HTTPS_PROXY` (and `HTTP_PROXY`) in the shell first. If GitHub is blocked entirely, build on another
machine and copy `build\windows-x64-release\src\dap-dbgeng.exe` and `msdia140.dll` next to it (only function calls in logpoints need the DLL).

**`C1083: Cannot open compiler generated file: ''`.** Windows' 260-character path limit, hit by vcpkg's build
folders when the repo sits deep. Clone to a short path (`%USERPROFILE%\src\dap-dbgeng`), or pass
`-DVCPKG_INSTALL_OPTIONS=--x-buildtrees-root=C:\vb` to the configure step (a CMake variable, not an environment
variable).

**`build.cmd` behaves oddly or says a command isn't recognized.** Batch files need CRLF line endings. The repo's
`.gitattributes` keeps `*.cmd` as CRLF; if an editor saved it with LF, convert it back.

**From Git Bash**: `cmd //c build.cmd`. The script changes to its own folder first, so the current folder doesn't
matter.

## Attach

**`F5` does nothing useful / "no project".** Neovim must be started in the project folder (where the `.uproject`
is). `unreal.lua` finds the project from the current folder.

**Attach fails or attaches to the wrong editor.** `:UnrealAttach` takes the first `UnrealEditor*` process that
`tasklist` lists. Close the other editors. A DebugGame editor's process is `UnrealEditor-Win64-DebugGame.exe`, a
Development one is `UnrealEditor.exe`; both match. In PowerShell, `Get-Process UnrealEditor` misses the DebugGame
one: use `Get-Process | ? ProcessName -like 'UnrealEditor*'`.

**Access denied.** The editor runs elevated (as administrator) and Neovim doesn't, or the other way round. Run both
the same way.

**Adapter not found / exits at once.** Check the path in `dap.adapters.dbgeng` in `lua/plugins/dap.lua` points at
your built exe ([setup.md step 3](setup.md#3-neovim-config)).

## Breakpoint stays hollow

Hover it in the Breakpoints panel for the message.

- **"No loaded module matches this file's folders"**: the adapter picks the module from the file's folders: the
  deepest folder named like a loaded module (`Slate` → `UnrealEditor_Slate`, `MyGame` →
  `UnrealEditor_MyGame` or `UnrealEditor_MyGame_Win64_DebugGame`). Either the module isn't loaded yet (set the
  breakpoint again once it is) or no folder on the path is named like the module. The second case needs a change in
  `guess_owning_module` (`src/debugger/debugger_session_breakpoints.cpp`). It refuses to fall back to a search of
  every module, because that took minutes and gigabytes on the editor.
- **Engine breakpoints never verify, game ones do**: the engine's PDBs are missing. Tick "Editor symbols for
  debugging" in the launcher's engine options.
- **A breakpoint in a header doesn't stop**: headers compile into many modules; the breakpoint lands in one. Set it
  in the calling `.cpp`.
- **Column breakpoints** can't work: MSVC writes no column data.

## No values, or `class FString` instead of text

The adapter loads `Engine\Extras\VisualStudioDebugging\Unreal.natvis` from the engine that the editor's modules come
from. If types show raw, check that file exists. More natvis files: set `DAPDBGENG_NATVIS` (`;`-separated paths)
before starting Neovim.

Globals: `GWorld` alone only resolves when its module's symbols are loaded; write `UnrealEditor_Engine!GWorld`.

## Source-built engine not found

`find_engine_root` in `lua/config/unreal.lua` reads the launcher's `LauncherInstalled.dat`. A source-built engine's
`EngineAssociation` is a GUID, registered under `HKCU\Software\Epic Games\Unreal Engine\Builds` (value name = the
GUID, data = the engine folder). The build, launch and compile-database commands then fail to find the engine.
Attaching and breakpoints are unaffected. Fix: teach `find_engine_root` to read that registry key when the
association isn't found in the launcher file (for example `reg query "HKCU\Software\Epic Games\Unreal Engine\Builds"`).

## Editor frozen after the adapter died

Symptom: the editor window stops responding, `(Get-Process -Id <pid>).Responding` is `False`, no adapter is
running. Each adapter that died while attached left one extra suspend count on every editor thread.

- **If it was paused (F6)**, rescue it: `python -I -X utf8 tools\unreal\rescue.py <pid>`. It attaches, reads the
  suspend counts, resumes the extra ones, and detaches.
- **Frozen after a pause and continue, adapters built before 2026-12-16**: the same rescue, after detaching. A thread can still have a
  single step pending and crash the editor with `0x80000004`; newer adapters clear it and resume the editor themselves at the detach.
- **If it was stopped at a breakpoint**, it can't be saved: the breakpoint exception was never answered, and the
  editor crashes with `0x80000003` a few seconds after it resumes. Save nothing; restart it.

Causes seen: killing the adapter (Task Manager, or a tool that kills a process tree), and nvim-dap's own exit hook,
which kills adapters 0.1 s into a detach. The Neovim config moves our exit handling to `ExitPre` so the detach
finishes first; don't undo that.

## Editor crashes with `0x80000003` at a breakpoint, and Neovim shows no stop

Symptom: the editor's crash reporter shows `Unhandled Exception: 0x80000003` on a line with a breakpoint, and
Neovim never stopped there. The adapter had already died while the editor ran: `%LOCALAPPDATA%\nvim-data\dap.log`
has a `"Process exit"` line for `dap-dbgeng.exe` with an exit code other than 0 or 1 (`3221226505` is
`0xC0000409`, a fail-fast). Detach-on-exit kept the editor alive, but the breakpoint bytes stayed in its code.

Once the adapter is gone, the editor can't be cleaned up: save what you need and restart it before anything runs
a line that had a breakpoint.

Cause seen (2026-12-14, fixed): a log line that wasn't UTF-8 (`ø` in a Danish audio device name) made the adapter
throw while writing a DAP message. If it happens again, run with `trace` set in the attach configuration, so the
last message before the crash is on disk.

## Editor crashes after a conditional breakpoint

Open as of 2026-12-13 ([changes.md → root cause 26](changes.md#root-cause-26)). Seen once: condition on a game-code
line, stop, step into the called function, Step Out → `EXCEPTION_ACCESS_VIOLATION` in the called function. The
minidump shows the thread resumed from the breakpoint address **+1**, which turned a 64-bit load into a 32-bit one
and cut a pointer in half. Not reproduced on a test program or on an engine line in a test editor.

Until it's found: plain breakpoints, or `if (…) { UE_DEBUG_BREAK(); }` in code. If it happens again, keep the crash
folder (`<Project>\Saved\Crashes\UECC-…`) and, if you can, turn on nvim-dap's log first
(`:lua require("dap").set_log_level("TRACE")`, written to `%LOCALAPPDATA%\nvim-data\dap.log`). Read the dump with
`tools\unreal\dump.py` ([development.md](development.md#reading-a-crash-dump)).

## Editor dies right after detaching

Seen on a test program with four threads hitting one breakpoint, not yet on the editor: a step cut short by another
thread's hit leaves a stale trap on that thread, shown later as "Paused on exception 0x80000004", and the program
dies with `0x80000003`/`0x80000004` after detach. If you hit this, remove breakpoints on lines several threads run,
and continue once before detaching.

## Stops you didn't ask for

- **"Paused on exception 0x406D1388"**: Unreal naming a thread. The fork passes it on; if you see it, the adapter is
  older than commit `9059cf1`.
- **"Paused on exception 0xC0000005" or others**: first-chance exceptions stop the editor. Many are handled by the
  engine; `F5` continues.
- **A Repl full of `Breakpoint 0 hit`**: expected with conditions and logpoints; each hit is a real stop.

## Keys

**F11 does nothing**: Windows Terminal takes it ([setup.md step 4](setup.md#4-windows-terminal-give-f11-back-to-neovim)).
Use `<leader>di` meanwhile.

**F6 opens a list of ~90 threads**: the config's pause sends a thread id to avoid that; if you see the list, the
config is older than the one with `<leader>dp`.
