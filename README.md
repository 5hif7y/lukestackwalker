# Luke Stackwalker

A sampling profiler for C and C++ programs on Linux and Windows, ported from Luke Stackwalker. It
samples the stacks of every thread of a program, names them from DWARF or its `.pdb`, and shows the functions, their
callers and callees as a graph, their source lines and their disassembly.

- CPU time, or wall-clock time with sleeping threads included: `perf_event_open` and `ptrace` on
  Linux, `SuspendThread` and `dbghelp` on Windows.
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

### Windows

With Visual Studio (C++ tools and CMake), from this directory; it needs no other library:

```bat
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
build\Release\lukesw-profiler.exe --exe C:\path\program.exe --time 5 --backend cpu -out run.lsd --folded run.folded
```

The x64 build profiles 64-bit and 32-bit programs, started by it or running (`-pid`), without
administrator rights for those of the same user. It finds a `.pdb` where the program says it was
built and beside the program; `--symbols DIR` adds places. It asks no symbol server unless
`LUKESW_SYMBOL_SERVER` names one. To test it on a 32-bit program too, build with `-A Win32` in
another directory and configure with `-DLUKESW_TEST_TARGET32=...\test_sampler_target_win.exe`.

The GUI is not built on Windows yet: `lukesw-gui` on Linux opens the `.lsd` files saved there.

## Use

```bash
./build/lukesw-profiler --exe /path/to/program --time 5 --backend perf -out run.lsd --folded run.folded
./build/lukesw-gui run.lsd   # or a .lsp; File > Load Profile Data... from the window
```

Ctrl+C stops sampling and saves what was sampled. `docs/ARCHITECTURE.md` describes the layers,
the backends and the file formats. The original Windows profiler and its GUI are kept in `legacy/win32/`.
