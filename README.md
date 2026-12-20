# Luke Stackwalker for Linux

A sampling profiler for C and C++ programs on Linux, ported from Luke Stackwalker. It samples
the stacks of every thread of a program, names them from DWARF, and shows the functions, their
callers and callees as a graph, their source lines and their disassembly.

- Two backends: `perf_event_open` for CPU time, and `ptrace` for wall-clock time, sleeping
  threads included.
- A GUI (`lukesw-gui`) and a command line (`lukesw-profiler`) that reads and writes the same
  `.lsp` settings and `.lsd` results, and exports folded stacks for flame graphs.

## Build

On Arch Linux:

```bash
sudo pacman -S --needed cmake ninja pkgconf elfutils graphviz libx11 libxext freetype2 harfbuzz
git submodule update --init
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The sampler tests need `perf_event_open` and `ptrace`; where the system forbids them
(`/proc/sys/kernel/perf_event_paranoid`, `yama/ptrace_scope`), they report it and are skipped.
`packaging/arch/PKGBUILD` builds the package.

### 32 bits

On a 64-bit system it profiles 32-bit (i386) programs too: it reads the word size of the
program and unwinds and disassembles it as such. The tests sample an i386 target when the
compiler builds one with `-m32` (no 32-bit libraries needed).

It also builds for a 32-bit system (Arch Linux 32 and the like, `i686` in the PKGBUILD).
`tests/check_i386.sh build` compiles every source for i386 from a 64-bit system and, with clang,
lists what loses bits only there (`-Wshorten-64-to-32`); running it on a 32-bit one is not tested
yet.

## Use

```bash
./build/lukesw-profiler --exe /path/to/program --time 5 --backend perf -out run.lsd --folded run.folded
./build/lukesw-gui run.lsd   # or a .lsp; File > Load Profile Data... from the window
```

Ctrl+C stops sampling and saves what was sampled. `docs/ARCHITECTURE.md` describes the layers,
the backends and the file formats. The original Windows sampler is kept in `legacy/win32/`.
