# Installation

hdUE ships as one folder plus a Houdini package file, the way HtoA or Redshift install. You download the folder (or build it once on a machine with the Unreal Engine source), then copy it to each workstation or render node.

!!! warning "Unreal Engine licensees only"
    The package contains Unreal Engine Developer modules, which the Unreal Engine EULA calls Engine Tools. Section 6(d) allows sharing such a package only through Fab or a fork of Epic's UnrealEngine GitHub network: inside your studio, or with other Unreal Engine licensees. Never publish it as a public download.

## Downloading the package

Packages are published as releases of hdUE's fork of Epic's UnrealEngine repository: **[github.com/healkeiser/UnrealEngine/releases](https://github.com/healkeiser/UnrealEngine/releases)**. Like Epic's repository, the fork is private: you can open it once your GitHub account is linked to your Epic Games account ([Epic's instructions](https://www.unrealengine.com/en-US/ue-on-github)). Before that, the link shows GitHub's 404 page.

Download `hdUE-<version>-ue<engine>-houdini<build>-win64.zip` from the [latest release](https://github.com/healkeiser/UnrealEngine/releases/latest), then follow [Installing on a workstation](#installing-on-a-workstation). To build the package yourself instead, read on.

## Requirements

On each machine that renders:

| Requirement | Value |
| --- | --- |
| Operating system | Windows 11, x64. Windows 10: not confirmed yet, see below |
| Houdini | 22.0, the build the package was compiled against or a later 22.0 build |
| GPU | DirectX 12 with hardware ray tracing, and a current driver |
| Runtime libraries | Microsoft Visual C++ 2015-2022 x64 redistributable (Houdini installs it) |

The workstations need no Unreal Engine, Visual Studio or OpenUSD.

Unreal Engine 5.8 needs Direct3D 12 Shader Model 6.6. Windows 11 has it. Windows 10's own Direct3D 12 stops at Shader Model 6.5, so there hdUE loads the newer Direct3D 12 runtime that Unreal Engine ships (Microsoft's Agility SDK: `D3D12Core.dll`, in the package's runtime), as Unreal Engine's own programs do. hdUE is developed and tested on Windows 11: the Windows 10 path works when forced on Windows 11 (`HDUE_AGILITY_SDK=1`), but nobody has confirmed it on Windows 10 yet.

On the machine that builds the package, you need the Unreal Engine 5.8.4 source and the toolchain listed in [Building from source](../building.md).

## Building the package

Run these from the root of the hdUE checkout, after a first build as described in [Building from source](../building.md):

```powershell
.\scripts\Build-Backend.ps1 -Configuration Test # (1)!
.\scripts\Update-HoudiniRuntime.ps1 -Configuration Test -OutputConfig .local\runtime-release.json # (2)!
.\scripts\Package-Houdini.ps1 -RuntimeConfig .local\runtime-release.json -Zip -UnrealLicenseesOnly # (3)!
```

1. `Build-Backend.ps1 -Configuration Test` builds Unreal Engine in Epic's Test configuration: Shipping's optimizations, with the console variables that hdUE's `unreal:cvar:*` settings need.
2. `Update-HoudiniRuntime.ps1` stages that build into a runtime profile.
3. `Package-Houdini.ps1` writes the package. `-UnrealLicenseesOnly` confirms the distribution terms above; the script refuses to run without it.

The script also refuses to package when:

- the profile's backend is not the current Test build;
- the checkout has uncommitted changes;
- the Houdini delegate was built from another commit (run `.\scripts\Build-Houdini.ps1` first).

The result is in `out\package\`:

| File | Contents |
| --- | --- |
| `hdUE-<version>-ue<engine>-houdini<build>-win64\` | The package folder, about 1.2 GB. For example `hdUE-v0.7.0-ue5.8.4-houdini22.0.368-win64`. |
| `hdUE-<version>-ue<engine>-houdini<build>-win64.zip` | The same folder zipped, about 0.9 GB. |
| `hdUE-<version>-ue<engine>-houdini<build>-win64-symbols.zip` | Debug symbols. Keep it with the release to read crash dumps; do not ship it. |

`<version>` is the checkout's `git describe`, and `<engine>` the Unreal Engine version the runtime carries (also in the package's `runtime.json`, as `ue_version`). Workstations need no Unreal Engine of their own; the version matters for UE assets you load from your own project, which must not be saved by a newer engine. The delegate DLL's file properties (Details tab) show the same version and the Houdini build it was compiled for.

## Installing on a workstation

1. Unzip the package folder where it will stay. A shared, read-only network folder works: each user's logs and shader cache go to `%LOCALAPPDATA%\hdUE` (or the folder in `HDUE_USER_DIR`).
2. Close Houdini.
3. Double-click `Install.cmd` in the package folder.
4. Start Houdini.

`Install.cmd` writes one file, `Documents\houdini22.0\packages\hdUE.json` (or under `HOUDINI_USER_PREF_DIR` when you set it). Houdini, hython and husk all read it at startup. It sets the variables listed in [Environment variables](environment-variables.md) and adds the Solaris integration to `HOUDINI_PATH`.

If you move the folder, run `Install.cmd` again.

### Studio-wide install

Write the package file into a shared package folder instead of each user's Documents:

```powershell
.\Install.ps1 -PackagesDirectory \\server\houdini\packages
```

Point every machine's `HOUDINI_PACKAGE_DIR` at that folder.

### Choosing the runtime profile

The package's `runtime.json` names the Unreal Engine runtime it ships. To change a setting in it (for example `asset_catalog` or `materialx_library`), edit the file in the package folder: Houdini reads it again at its next start, no rebuild needed. Only a new hdUE build needs a new package.

A studio launcher can also choose another profile: set `HDUE_RUNTIME_CONFIG` to its path before Houdini or husk starts. A value set this way wins over the package's own `runtime.json`; without it, the package's file is used. Relative paths inside a profile resolve against the profile's folder ([building](../building.md#runtime-profile) lists its keys). Packages installed before this option existed always use their own file: run `Install.ps1` again.

## Checking that it works

1. In a Solaris Scene Viewer, open the renderer menu. **Unreal Engine** is listed.
2. Pick it. The first time in a session, Unreal Engine starts inside Houdini; the viewport shows the scene a few seconds later.
3. In a terminal, run:

    ```powershell
    husk --renderer "Unreal Engine" -o check.exr "$env:HDUE\samples\cornell\cornell.usda"
    ```

    husk writes `check.exr`, the Cornell box at 512 x 512.

Then follow [Your first render](first-render.md).

## Uninstalling

1. Run `Uninstall.cmd` in the package folder. It deletes `hdUE.json` and nothing else.
2. Delete the package folder.

For a studio install, pass the same folder: `.\Uninstall.ps1 -PackagesDirectory \\server\houdini\packages`.

## Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| **Unreal Engine** is missing from the renderer menu. | Houdini did not load `hdUE.json`: it is missing, or this Houdini is older than the build the package was compiled for. | Run `Install.cmd` again and restart Houdini. Check that your Houdini build is at least the one in the package name. |
| `Incomplete hdUE package: ... is missing.` when you run `Install.cmd`. | The folder was partly copied or unzipped. | Unzip the whole package again. |
| `hdUE warning: hdUE was built against Houdini 22.0.<build> but runs in Houdini 22.0.<other build>` | SideFX guarantees binary compatibility only within one Houdini build. | Nothing to do if renders work. If rendering crashes or misbehaves, build a package for this Houdini build. |
| `Unreal Engine 5.8 needs Direct3D 12 Shader Model 6.6, which this system does not offer` | Windows's Direct3D 12 stops at Shader Model 6.5 (Windows 10, see [Requirements](#requirements)) and the Direct3D 12 runtime Unreal Engine ships could not be loaded, or the GPU driver is too old. The end of the message says which step failed. hdUE does not start Unreal Engine then, because Unreal Engine would close Houdini. | Install Windows 10's latest updates and a current GPU driver, or use Windows 11. If it still fails, report the full message. |
| The viewport stays empty after you pick Unreal Engine. | Unreal Engine failed to start. | Open **Unreal > Open Unreal Engine Logs** and read the newest log. |
