# Using it

The keys and commands come from the Neovim config (`lua/plugins/dap.lua`, `lua/config/unreal.lua`).

## What you have

- **Attach and detach** to a running editor in a few seconds. The editor's memory is untouched. The adapter stays
  under 0.25 GB in normal use and is capped at 5 GB (it aborts its own symbol search at 4 GB).
- **Breakpoints** in engine and game source, with **conditions**, **hit counts** and **logpoints** that print values
  without stopping.
- **Readable Unreal types** wherever values show: `FString` as `"Engine"`, `TArray` as `Num=1, Max=4` with its
  elements as children, plus `[Raw View]` for the real fields. This comes from the engine's own `Unreal.natvis`,
  which the adapter loads by itself.
- **Hover** over a name for its value. Hover only evaluates C++, so hovering `g` or `bc` can't run a debugger
  command.
- **Watches**, **locals**, **threads and call stacks**, and a **Debug Console** (Repl) for raw debugger commands.
- **Safe exits**: closing Neovim, `:UnrealDetach`, or Neovim crashing all leave the editor running, even when it's
  stopped at a breakpoint.

## Keys

| Key | Fallback | Does |
|---|---|---|
| `F5` | `<leader>dc` | Continue; with no session, attach to the running editor (`:UnrealAttach`) |
| `Shift+F5` | `<leader>dd` | Detach, editor keeps running |
| `F6` | `<leader>dp` | Pause the editor |
| `F9` | `<leader>db` | Toggle breakpoint |
| `Shift+F9` | `<leader>dB` | Conditional breakpoint (prompts for a C++ condition) |
| | `<leader>dH` | Hit-count breakpoint (prompts: `20`, `>= 20`, `% 10`, …) |
| | `<leader>dl` | Logpoint (prompts for a message; `{expr}` prints a value) |
| `F10` | `<leader>dn` | Step over |
| `F11` | `<leader>di` | Step into (needs the Windows Terminal change in [setup.md](setup.md#4-windows-terminal-give-f11-back-to-neovim)) |
| `Shift+F11` | `<leader>do` | Step out |
| | `<leader>dh` | Value under the cursor in a float |
| | `<leader>dw` | Add the word under the cursor to Watches |
| | `<leader>dv` | Show or hide the debug panels |

Inside the panels (dap-view): `]v` / `[v` switch panels, `g?` lists the keys.

| Panel | Keys |
|---|---|
| Scopes | `<CR>` expand, `s` set value |
| Watches | `i` / `a` add, `e` edit, `d` delete, `c` copy value, `s` set value, `<CR>` expand |
| Breakpoints | `<CR>` jump, `d` delete, `i` toggle, `s` set condition, `m` set log message |
| Threads | `<CR>` jump to frame, `f` filter, `t` show or hide library frames |
| Repl | debugger commands (`ld UnrealEditor_Engine`, `k`, `lm`, …) |

Commands: `:UnrealAttach`, `:UnrealDetach`, `:UnrealBuildDebug` (build, launch, and attach from the editor's first
moment so startup code can be debugged), and the `<leader>u` menu's Attach Debugger.

## Breakpoints

Set them before or after attaching; both work. A filled `●` is verified. A hollow `○` means the adapter couldn't
place it; hover it in the Breakpoints panel for the reason:

- "No loaded module matches this file's folders": the module isn't loaded yet (a plugin that loads later). Toggle
  the breakpoint again once it has loaded.
- "Hit condition … is not valid": use `N`, `== N`, `>= N`, `> N`, `< N`, `<= N` or `% N`.

The adapter places a breakpoint by guessing its module from the file's folders: `Runtime/Slate/...` →
`UnrealEditor_Slate`, `Source/DarkSwarm/...` → `UnrealEditor_DarkSwarm` (DebugGame suffixes like `_Win64_DebugGame`
are handled). A file in a folder that doesn't match its module's name won't verify; see
[troubleshooting.md](troubleshooting.md#breakpoint-stays-hollow).

**Hit counts** follow Visual Studio's rules. `20` (or `== 20`) stops on the 20th hit only. `>= 20` stops on every
hit from the 20th on. `% 10` stops on every 10th. With a condition too, only hits where the condition is true count.
The count restarts when you set the breakpoint again or attach again. Each pause or breakpoint
edit while it counts can make it stop up to one hit early.

**Logpoints** print to the Repl panel and keep running: `Tick {TickType}` prints `Tick PlatformAndInput (0x2)`. Use
`{{` and `}}` for literal braces. Combine one with a hit count (`% 10`) to sample a hot line. Write `{this->Member}`, not
`{Member}`: the short form costs about 1 s per hit in the editor.

### Calling functions in logpoints

Logpoints can call functions. Conditions, watches and hover can't: they only read memory.

| Write | Example |
|---|---|
| a method on an object or pointer | `{Request.Target.GetKind()}`, `{Enemy->GetHealth()}` |
| a chain | `{First->Next()->Count()}` |
| a free or static function | `{Twice(4)}`, `{UMyLibrary::Static(Count)}` |
| `!` in front, or one comparison with a plain value | `{!Box.IsEmpty()}`, `{Target.GetKind() != EKind::None}` |

**A call runs the real code in the editor, at every hit, with everything it does**: a function that spawns, logs, locks
or changes a value does so each time the line is reached. Call only functions that just look something up.

**Unreal's small helpers work although they are inlined** (2026-12-16). The adapter reads the fields the engine's code would read; nothing runs:

| On | Works |
|---|---|
| `TArray` | `Num()`, `IsEmpty()`, `IsValidIndex(3)` |
| `TMap`, `TSet` | `Num()`, `IsEmpty()` |
| `FString` | `Len()`, `IsEmpty()` |
| An object pointer | `IsValid(Ptr)`, `!IsValid(Ptr)` |
| `TWeakObjectPtr` | `IsValid()`, `Get()`, `Weak.Get()->GetX()` |
| `TObjectPtr` | `Get()`; use it to go further: `{this->PersistentLevel.Get()->Actors.Num()}` (`->` straight on it fails) |

`IsValid(Ptr)` on a pointer whose object is gone says `there is no valid object there`. A class with its own `IsValid()` or `IsEmpty()` is
not covered.

What is refused, with `<error: reason>` in the log line:

- **Inlined functions:** `IsValid is inlined here, no copy to call`. Unreal inlines small functions in DebugGame too, so your own
  short getters are often gone. Read the fields instead. Unreal's common ones work anyway, see below.
- More than one function that fits, a wrong argument count, unknown names.
- Functions that return a struct or string by value (`GetName()`, `GetActorLocation()`).
- A null or unreadable object, or a variable the compiler has dropped at that line.
- Modules whose PDB isn't from the same build as the loaded DLL.

Cost in an editor: about 2 ms per call at each hit, on top of 2-3 ms for the hit itself (a field: 0.3 ms).

Limits: all calls of one log line together get 5 seconds. A call that takes longer is left running and the line says so. A call that
crashes is caught, and that logpoint doesn't call it again until you edit it. Other threads run on when a call takes over 0.1 s; breakpoint hits
they pass in that time are counted in a console line.

**Conditions** read memory only. They can't call functions; a condition with a call stops every time.

## Hover and watches

They take C++ expressions in the stopped frame: locals, `this->SlateWindows`, member chains, casts. Function calls
(`Actor->GetName()`) are untested; read fields or expand the value instead. A global from a module whose symbols
aren't loaded needs the module name: `UnrealEditor_Core!GEngineIni`, `UnrealEditor_Engine!GWorld`.

Watches never run debugger commands; a typo in a watch only shows an error. Debugger commands go in the Repl.

## Pause

`F6` stops the editor on a thread Windows injects for the break, which has no source. Open the Threads panel and
pick the game thread (its stack runs through `FEngineLoop::Tick`), then step or inspect from there.

## Habits that keep the editor alive

1. **Every hit of any breakpoint is a real stop**, conditions, hit counts and logpoints included: the adapter stops
   the editor, checks, and resumes. On a once-per-frame line in a background editor that came to about 6 hits per
   second. Prefer lines that run a few times, sample hot lines with `% N`, and remove them when done.
2. **Prefer plain breakpoints in hot game code for now.** A crash after a conditional breakpoint is still open
   ([troubleshooting.md](troubleshooting.md#editor-crashes-after-a-conditional-breakpoint)). For a condition that
   matters, put it in code: `if (…) { UE_DEBUG_BREAK(); }`.
3. **Detach instead of closing the editor from the debugger.** `Shift+F5` or quitting Neovim leaves it running.
   Never end `dap-dbgeng.exe` from Task Manager while the editor is stopped at a breakpoint: the editor crashes later
   when it resumes, and nothing can save it. A frozen editor that was paused (not at a breakpoint) can be rescued
   ([troubleshooting.md](troubleshooting.md#editor-frozen-after-the-adapter-died)).
4. **One editor at a time.** `:UnrealAttach` attaches to the first editor it finds.
5. **Breakpoints in headers** land in one module only. If a template or inline function in a header doesn't stop,
   set the breakpoint in the `.cpp` that calls it.
6. **Debug startup code with `:UnrealBuildDebug`** instead of attaching after the editor is up.
7. **Expect the first stop in a module to take a moment** while its symbols load. Later stops in the same module
   are instant (about 0.01 s of adapter work per stop).
