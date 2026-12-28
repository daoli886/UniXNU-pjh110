#!/usr/bin/env python3
"""Compile the MT6896 native UFS 3.1 IOKit driver and bind MtkUfsBlock to iPadOS 17.7.11 IOStorageFamily."""
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE") or Path(__file__).resolve().parents[1])
SOURCE = DEVICE / "soc/mt6896/drivers/MtkUfs/NativeUfs.cpp"
RECIPE = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
STORAGE_SRC = ROOT / "refer/IOStorageFamily/IOBlockStorageDevice.cpp"
STORAGE_INC = ROOT / "build/storage-abi/include"
OUT = ROOT / "build/sheng-ufs"

# Verified iPadOS 17.7.11 (21H461) com.apple.iokit.IOStorageFamily IOBlockStorageDevice VAs
# (bit-for-bit invariant across prelinked 21H461 kernels; verified against __PLK_DATA_CONST/__PLK_TEXT_EXEC).
IOSTORAGE_21H461 = {
    "vtable": 0xFFFFFFF005CB44C0,
    "gMetaClass": 0xFFFFFFF006ADD1D0,
    "C2": 0xFFFFFFF00496ED98,
    "D2": 0xFFFFFFF00496EDB8,
    "slots": {
        0: 0xFFFFFFF00496EDBC,
        1: 0xFFFFFFF00496EDC0,
        7: 0xFFFFFFF00496EDC4,
        21: 0xFFFFFFF00496EE30,
        33: 0xFFFFFFF00496EE88,
        44: 0xFFFFFFF00496EF38,
        171: 0xFFFFFFF00496F074,
        182: 0xFFFFFFF00496F038,
        183: 0xFFFFFFF00496F044,
        185: 0xFFFFFFF00496F050,
        186: 0xFFFFFFF00496F05C,
        187: 0xFFFFFFF00496F068,
        188: 0xFFFFFFF00496F080,
        189: 0xFFFFFFF00496F08C,
    },
}

sys.path.insert(0, str(ROOT / "kits/XnuPrelink"))
import native_prelink as np
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

if not SOURCE.is_file():
    raise SystemExit(f"MT6896 UFS source missing: {SOURCE}")
if not RECIPE.is_file():
    raise SystemExit(f"XNU compile record missing: {RECIPE}")
if not STORAGE_SRC.is_file():
    raise SystemExit(f"IOStorageFamily reference source missing: {STORAGE_SRC}")

