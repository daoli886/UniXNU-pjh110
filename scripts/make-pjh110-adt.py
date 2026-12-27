#!/usr/bin/env python3
"""Generate an Apple Device Tree (.adt) for OPPO Reno11 5G (PJH110 / MT6896).

Compatible with BOTH:
  - UniXNU DarwinBoot (AdtNode validation, chosen/darwinboot-memory-size,
    chosen/memory-map placeholders, CHRP NVRAM proxy)
  - MT6896 XNU platform bring-up (GICv3 0x0C000000/0x0C040000, 8-core A55+A78
    @ 13 MHz, PSCI SMC, /yukino-framebuffer mediatek,mt6896-inherited-display)
"""
from pathlib import Path
import argparse
import os
import struct
import zlib


def adt_node(name: str, properties=(), children=()) -> bytes:
    props = [("name", name.encode("ascii") + b"\0"), *properties]
    out = bytearray(struct.pack("<II", len(props), len(children)))
    for key, val in props:
        kbytes = key.encode("ascii")
        if len(kbytes) >= 32:
            raise ValueError(f"ADT property name too long: {key}")
        out += struct.pack("<32sI", kbytes, len(val))
        out += val
        pad = (-len(val)) % 4
        if pad:
            out += b"\0" * pad
    for child in children:
        out += child
    return bytes(out)


