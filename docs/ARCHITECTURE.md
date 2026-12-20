# Luke Stackwalker — Arch Linux (`CMake + libnativegui`) Architecture

## Upstream Provenance (Win32 + wxWidgets Baseline)

Before the migration to a unified `CMake + libnativegui` architecture, the upstream Windows codebase was snapshotted at:

- **Repository:** `https://github.com/5hif7y/lukestackwalker`
- **Base commit (`main`):** `2b219568fcc5739583925c357afd230e5b310080` (2024-03-10, `svn://svn.code.sf.net/p/lukestackwalker/code/trunk@60`)
- **Application version:** `1.0.8` (`legacy/win32/lukesw-version.h`)
- **Original wxWidgets version:** **wxWidgets `3.2.2.1` (`port-version: 2`)**, resolved via `vcpkg.json` and `vcpkg-configuration.json` pinned to `microsoft/vcpkg` baseline commit **`638b1588be3a265a9c7ad5b212cef72a1cad336a`**.
  - Historical versions recorded in `legacy/win32/readme.txt`: `wxWidgets 2.8.10` (v0.9.2) → `wxWidgets 3.1.4` + `Graphviz 2.47.0` (v1.0.0) → `wxWidgets 3.2.2.1#2` via vcpkg (`2b21956`).

The Win32 sources, projects and binaries now live in `legacy/win32/` (see its README), outside the CMake build.

## Target Architecture (`CMake + libnativegui`)

1. **`liblukesw-core` (`src/core/`)** — Portable C++20 UTF-8 model:
   - `SampleData`, `ProfilerSettings` (`.lsp` v11: stack copy bytes; v9/v10 still load), `.lsd` v5 serialization (functions keyed by module and name, inclusive counts; v1–v4 still load) with built-in Base64, multi-thread aggregation (`ProduceDisplayData`), XDG config persistence, and Zydis x86/x86-64 disassembly.
2. **`liblukesw-linux` (`src/platform/linux/`)** — Pluggable `ISamplerBackend`:
   - **Primary backend:** `perf_event_open(2)` (`PERF_COUNT_SW_CPU_CLOCK`, `exclude_kernel = 1`, `mmap` ring buffer, `PERF_SAMPLE_REGS_USER | PERF_SAMPLE_STACK_USER`) + offline DWARF CFI unwinding via `libdwfl` (`elfutils`) + `libdebuginfod` (`https://debuginfod.archlinux.org`) + `abi::__cxa_demangle`.
   - **Secondary backend:** `ptrace` (`PTRACE_SEIZE` / `PTRACE_INTERRUPT`) + `libdwfl` for wall-clock / sleeping-thread profiling and restricted-`perf` fallback. Threads are traced from their first instruction (`PTRACE_O_TRACECLONE`); a program stopped by job control stays stopped (`PTRACE_LISTEN`); a main thread that exits first (zombie leader) is read through a running thread.
   - Both follow threads as they are created and end (perf: `PERF_RECORD_FORK` / `PERF_RECORD_EXIT`, hung-up rings released), and unwind x86-64 and i386 programs alike: the word size comes from the program's ELF header (`e_machine`), the registers go to `libdwfl` in the DWARF numbering of that ABI (`UnwindRegs`).
3. **`lukesw-profiler` (`src/cli/`)** — Standalone CLI profiler (`-in`, `-out`, `-pid`, `--exe`, `--args`, `--time`, `--freq`, `--backend perf|ptrace`, `--stack-bytes`, `--folded`). Unknown arguments are refused; Ctrl+C stops sampling and saves.
4. **`lukesw-gui` (`src/ui/`)** — Native desktop GUI built on `third_party/libnativegui` (X11/XWayland, FreeType + HarfBuzz) and system **Graphviz** (`libgvc` + `libcgraph`).

## Building & Running on Arch Linux

```bash
# Dependencies
sudo pacman -S --needed cmake ninja pkgconf elfutils graphviz libx11 libxext freetype2 harfbuzz

# Configure, build, and run automated tests (perf_event_open + ptrace + core I/O)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure

# CLI profiling
./build/lukesw-profiler --exe /path/to/binary --time 5 --backend perf -out profile.lsd
./build/lukesw-profiler --exe /path/to/binary --time 5 --backend ptrace -out profile_ptrace.lsd

# GUI (also supports opening .lsd / .lsp from the command line)
./build/lukesw-gui profile.lsd
```

Packaging recipes for Arch Linux live in `packaging/arch/` (`PKGBUILD`, `lukestackwalker.desktop`, `lukestackwalker.install`).
