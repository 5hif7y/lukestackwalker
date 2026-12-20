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
sys.exit(1 if failed else 0)
PY