def empty_nvram_proxy():
    """Volatile CHRP NVRAM bank for IODTNVRAM."""
    def header(name: bytes, size: int) -> bytearray:
        raw = bytearray(struct.pack("<BBH12s", 0x70, 0, size // 16, name))
        csum = sum(raw)
        while csum > 255:
            csum = (csum & 255) + (csum >> 8)
        raw[1] = csum
        return raw

    image = bytearray(8192)
    image[:16] = header(b"nvram", 32)
    image[32:48] = header(b"common", 16 + 2048)
    free_at = 32 + 16 + 2048
    image[free_at:free_at + 16] = header(b"free", len(image) - free_at)
    struct.pack_into("<I", image, 16, zlib.adler32(image[20:]))
    return [
        ("nvram-bank-size", struct.pack("<I", len(image))),
        ("nvram-bank-count", struct.pack("<I", 1)),
        ("nvram-current-bank", struct.pack("<I", 0)),
        ("nvram-proxy-data", bytes(image)),
    ]


def build_pjh110_adt(
    boot_args: str,
    owned_memory_size: int = 0x100000000,
    dram_base: int = 0x40000000,
    dram_size: int = 0x300000000,
    with_ramdisk: bool = False,
    with_trustcache: bool = False,
) -> bytes:
    if not (0x10000000 <= owned_memory_size <= 0x100000000) or (owned_memory_size % 0x200000):
        raise ValueError("owned_memory_size must be 256 MiB..4 GiB, 2 MiB aligned")

    timebase = 13_000_000  # MT6896 13 MHz ARM generic timer
    fb_base = 0xFE1A0000
    fb_width = 1080
    fb_height = 2412
    fb_stride = 4352  # 1088 * 4
    fb_size = fb_stride * fb_height
    fb_format = 2     # ARGB8888

    # /chosen/memory-map: ONLY include RAMDisk / TrustCache placeholders when
    # actually supplied (DarwinBoot refuses unfulfilled placeholders).
    mm_props = []
    if with_ramdisk:
        mm_props.append(("RAMDisk", bytes(16)))
    if with_trustcache:
        mm_props.append(("TrustCache", bytes(16)))

    chosen_props = [
        ("boot-args", boot_args.encode("ascii") + b"\0"),
        ("firmware-version", b"UniXNU\0"),
        ("system-firmware-version", b"UniXNU\0"),
        ("yukino-hardware-platform", b"mediatek,mt6896\0"),
        ("dram-base", struct.pack("<Q", dram_base)),
        ("dram-size", struct.pack("<Q", dram_size)),
        ("darwinboot-memory-size", struct.pack("<Q", owned_memory_size)),
        ("psci-method", struct.pack("<I", 1)),  # LK_PSCI_SMC = 1
        ("random-seed", os.urandom(64)),
        ("chip-id", struct.pack("<I", 0x6896)),
        ("unique-chip-id", struct.pack("<Q", 0x00000000504A4831)),
        ("osenvironment", b"main\0"),
        *empty_nvram_proxy(),
    ]

    # 8 cores: 4x Cortex-A55 (0x000..0x300) + 4x Cortex-A78 (0x400..0x700),
    # all in die_cluster_id=0 (CLUSTER_TYPE_SMP) so VMAPPLE scheduler doesn't
    # stall waiting for Apple CLPC/AMP.
    cpu_specs = [
        (0, 0x000, 0x412FD050, "running"),
        (1, 0x100, 0x412FD050, "halted"),
        (2, 0x200, 0x412FD050, "halted"),
        (3, 0x300, 0x412FD050, "halted"),
        (4, 0x400, 0x411FD412, "halted"),
        (5, 0x500, 0x411FD412, "halted"),
        (6, 0x600, 0x411FD412, "halted"),
        (7, 0x700, 0x411FD412, "halted"),
    ]
    cpu_nodes = [
        adt_node(
            f"cpu{idx}",
            [
                ("device_type", b"cpu\0"),
                ("compatible", b"arm,armv8\0"),
                ("reg", struct.pack("<Q", aff)),
                ("midr", struct.pack("<Q", midr)),
                ("cluster-core-id", struct.pack("<I", idx)),
                ("die-cluster-id", struct.pack("<I", 0)),
                ("timebase-frequency", struct.pack("<I", timebase)),
                ("state", state.encode("ascii") + b"\0"),
            ],
        )
        for idx, aff, midr, state in cpu_specs
    ]

    # /arm-io: SoC base 0x0C000000, size 0x14000000; GICD @ +0x0 (0x40000),
    # GICR @ +0x40000 (0x200000 covering all 8 CPUs).
    soc_base = 0x0C000000
    soc_size = 0x14000000
    arm_io = adt_node(
        "arm-io",
        [
            ("device_type", b"soc\0"),
            ("#address-cells", struct.pack("<I", 2)),
            ("#size-cells", struct.pack("<I", 2)),
            ("ranges", struct.pack("<QQQ", 0, soc_base, soc_size)),
        ],
        [
            adt_node(
                "gic",
                [
                    ("compatible", b"arm,gic-v3\0"),
                    ("reg", struct.pack("<QQQQ", 0x0, 0x40000, 0x40000, 0x200000)),
                ],
            ),
            adt_node(
                "disp0",
                [
                    ("compatible", b"yukino,framebuffer\0"),
                    ("device_type", b"display-subsystem\0"),
                    ("canvas-width", struct.pack("<I", fb_width)),
                    ("canvas-height", struct.pack("<I", fb_height)),
                    ("display-dpi", struct.pack("<I", 400)),
                ],
            ),
        ],
    )

    # /yukino-framebuffer: MUST use "mediatek,mt6896-inherited-display" so
    # XNU's MT6896 command-mode DSI 0x2C flush path activates!
    yukino_fb = adt_node(
        "yukino-framebuffer",
        [
            ("compatible", b"mediatek,mt6896-inherited-display\0"),
            ("reg", struct.pack("<QQ", fb_base, fb_size)),
            ("width", struct.pack("<I", fb_width)),
            ("height", struct.pack("<I", fb_height)),
            ("stride", struct.pack("<I", fb_stride)),
            ("format", struct.pack("<I", fb_format)),
        ],
    )

    tree = adt_node(
        "device-tree",
        [
            ("model", b"YukinoXNU MT6896\0"),
            ("compatible", b"mediatek,mt6896\0yukino,arm64\0"),
        ],
        [
            adt_node("chosen", chosen_props, [adt_node("memory-map", mm_props)]),
            adt_node(
                "memory",
                [
                    ("device_type", b"memory\0"),
                    ("reg", struct.pack("<QQ", 0x100000000, owned_memory_size)),
                ],
            ),
            adt_node(
                "machine-timeouts",
                [
                    ("lock", struct.pack("<Q", 250_000_000_000)),
                    ("ticket-lock", struct.pack("<Q", 125_000_000_000)),
                    ("mutex-spin", struct.pack("<Q", 10_000_000)),
                    ("lock-panic", struct.pack("<Q", 524_288_000_000)),
                ],
            ),
            adt_node("defaults", [("sleep-disabled", struct.pack("<I", 1))]),
            adt_node("options"),
            adt_node("cpus", children=cpu_nodes),
            adt_node("psci", [("compatible", b"arm,psci-1.0\0"), ("method", b"smc\0")]),
            adt_node(
                "product",
                [
                    ("product-name", b"OPPO Reno11 5G\0"),
                    ("model", b"mediatek,mt6896\0"),
                ],
            ),
            arm_io,
            yukino_fb,
        ],
    )
    return tree


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument(
        "--boot-args",
        default="-v serial=3 debug=0x8 keepsyms=1 -noprogress cpus=8 yukino-irq-test=1 yukino-no-rtc=1 yukino-text-console=1 yukino-usb=1 yukino-panic-halt=1 maxmem=3072",
    )
    ap.add_argument("--owned-memory-size", type=lambda s: int(s, 0), default=0x100000000)
    ap.add_argument("--ramdisk", action="store_true")
    ap.add_argument("--trust-cache", action="store_true")
    args = ap.parse_args()

    blob = build_pjh110_adt(
        boot_args=args.boot_args,
        owned_memory_size=args.owned_memory_size,
        with_ramdisk=args.ramdisk,
        with_trustcache=args.trust_cache,
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    print(f"Wrote PJH110 ADT: {args.output} ({len(blob)} bytes)")


if __name__ == "__main__":
    main()
