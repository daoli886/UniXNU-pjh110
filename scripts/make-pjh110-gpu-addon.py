#!/usr/bin/env python3
"""Pack local MT6896 GPU addon (NGPUADD2) for PJH110 boot payload.

Usage:
  make-pjh110-gpu-addon.py \\
    --metal-bundle /path/to/PearlMetal.bundle \\
    --panvk-dylib /path/to/libvulkan_panfrost.dylib \\
    --gpueb-fw /path/to/gpueb.bin \\
    --csf-fw /path/to/mali_csffw.bin \\
    [--trust-in /path/to/base-trust.bundle --trust-out /path/to/gpu-trust.bundle] \\
    OUTPUT_GPUADDON

Packs PearlMetal.bundle, libpearl-panvk.dylib, and MT6896 GPUEB/CSF firmwares
into an NGPUADD2 zlib-compressed archive carried next to kernel.macho via
`unixnu build payload --gpu-addon`. Also extracts 20-byte SHA-256 CDHashes
from the signed Mach-O binaries and optionally appends an engineering
TrustCache module using UniXNU's trust-append-module.py.
"""
import argparse
import hashlib
import struct
import subprocess
import sys
import zlib
from pathlib import Path


def pad8(data: bytes) -> bytes:
    rem = len(data) & 7
    return data if rem == 0 else data + b"\x00" * (8 - rem)


def extract_macho_cdhash20(path: Path) -> str:
    """Extract 20-byte SHA-256 CDHash from a signed 64-bit Mach-O's LC_CODE_SIGNATURE."""
    buf = path.read_bytes()
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IiiIIIII", buf, 0)
    if magic != 0xFEEDFACF:
        raise SystemExit(f"{path}: expected 64-bit Mach-O (magic={magic:#x})")
    off = 32
    cs_off = cs_size = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == 0x1D:  # LC_CODE_SIGNATURE
            cs_off, cs_size = struct.unpack_from("<II", buf, off + 8)
            break
        off += cmdsize
    if not cs_off or not cs_size:
        raise SystemExit(f"{path}: missing LC_CODE_SIGNATURE")

    sb_magic, sb_len, sb_count = struct.unpack_from(">III", buf, cs_off)
    if sb_magic != 0xFADE0CC0:
        raise SystemExit(f"{path}: unexpected SuperBlob magic {sb_magic:#x}")

    best_sha256 = None
    best_fallback = None
    for i in range(sb_count):
        slot_type, slot_off = struct.unpack_from(">II", buf, cs_off + 12 + i * 8)
        cd_pos = cs_off + slot_off
        cd_magic, cd_len = struct.unpack_from(">II", buf, cd_pos)
        if cd_magic != 0xFADE0C02:
            continue
        # CodeDirectory: magic(4) length(4) version(4) flags(4) hashOffset(4) identOffset(4)
        # nSpecialSlots(4) nCodeSlots(4) codeLimit(4) hashSize(1) hashType(1) ...
        hash_type = buf[cd_pos + 37]
        cd_blob = buf[cd_pos : cd_pos + cd_len]
        if hash_type == 2:  # CS_HASHTYPE_SHA256
            best_sha256 = hashlib.sha256(cd_blob).digest()[:20].hex()
            if slot_type == 0:
                break
        elif best_fallback is None:
            best_fallback = hashlib.sha256(cd_blob).digest()[:20].hex()
    result = best_sha256 or best_fallback
    if not result:
        raise SystemExit(f"{path}: no CodeDirectory found in LC_CODE_SIGNATURE")
    return result


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--metal-bundle", required=True, type=Path)
    ap.add_argument("--panvk-dylib", required=True, type=Path)
    ap.add_argument("--gpueb-fw", required=True, type=Path)
    ap.add_argument("--csf-fw", required=True, type=Path)
    ap.add_argument("--trust-in", type=Path)
    ap.add_argument("--trust-out", type=Path)
    ap.add_argument("--unixnu-root", type=Path, default=Path("/home/daoli/unixnu-wsl/UniXNU"))
    ap.add_argument("output", type=Path)
    args = ap.parse_args()

    bundle = args.metal_bundle.resolve()
    panvk = args.panvk_dylib.resolve()
    gpueb = args.gpueb_fw.resolve()
    csf = args.csf_fw.resolve()

    metal_bin = bundle / "PearlMetal"
    if not metal_bin.is_file():
        raise SystemExit(f"Missing {metal_bin}")
    if not panvk.is_file():
        raise SystemExit(f"Missing {panvk}")
    if not gpueb.is_file() or gpueb.stat().st_size != 129848:
        raise SystemExit(f"Bad gpueb firmware {gpueb} (expected 129848 bytes)")
    if not csf.is_file() or csf.stat().st_size < 65536:
        raise SystemExit(f"Bad CSF firmware {csf}")

    cd_metal = extract_macho_cdhash20(metal_bin)
    cd_panvk = extract_macho_cdhash20(panvk)
    print(f"CDHash PearlMetal       : {cd_metal}")
    print(f"CDHash libpearl-panvk   : {cd_panvk}")

    entries: list[tuple[str, int, bytes]] = []
    for p in sorted(x for x in bundle.rglob("*") if x.is_file()):
        rel = p.relative_to(bundle).as_posix()
        mode = 0o755 if p.name == "PearlMetal" or p.suffix == ".dylib" else 0o644
        entries.append((f"addons/PearlMetal.bundle/{rel}", mode, p.read_bytes()))
    entries.append(("addons/libpearl-panvk.dylib", 0o755, panvk.read_bytes()))
    entries.append(("fw/gpueb.bin", 0o644, gpueb.read_bytes()))
    entries.append(("fw/mali_csffw.bin", 0o644, csf.read_bytes()))

    body = bytearray()
    for name, mode, data in entries:
        encoded = name.encode("utf-8") + b"\x00"
        if len(encoded) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise SystemExit(f"Invalid NGPUADD2 path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(encoded), mode, len(data), len(packed))
        body += pad8(encoded)
        body += pad8(packed)
        print(f"  {mode:o}  raw={len(data):>10}  zlib={len(packed):>10}  {name}")

    blob = b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + bytes(body)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    print(f"Wrote {args.output}: {len(entries)} files, {len(blob)} bytes ({len(blob) / 1048576:.2f} MiB)")

    if args.trust_in and args.trust_out:
        tool = args.unixnu_root / "scripts/trust-append-module.py"
        if not tool.is_file():
            raise SystemExit(f"Missing {tool}")
        subprocess.check_call([sys.executable, str(tool), str(args.trust_in), str(args.trust_out), cd_metal, cd_panvk])


if __name__ == "__main__":
    main()
