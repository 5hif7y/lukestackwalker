# Luke Stackwalker — Arch Linux (`CMake + libnativegui`) Architecture

## Upstream Provenance (Win32 + wxWidgets Baseline)

Before the migration to a unified `CMake + libnativegui` architecture, the upstream Windows codebase was snapshotted at:

- **Repository:** `https://github.com/5hif7y/lukestackwalker`
- **Base commit (`main`):** `2b219568fcc5739583925c357afd230e5b310080` (2024-03-10, `svn://svn.code.sf.net/p/lukestackwalker/code/trunk@60`)
- **Application version:** `1.0.8` (`lukesw-version.h`)
- **Original wxWidgets version:** **wxWidgets `3.2.2.1` (`port-version: 2`)**, resolved via `vcpkg.json` and `vcpkg-configuration.json` pinned to `microsoft/vcpkg` baseline commit **`638b1588be3a265a9c7ad5b212cef72a1cad336a`**.
  - Historical versions recorded in `readme.txt`: `wxWidgets 2.8.10` (v0.9.2) → `wxWidgets 3.1.4` + `Graphviz 2.47.0` (v1.0.0) → `wxWidgets 3.2.2.1#2` via vcpkg (`2b21956`).

## Target Architecture (`CMake + libnativegui`)

1. **`liblukesw-core` (`src/core/`)** — Portable C++20 UTF-8 model:
   - `SampleData`, `ProfilerSettings` (`.lsp` v9/v10), `.lsd` v3-compatible serialization with built-in Base64, multi-thread aggregation (`ProduceDisplayData`), XDG config persistence, and Zydis x86/x86-64 disassembly.
2. **`liblukesw-linux` (`src/platform/linux/`)** — Pluggable `ISamplerBackend`:
   - **Primary backend:** `perf_event_open(2)` (`PERF_COUNT_SW_CPU_CLOCK`, `exclude_kernel = 1`, `mmap` ring buffer, `PERF_SAMPLE_REGS_USER | PERF_SAMPLE_STACK_USER`) + offline DWARF CFI unwinding via `libdwfl` (`elfutils`) + `libdebuginfod` (`https://debuginfod.archlinux.org`) + `abi::__cxa_demangle`.
   - **Secondary backend:** `ptrace` (`PTRACE_SEIZE` / `PTRACE_INTERRUPT`) + `libdwfl` for wall-clock / sleeping-thread profiling and restricted-`perf` fallback.
3. **`lukesw-profiler` (`src/cli/`)** — Standalone CLI profiler and optional out-of-process helper (communicating via POSIX `shm_open` + pipes so optional `cap_perfmon` / `cap_sys_ptrace` never need to be granted to the GUI binary).
4. **`lukesw-gui` (`src/ui/`)** — Native desktop GUI built on `third_party/libnativegui` (X11/XWayland, FreeType + HarfBuzz) and system **Graphviz** (`libgvc` + `libcgraph`).
