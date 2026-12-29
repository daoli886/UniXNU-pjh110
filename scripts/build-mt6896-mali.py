#!/usr/bin/env python3
"""Build libMtkMali.a for OPPO Reno11 5G (PJH110 / MT6896 Mali-G610 MC6).

Compiles the native MT6896 Mali-G610 driver stack:
  - MtkMaliAddonFw.cpp  : NGPUADD2 runtime firmware inflator (gpueb.bin + mali_csffw.bin)
  - Pjh110Gpueb.cpp     : MT6896 GPUEB bring-up & 950 MHz OPP commit (<4 GiB WCOMB DMA)
  - MtkMali610.c        : Mali-G610 MC6 CSF MCU, 4 KiB LPAE MMU, CSG/queue engine
  - MtkMaliService.cpp  : MaliService (Panthor DRM UAPI) + AGXAccelerator (IOAcceleratorES)
                          + verified 21H461 Apple IOSurfaceRoot/IOSurface bridge
"""
import hashlib
import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE") or Path(__file__).resolve().parents[1])
SRC_DIR = DEVICE / "soc/mt6896/drivers/MtkMali"
OUT = ROOT / "build/mt6896-mali"
OUT.mkdir(parents=True, exist_ok=True)

sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

# Verified iPadOS 17.7.11 (21H461) IOSurface kext VAs (disassembled from prelinked kernel.macho)
IOSURFACE_21H461_BINDINGS = {
    "_mtk_mali_iosurface_root_lookup": 0xFFFFFFF004BAA89C,  # IOSurfaceRoot::lookupSurface(root, id, task, uc)
    "_mtk_mali_surface_offset":        0xFFFFFFF004B9EC04,  # IOSurface::getBaseOffset(surf) -> [x0, #0x88]
}


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=120, **kw)


cpp_recipe = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
cpp_rec = json.loads(cpp_recipe.read_text(encoding="utf-8").strip().rstrip(","))


def build_base_cmd(record, src_path: Path, dst_obj: Path, is_c: bool = False):
    cmd = []
    args = record["arguments"]
    i = 0
    while i < len(args):
        val = args[i]
        if val == record["file"]:
            if is_c:
                cmd.extend(["-x", "c", "-std=gnu11"])
            cmd.append(str(src_path))
        elif val == "-o":
            cmd.extend(["-o", str(dst_obj)])
            i += 1
        elif val in ("-MF", "-MJ"):
            i += 1
        elif val == "-Xclang" and i + 1 < len(args) and args[i + 1].startswith("-W"):
            i += 1
        elif is_c and (val in ("-x", "c++", "-fno-rtti", "-fno-exceptions", "-fapple-kext", "-fno-use-cxa-atexit") or val.startswith("-std=") or val.startswith("-stdlib=")):
            if val == "-x":
                i += 1
        elif not val.startswith("-W") and val not in ("-MD", "-MP"):
            cmd.append(val)
        i += 1
    if is_c and cmd and cmd[0].endswith("++"):
        cmd[0] = cmd[0][:-2]
    cmd.extend([
        "-mgeneral-regs-only",
        "-I", str(SRC_DIR),
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
    ])
    return cmd


def compile_unit(src_path: Path, dst_obj: Path, log_path: Path, is_c: bool = False, extra: list[str] | None = None):
    cmd = build_base_cmd(cpp_rec, src_path, dst_obj, is_c=is_c)
    if is_c:
        cmd.extend([
            "-Wall",
            "-Wno-unused-function",
            "-Wno-unused-variable",
            "-Wno-unused-const-variable",
            "-Wno-unused-parameter",
            "-Wno-format",
        ])
    else:
        cmd.extend([
            "-Wall",
            "-Wno-unused-function",
            "-Wno-unused-variable",
            "-Wno-unused-parameter",
            "-Wno-deprecated-declarations",
            "-Wno-c99-designator",
            "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion",
            "-Wno-format",
        ])
    if extra:
        cmd.extend(extra)
    res = subprocess.run(cmd, cwd=cpp_rec["directory"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    log_path.write_text(res.stdout, encoding="utf-8")
    if res.returncode != 0:
        print(res.stdout[-4000:], file=sys.stderr)
        raise SystemExit(f"{src_path.name} compile failed (rc={res.returncode})")


# 1. Compile IOSurface 21H461 assembly bindings
asm = OUT / "iosurface-bindings.S"
asm.write_text(
    "".join(f".globl {name}\n.set {name}, {va:#x}\n" for name, va in sorted(IOSURFACE_21H461_BINDINGS.items())),
    encoding="utf-8",
)
sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
bindings_obj = OUT / "iosurface-bindings.o"
run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", str(asm), "-o", str(bindings_obj)])

# 2. Compile C++ and C driver units
units = [
    ("MtkMaliAddonFw.cpp", False),
    ("Pjh110Gpueb.cpp",    False),
    ("MtkMali610.c",       True),
    ("MtkMaliService.cpp", False),
]
objs = [bindings_obj]
for name, is_c in units:
    src = SRC_DIR / name
    if not src.is_file():
        raise SystemExit(f"Missing MtkMali source: {src}")
    obj = OUT / (src.stem + ".o")
    compile_unit(src, obj, OUT / (src.stem + ".log"), is_c=is_c)
    objs.append(obj)

# 3. Archive into build/mt6896-mali/libMtkMali.a and merge into libNativeLegacyDisplay.late.a
#    so XNU's archive link step pulls MtkMali in without modifying UniXNU core.
archive = OUT / "libMtkMali.a"
archive.unlink(missing_ok=True)
run(["xcrun", "ar", "rcs", str(archive)] + [str(o) for o in objs])
late_archive = ROOT / "build/native-legacy-display/libNativeLegacyDisplay.late.a"
if not late_archive.is_file():
    raise SystemExit(f"Missing {late_archive}; build-mt6896-display.py must run before build-mt6896-mali.py")
run(["xcrun", "ar", "rs", str(late_archive)] + [str(o) for o in objs])
report_path = late_archive.with_name("build-report.json")
if report_path.is_file():
    report = json.loads(report_path.read_text(encoding="utf-8"))
    report["archive_sha256"] = hashlib.sha256(late_archive.read_bytes()).hexdigest()
    report["mali_archive_sha256"] = hashlib.sha256(archive.read_bytes()).hexdigest()
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print(f"MtkMali: PASS {len(units)} units + {len(IOSURFACE_21H461_BINDINGS)} IOSurface bindings -> {archive} (merged into {late_archive.name})")
