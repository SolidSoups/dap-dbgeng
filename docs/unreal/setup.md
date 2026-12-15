# Setting up a new machine

About 30 minutes, most of it the first build and Visual Studio downloads. Do the steps in order.

## 1. What the machine needs

| Need | Why | Check |
|---|---|---|
| Windows 10/11 x64 | dbgeng is Windows-only | |
| Visual Studio 2022 or newer, workload **Desktop development with C++** | compiler; the workload also brings CMake, Ninja and vcpkg | Visual Studio Installer → Modify → the workload is ticked, and under Individual components "vcpkg package manager" is ticked |
| Git | clone this repo; vcpkg also uses it | `git --version` |
| Internet access to `github.com` | the first build downloads fmt, spdlog, nlohmann-json and gtest through vcpkg | behind a proxy, set `HTTPS_PROXY` before building |
| Neovim 0.11 or newer (we use 0.12.5) | nvim-dap and dap-view | `nvim --version` |
| Unreal editor with debug symbols | without engine PDBs, engine frames show no source or locals | Launcher → Library → engine version → Options → **Editor symbols for debugging** ticked. Your game's PDBs come from your own build |
| Python 3 (optional) | only for the test scripts in `tools/unreal` | `python --version` |

## 2. Clone and build the adapter

Put it at `%USERPROFILE%\src\dap-dbgeng`. The Neovim config looks there (step 3), and a short path keeps vcpkg
under Windows' 260-character path limit.

```powershell
git clone -b unreal-fixes https://github.com/SolidSoups/dap-dbgeng.git $env:USERPROFILE\src\dap-dbgeng
```

```powershell
& $env:USERPROFILE\src\dap-dbgeng\build.cmd
```

`build.cmd` finds the newest Visual Studio with the C++ tools by itself (through `vswhere`), uses that install's
vcpkg, CMake and Ninja, and builds the static release preset. The first build takes several minutes because vcpkg
compiles the four libraries; later builds take seconds. It ends with:

```
Built: C:\Users\<you>\src\dap-dbgeng\build\windows-x64-release\src\dap-dbgeng.exe
```

The exe links everything statically. It needs only `KERNEL32.dll`, `OLEAUT32.dll` and `dbgeng.dll` from Windows, so
you can also copy it to another machine instead of building there. Copy `msdia140.dll` from the same folder with it and keep
the two side by side: function calls in logpoints need it. Without it everything else works, and a call prints an error.
The build takes that DLL from Visual Studio's "DIA SDK" folder, which comes with the C++ workload; nothing is registered.

Build errors: [troubleshooting.md → Build](troubleshooting.md#build).

## 3. Neovim config

```powershell
git clone https://github.com/SolidSoups/windows-nvim.git $env:LOCALAPPDATA\nvim
```

Start `nvim` once and let lazy.nvim install the plugins (nvim-dap and nvim-dap-view among them).

**Adapter path.** `lua/plugins/dap.lua` finds the adapter at
`~/src/dap-dbgeng/build/windows-x64-release/src/dap-dbgeng.exe` (`dap.adapters.dbgeng`). `~` is your user
folder, so it works under any user name as long as you cloned to the place in step 2. Cloned somewhere else?
Change that `command` line.

Nothing else in the config is machine-specific for debugging. `dbgengPath` points at `C:/Windows/System32`, which is
the same everywhere.

## 4. Windows Terminal: give F11 back to Neovim

Windows Terminal uses F11 for fullscreen and never passes it to Neovim, so Step Into on F11 does nothing. Open
Terminal's settings file (Settings → Open JSON file, bottom left) and add this to the `"keybindings"` array (older
files call it `"actions"`; put it in whichever exists):

```json
{ "id": null, "keys": "f11" }
```

`"id": null` unbinds the key. `Alt+Enter` still toggles fullscreen. Save; Terminal reloads it at once.

Other debug keys are safe in Windows Terminal: F5, F6, F9, F10, Shift+F5, Shift+F9 and Shift+F11 pass through. If
you use a different terminal, check that it passes all of them to Neovim. `<leader>d…` fallbacks exist for every
key ([using.md](using.md#keys)).

## 5. The Unreal project

Open Neovim **inside the project folder** (the one with the `.uproject`). `lua/config/unreal.lua` finds the project
from the current folder; without that, `:UnrealAttach` and the build commands don't know what to work on.

Optional, for opening files from the editor in Neovim (Go to Definition on Blueprint nodes, compile errors):

1. `:UnrealInstallNvimPlugin` once per project. It copies the `NeovimSourceCodeAccess` plugin into
   `Plugins/` and hides it from the project's git (`.git/info/exclude`).
2. Rebuild the editor target.
3. In the editor: Editor Preferences → Source Code → Source Code Editor → **Neovim**.

**Engine location.** `unreal.lua` finds the engine from the `.uproject`'s `EngineAssociation` through the
launcher's `C:\ProgramData\Epic\UnrealEngineLauncher\LauncherInstalled.dat`. That only covers launcher installs.
A source-built engine has a GUID there and is listed in the registry under
`HKCU\Software\Epic Games\Unreal Engine\Builds` instead, so the build and launch commands won't find it. Attaching
still works (it finds editors by process name). See
[troubleshooting.md](troubleshooting.md#source-built-engine-not-found).

## 6. First attach: check that it all works

1. Start the editor however you like (Launcher, Rider, `:UnrealEditor DebugGame`).
2. In Neovim in the project, press `F5`. With no session running that attaches to the editor (`:UnrealAttach`).
   Expect a few seconds; the first attach to a freshly started editor took 17 s while the symbol cache warmed up.
   The editor keeps running.
3. Open an engine file that runs every frame, for example
   `Engine/Source/Runtime/Slate/Private/Framework/Application/SlateApplication.cpp`, go to the first line in
   `FSlateApplication::Tick` that has code, and press `F9`. The sign should be a filled `●` (verified) and the
   editor should stop at once.
4. Hover `TickType` (`<leader>dh`): it should read `PlatformAndInput (0x2)`. The Scopes panel should list locals
   with Unreal types readable (`FString` as text, `TArray` as `Num=…`).
5. `F9` again to remove it, `F5` to continue, `Shift+F5` to detach. The editor keeps running.

If all five work, the setup is done. If not: [troubleshooting.md](troubleshooting.md).
