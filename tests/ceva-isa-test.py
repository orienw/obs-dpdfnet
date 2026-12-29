# SPDX-License-Identifier: GPL-2.0-or-later
"""Check optional x64 instructions even on runners that cannot execute them."""

from pathlib import Path
import re
import subprocess
import sys


def disassemble(path):
    return subprocess.check_output([sys.argv[1], "-d", "-w", path], text=True)


library = Path(sys.argv[2])
code = disassemble(library)
if not re.search(r"^\s*[0-9a-f]+:\s+c4\s+.*\bvpdpbusd\b", code, re.M):
    sys.exit(f"{library} is missing the AVX-VNNI dot product")
if not re.search(r"\bvscalefps\b", code):
    sys.exit(f"{library} is missing the AVX-512F gates")
if not re.search(r"^\s*[0-9a-f]+:\s+62\s+.*\bvpdpbusd\b.*zmm", code, re.M):
    sys.exit(f"{library} is missing the AVX-512 VNNI dot product")

# The 0x62 EVEX prefix is only allowed in the separately dispatched kernels.
# Check objects so the test also works on a stripped Windows DLL.
objects = library.parent / "CMakeFiles"
suffix = ".obj" if library.suffix == ".dll" else ".o"
for target in ("ceva2", "ceva8", "dpdfnet-ceva"):
    files = list((objects / f"{target}.dir").rglob(f"*.c{suffix}"))
    if not files:
        sys.exit(f"No objects found for {target}")
    for path in files:
        if re.search(r"^\s*[0-9a-f]+:\s+62\s", disassemble(path), re.M):
            sys.exit(f"Unexpected EVEX instruction in {path}")

gates = objects / "ceva-avx512.dir" / f"gates-avx512.c{suffix}"
if re.search(r"\bvpdpbusd\b", disassemble(gates)):
    sys.exit("The AVX-512F gates require VNNI")
