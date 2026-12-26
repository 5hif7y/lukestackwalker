# Luke Stackwalker for Windows (legacy)

The original Win32 + wxWidgets sampler this fork started from, at
`2b219568fcc5739583925c357afd230e5b310080` (svn trunk@60, version 1.0.8):
sources, Visual Studio projects, the bundled Graphviz import libraries,
redistributable DLLs, the installer script and the manual.

It is kept for reference and is not built by CMake: the sampler that builds
on Windows today is `src/platform/windows/`. `wizard.vcxproj` takes
Zydis from `../../Zydis`, shared with the Linux port; the rest of the
paths are as they were. The Linux port lives in `src/` and builds with
CMake (see `docs/ARCHITECTURE.md`).
