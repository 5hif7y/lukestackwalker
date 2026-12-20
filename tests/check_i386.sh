#!/bin/bash
# Compiles every source of a configured build for i386 (-m32 -fsyntax-only), from
# its compile_commands.json: what a 32-bit system would build, checked from a
# 64-bit one without its 32-bit libraries. Running there is not tested by this.
#
#   tests/check_i386.sh build
#
# Without lib32-glibc the header gnu/stubs-32.h is missing; an empty one stands
# in (it only lists the functions glibc leaves unimplemented).
set -euo pipefail
BUILD=${1:?usage: tests/check_i386.sh <build directory>}
FAKE=$(mktemp -d)
trap 'rm -rf "$FAKE"' EXIT
mkdir -p "$FAKE/gnu"
[ -e /usr/include/gnu/stubs-32.h ] || : > "$FAKE/gnu/stubs-32.h"
python3 - "$BUILD/compile_commands.json" "$FAKE" <<'PY'
import json, shlex, subprocess, sys
commands = json.load(open(sys.argv[1]))
fake = sys.argv[2]
failed = 0
for c in commands:
    args, skip = [], False
    for a in shlex.split(c["command"]):
        if skip:
            skip = False
        elif a == "-o":
            skip = True
        elif a != "-c":
            args.append(a)
    args[1:1] = ["-m32", "-fsyntax-only", "-I" + fake]
    r = subprocess.run(args, cwd=c["directory"], capture_output=True, text=True)
    if r.returncode != 0:
        failed += 1
        print("FAIL", c["file"])
        print("\n".join([l for l in r.stderr.splitlines() if "error" in l][:6]))
print(f"{len(commands)} sources, {failed} do not compile for i386")
# With clang: what loses bits only on i386, where size_t is 32 bits wide
# (-Wshorten-64-to-32 there and not on x86-64, by file and line).
import shutil, re
if shutil.which("clang++") and not failed:
    def shortened(arch):
        found = set()
        for c in commands:
            if "/third_party/" in c["file"] or "/Zydis/" in c["file"]: continue
            args, skip = [], False
            for a in shlex.split(c["command"]):
                if skip: skip = False
                elif a == "-o": skip = True
                elif a != "-c": args.append(a)
            args[0] = "clang++" if c["file"].endswith(".cpp") else "clang"
            args[1:1] = [arch, "-fsyntax-only", "-I" + fake, "-Wno-everything", "-Wshorten-64-to-32"]
            r = subprocess.run(args, cwd=c["directory"], capture_output=True, text=True)
            for l in r.stderr.splitlines():
                m = re.match(r"(\S+?):(\d+):\d+: warning: (.*)", l)
                if m: found.add((m.group(1), int(m.group(2)), m.group(3)))
        return found
    wide = {(f, l) for f, l, _ in shortened("-m64")}
    narrow = sorted(w for w in shortened("-m32") if (w[0], w[1]) not in wide)
    for f, l, w in narrow: print(f"{f}:{l}: {w}")
    print(f"{len(narrow)} truncations of 64 bits only on i386")
    failed += len(narrow)
sys.exit(1 if failed else 0)
PY
