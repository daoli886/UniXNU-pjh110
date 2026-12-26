#!/usr/bin/env python3
"""Compile the MT6896 native UFS 3.1 IOKit driver into build/sheng-ufs/libShengUfs.a."""
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE") or Path(__file__).resolve().parents[1])
SOURCE = DEVICE / "soc/mt6896/drivers/MtkUfs/NativeUfs.cpp"
RECIPE = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
OUT = ROOT / "build/sheng-ufs"

if not SOURCE.is_file():
    raise SystemExit(f"MT6896 UFS source missing: {SOURCE}")
if not RECIPE.is_file():
    raise SystemExit(f"XNU compile record missing: {RECIPE}")

record = json.loads(RECIPE.read_text(encoding="utf-8").strip().rstrip(","))
OUT.mkdir(parents=True, exist_ok=True)
destination = OUT / "NativeUfs.o"

arguments = record["arguments"]
command = []
i = 0
while i < len(arguments):
    val = arguments[i]
    if val == record["file"]:
        command.append(str(SOURCE))
    elif val == "-o":
        command.extend(["-o", str(destination)])
        i += 1
    elif val == "-Xclang" and i + 1 < len(arguments) and arguments[i + 1].startswith("-W"):
        i += 1
    elif not val.startswith("-W"):
        command.append(val)
    i += 1

command.extend([
    "-Wall", "-Wextra", "-Werror",
    "-Wno-unused-parameter",
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion",
    "-Wno-unnecessary-virtual-specifier",
    "-mgeneral-regs-only",
    "-I", str(ROOT / ".cache/xnu-work/osfmk"),
    "-I", str(ROOT / "build/storage-abi/include"),
])

(OUT / "compile-command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
res = subprocess.run(command, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
(OUT / "compile.log").write_text(res.stdout, encoding="utf-8")
if res.returncode != 0:
    print(res.stdout[-4000:], file=sys.stderr)
    raise SystemExit(f"MtkUfs compile failed (rc={res.returncode})")

archive = OUT / "libShengUfs.a"
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(archive), str(destination)], check=True)
print(f"MtkUfs: built {archive} ({archive.stat().st_size} bytes)")