OUT.mkdir(parents=True, exist_ok=True)
STORAGE_INC.mkdir(parents=True, exist_ok=True)
target_cond = STORAGE_INC / "TargetConditionals.h"
if not target_cond.is_file():
    sdk = Path(subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    shutil.copyfile(sdk / "usr/include/TargetConditionals.h", target_cond)

record = json.loads(RECIPE.read_text(encoding="utf-8").strip().rstrip(","))


def build_compile_cmd(src_path: Path, obj_path: Path, extra_flags: list[str]) -> list[str]:
    arguments = record["arguments"]
    cmd = []
    i = 0
    while i < len(arguments):
        val = arguments[i]
        if val == record["file"]:
            cmd.append(str(src_path))
        elif val == "-o":
            cmd.extend(["-o", str(obj_path)])
            i += 1
        elif val in ("-MF", "-MJ"):
            i += 1
        elif val == "-Xclang" and i + 1 < len(arguments) and arguments[i + 1].startswith("-W"):
            i += 1
        elif not val.startswith("-W") and val not in ("-MD", "-MP"):
            cmd.append(val)
        i += 1
    cmd.extend([
        "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter",
        "-Wno-deprecated-declarations",
        "-Wno-c99-designator",
        "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-mgeneral-regs-only",
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
        "-I", str(STORAGE_INC),
    ])
    cmd.extend(extra_flags)
    return cmd


def parse_obj_vtable(obj_bytes: bytes, vtable_sym: str, expected_slots: int | None = None):
    image = np.macho(obj_bytes)
    sym_off_cmd = next(at for cmd, at, size in image["commands"] if cmd == 2)
    sy, count, st, _ = struct.unpack_from("<4I", obj_bytes, sym_off_cmd + 8)
    symbols = []
    for idx in range(count):
        ix, kind, _, _, value = struct.unpack_from("<IBBHQ", obj_bytes, sy + idx * 16)
        name = obj_bytes[st + ix : obj_bytes.index(b"\0", st + ix)].decode()
        symbols.append((name, value, kind))
    vtable = next(v for name, v, kind in symbols if name == vtable_sym)
    relocations = {}
    for segment in image["segments"]:
        for section in segment["sections"]:
            if section["va"] <= vtable < section["va"] + section["size"]:
                ro, rc = struct.unpack_from("<II", obj_bytes, section["command_offset"] + 56)
                for idx in range(rc):
                    address, word = struct.unpack_from("<II", obj_bytes, ro + idx * 8)
                    if (word >> 27) & 1 and (word >> 28) == 0 and ((word >> 25) & 3) == 3:
                        relocations[section["va"] + address] = symbols[word & 0xFFFFFF][0]
    if expected_slots is not None:
        methods = [relocations.get(vtable + 16 + i * 8) for i in range(expected_slots)]
        extra = (vtable + 16 + expected_slots * 8) in relocations
        return symbols, methods, extra
    methods = []
    slot = 0
    while (vtable + 16 + slot * 8) in relocations:
        methods.append(relocations[vtable + 16 + slot * 8])
        slot += 1
    return symbols, methods, False


# 1. Compile Darwin 23 IOBlockStorageDevice reference object (annotation only; never linked)
ref_obj = OUT / "IOBlockStorageDevice-reference.o"
ref_cmd = build_compile_cmd(STORAGE_SRC, ref_obj, [])
res = subprocess.run(ref_cmd, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
(OUT / "ref-compile.log").write_text(res.stdout, encoding="utf-8")
if res.returncode != 0:
    print(res.stdout[-4000:], file=sys.stderr)
    raise SystemExit(f"IOBlockStorageDevice reference compile failed (rc={res.returncode})")

_, ref_methods, _ = parse_obj_vtable(ref_obj.read_bytes(), "__ZTV20IOBlockStorageDevice")
if len(ref_methods) != 190 or ref_methods.count("___cxa_pure_virtual") != 14:
    raise SystemExit(
        f"Unexpected IOBlockStorageDevice vtable shape: slots={len(ref_methods)} pure={ref_methods.count('___cxa_pure_virtual')}"
    )

# 2. Compile MT6896 NativeUfs + MtkUfsBlock with IOBlockStorageDevice publishing enabled
destination = OUT / "NativeUfs.o"
command = build_compile_cmd(SOURCE, destination, ["-DMTK_UFS_PUBLISH_BLOCK=1"])
(OUT / "compile-command.json").write_text(json.dumps(command, indent=2) + "\n", encoding="utf-8")
res = subprocess.run(command, cwd=record["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
(OUT / "compile.log").write_text(res.stdout, encoding="utf-8")
if res.returncode != 0:
    print(res.stdout[-4000:], file=sys.stderr)
    raise SystemExit(f"MtkUfs compile failed (rc={res.returncode})")

# 3. Audit all 190 MtkUfsBlock vtable slots against IOBlockStorageDevice
obj_bytes = destination.read_bytes()
symbols, compiled, has_extra = parse_obj_vtable(obj_bytes, "__ZTV11MtkUfsBlock", expected_slots=190)
if not all(compiled) or has_extra or "___cxa_pure_virtual" in compiled:
    raise SystemExit("MtkUfsBlock vtable has missing, extra, or pure-virtual slots")

all_names = list(dict.fromkeys(compiled + ref_methods))
demangled = subprocess.check_output(
    ["xcrun", "c++filt", "-n"], input="\n".join(n[1:] for n in all_names) + "\n", text=True
).splitlines()
readable = dict(zip(all_names, demangled))
overrides = 0
for slot, (expected, actual) in enumerate(zip(ref_methods, compiled)):
    own = actual.startswith(("__ZN11MtkUfsBlock", "__ZNK11MtkUfsBlock"))
    if expected == "___cxa_pure_virtual":
        if not own:
            raise SystemExit(f"MtkUfsBlock missing required pure virtual override at slot {slot}")
    elif actual != expected:
        act_name = readable[actual]
        exp_name = readable[expected]
        act_member = act_name.split("::", 1)[1] if "::" in act_name else act_name
        exp_member = exp_name.split("::", 1)[1] if "::" in exp_name else exp_name
        if not own or (slot not in (0, 1) and act_member != exp_member):
            raise SystemExit(
                f"MtkUfsBlock vtable mismatch at slot {slot}: expected {exp_name} ({expected}), got {act_name} ({actual})"
            )
    overrides += int(own)

# 4. Bind every undefined IOBlockStorageDevice symbol to verified 21H461 IOStorageFamily VAs
possible = {
    "__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass": IOSTORAGE_21H461["C2"],
    "__ZN20IOBlockStorageDeviceD2Ev": IOSTORAGE_21H461["D2"],
    "__ZN20IOBlockStorageDevice10gMetaClassE": IOSTORAGE_21H461["gMetaClass"],
    "__ZTV20IOBlockStorageDevice": IOSTORAGE_21H461["vtable"],
}
for slot, va in IOSTORAGE_21H461["slots"].items():
    sym = ref_methods[slot]
    if sym != "___cxa_pure_virtual":
        possible[sym] = va

undefined = sorted({name for name, value, kind in symbols if kind == 1 and "IOBlockStorageDevice" in name})
if any(re.search(r"IOBlockStorageDeviceD[01]Ev$", n) for n in undefined):
    raise SystemExit(f"MtkUfsBlock must not reference abstract D0/D1 destructors: {undefined}")
missing = [name for name in undefined if name not in possible]
if missing:
    raise SystemExit(f"Unbound IOBlockStorageDevice symbols in NativeUfs.o: {missing}")

bindings_asm = OUT / "iostorage-bindings.S"
# Emit all 18 verified 21H461 IOBlockStorageDevice symbols so other in-kernel
# IOBlockStorageDevice subclasses (such as component:RamBlock) share the same
# bindings cleanly with zero duplicates or unresolved slots.
bindings_asm.write_text(
    "".join(f".globl {name}\n.set {name}, {possible[name]:#x}\n" for name in sorted(possible)),
    encoding="utf-8",
)
bindings_obj = OUT / "iostorage-bindings.o"
subprocess.run(
    ["xcrun", "clang", "-target", TRIPLE, "-Werror", "-Wno-incompatible-sysroot", "-c", str(bindings_asm), "-o", str(bindings_obj)],
    check=True,
)

archive = OUT / "libShengUfs.a"
archive.unlink(missing_ok=True)
subprocess.run(["xcrun", "ar", "rcs", str(archive), str(destination), str(bindings_obj)], check=True)
print(
    f"MtkUfs: PASS 190 vtable slots ({overrides} overrides, {len(possible)} IOStorageFamily bindings) -> "
    f"{archive} ({archive.stat().st_size} bytes)"
)
