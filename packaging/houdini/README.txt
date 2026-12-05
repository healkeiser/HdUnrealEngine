hdUE for Houdini 22.0 (Windows)
===============================

Unreal Engine 5.8 Hydra render delegate for Solaris, husk and the USD Render ROP.

Install
  1. Put this folder where it will stay. It may be shared and read-only:
     UE writes its logs and caches per user, under
     %LOCALAPPDATA%\hdUE. The texture caches there can
     take tens of GB: see "Caches" in the Houdini viewport guide.
  2. Double-click Install.cmd (or run Install.ps1). It writes
     Documents\houdini22.0\packages\hdUE.json pointing at this folder.
  3. Restart Houdini. Pick "Unreal Engine" in the Solaris viewport
     renderer menu, or as the renderer of a USD Render ROP / husk:
       husk --renderer "Unreal Engine" -o out.exr scene.usd

Uninstall
  Run Uninstall.cmd, then delete this folder.

Requirements
  - Houdini 22.0 (USD 26.05), Windows 11 x64. Windows 10 is not confirmed yet.
  - A DirectX 12 GPU with hardware ray tracing.
  - Microsoft Visual C++ 2015-2022 x64 redistributable (installed with Houdini).

License
  hdUE itself is MIT (LICENSE). The runtime folder holds Unreal Engine code and
  content under LICENSE-PACKAGE.txt: use it only to run hdUE; do not extract or
  reuse it. Third-party licenses: licenses\ and THIRD_PARTY_NOTICES.md.
  This package contains Unreal Engine Developer modules: share it only with
  Unreal Engine licensees (Unreal Engine EULA, section 6(d)).

Options
  Install.ps1 -PackagesDirectory <dir>   write hdUE.json somewhere else
                                         (for example a studio HOUDINI_PACKAGE_DIR).
