# Agent notes

## Installing a development build

Development builds are installed as a separate TrackMania ModLoader (TMLoader)
product, `TMFOXR-dev`, so they never overwrite the regular `TMFOXR` product
that TMLoader auto-updates from the modloader server. Do not use
`scripts/install-tmloader.ps1` for this: it writes into the `TMFOXR` product
and rewrites its description. Do not use `scripts/install.ps1` either; it
installs a `d3d9.dll` proxy beside `TmForever.exe`, which is not how this
machine runs the game.

### 1. Build

The existing `build` directory is a Ninja build configured with the x86 MSVC
toolchain (Visual Studio 2019 Build Tools, 14.29). Build from that
environment, in PowerShell:

```powershell
cmd /c '"C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul 2>nul && cmake --build build --target d3d9 2>&1'
```

The `d3d9` target produces both `build\d3d9.dll` and `build\TMFOXR.dll` (the
same binary; TMLoader loads `TMFOXR.dll`). Check that both timestamps are new.

### 2. Install

The game must not be running (`TmForever.exe` locks the DLL). Copy the build
into the dev product, keeping a backup of the DLL it replaces when it is worth
rolling back to:

```powershell
$dev = "$env:LOCALAPPDATA\TMLoader\database\TmForever\products\TMFOXR-dev\1.0.0-dev"
Copy-Item "$dev\TMFOXR.dll" "$dev\TMFOXR.dll.bak-<short description>"   # optional
Copy-Item build\TMFOXR.dll "$dev\TMFOXR.dll" -Force
Copy-Item TMFOXR.defaults.ini "$dev\TMFOXR.defaults.ini" -Force
Copy-Item build\DearImGui-LICENSE.txt "$dev\" -Force
if ((Get-FileHash build\TMFOXR.dll).Hash -eq (Get-FileHash "$dev\TMFOXR.dll").Hash) { 'INSTALLED' }
```

`openxr_loader.dll` in that folder is already the Win32 loader and does not
need to change.

Then tell the user to restart TMLoader (if open) and launch with
**TrackMania Forever OpenXR (dev)** enabled and the regular TMFOXR mod
disabled.

### If the dev product does not exist

Create `%LOCALAPPDATA%\TMLoader\database\TmForever\products\TMFOXR-dev\` with
a `description.yaml` like this:

```yaml
name: TrackMania Forever OpenXR (dev)
author: jiink
type: modification
description: Local development build of TMFOXR. Do not enable together with the regular TMFOXR mod. Settings are stored in Documents\TrackMania\TMFOXR.ini.
```

Then create the `1.0.0-dev` version folder with its own `description.yaml`:

```yaml
executable: TMFOXR.dll
priority: 1000000000
dependencies:
  - id: CoreMod
    version: ^1.0.11
changelog: Local dev build
```

and put `TMFOXR.dll`, `TMFOXR.defaults.ini`,
`DearImGui-LICENSE.txt` and the Win32 `openxr_loader.dll`
(`dlls\32-bit\openxr_loader.dll`) in it.

### Testing without a headset

`tests/simulated_openxr_runtime.cpp` (CMake target `simulated_openxr_runtime`)
is a pretend 32-bit headset with Touch controllers. `tests/simulated_headset.py`
launches a game with it, aims and clicks the controllers, and saves pictures of
what the headset would show; see its docstring.

Run it on a separate copy of the game, not the Steam install: copy the
executable and DLLs, make junctions to `GameData` and `Packs`, add `d3d9.dll`,
`openxr_loader.dll` and `TMFOXR.defaults.ini`, and set another `UserSubDir` in
the copy's `Nadeo.ini` so that the user's profile and scores are not touched.
`TMFOXR.ini` and `TMFOXR.log` are still the shared ones: back them up. Remove
the junctions with `rmdir` before deleting the copy.

### Settings and log

Both products share the same files, in the user's Documents folder (which may
be redirected; check `[Environment]::GetFolderPath('MyDocuments')`):

- `Documents\TrackMania\TMFOXR.ini`: the user's settings. The mod creates it
  from `TMFOXR.defaults.ini` only when it is missing; new keys in the defaults
  do not reach an existing file, so new settings must have sensible built-in
  defaults in code.
- `Documents\TrackMania\TMFOXR.log`: the current session's log. Read it after
  the user tests a build.
