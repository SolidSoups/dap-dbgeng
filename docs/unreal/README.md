# Debugging the Unreal editor from Neovim with this fork

This branch (`unreal-fixes` on `github.com/SolidSoups/dap-dbgeng`) is a patched copy of
[svnscha/dap-dbgeng](https://github.com/svnscha/dap-dbgeng) v0.3.0. It lets Neovim's nvim-dap attach to a running
Unreal editor through Windows' own debugger engine (`dbgeng.dll`, the engine behind WinDbg). You get breakpoints,
conditions, hit counts, logpoints, hover, watches and readable Unreal types, and the adapter stays under 0.25 GB.

These pages are written for whoever picks this up next, probably us at another machine.

| Page | Read it when |
|---|---|
| [setup.md](setup.md) | Setting up a new machine: build, Neovim, Windows Terminal, first attach |
| [using.md](using.md) | Day to day: keys, panels, breakpoints, habits that keep the editor alive |
| [troubleshooting.md](troubleshooting.md) | Something broke: frozen editor, unverified breakpoint, build errors, crashes |
| [changes.md](changes.md) | What this fork changes from upstream and why, root causes, measurements |
| [development.md](development.md) | Changing the adapter: code map, test scripts, how to test without losing an editor |

## Why this exists

We tried LLDB first (`lldb-dap`). It opened every one of the editor's 1,000+ PDBs on attach and used 12–27 GB.
dbgeng loads a module's symbols only when something needs that module: a stack frame, a breakpoint, a name. That
is the whole reason for this route.

Upstream dap-dbgeng worked for small programs but not for the editor: a breakpoint set after attaching hung the
adapter for minutes and reached 9.7 GB, hover was always empty, values ignored natvis, and closing the client killed
the editor. The fork fixes those and more; [changes.md](changes.md) lists each.

## The pieces

| Piece | Where |
|---|---|
| Adapter (this repo) | `build\windows-x64-release\src\dap-dbgeng.exe`, built by `build.cmd` |
| Debugger engine | `C:\Windows\System32\dbgeng.dll` (ships with Windows; the attach passes its path) |
| Neovim config | `github.com/SolidSoups/windows-nvim`: `lua/plugins/dap.lua` (adapter, keys, panels) and `lua/config/unreal.lua` (`:UnrealAttach`, build commands, editor launch) |
| Unreal → Neovim file opening | `NeovimSourceCodeAccess` editor plugin, source in the Neovim config under `unreal/` |
| Test scripts | `tools/unreal/` in this repo |
| Working notes: every measurement, root cause and dead end, in more detail than these pages | `notes/unreal-neovim/` in the Neovim config (start with its `CLAUDE.md`) |

## Status (2026-12-13)

Works and was stress-tested on a DarkSwarm DebugGame editor (UE 5.8, launcher build): 52/52 stress checks, attach
and detach in seconds, safe exits from Neovim.

One open crash: an editor died during a Step Out after a conditional breakpoint in game code. The evidence says a
breakpoint resumed one byte late; it has not been reproduced yet. Details and next steps:
[troubleshooting.md](troubleshooting.md#editor-crashes-after-a-conditional-breakpoint) and
[changes.md](changes.md#root-cause-26). Until it's found, prefer plain breakpoints in hot game code.
