#!/usr/bin/env python3
"""Fetch and bundle the two 20H392 (iOS 16.7.16 iPhone10,3) trust caches via HTTP Range requests.

Reads only the two small trustcache members (~68 KiB total) from Apple's official
20H392 IPSW URL using UniXNU's RangeFile, verifies their exact SHA-256 digests,
and bundles them with UniXNU/scripts/bundle-ipsw-trust.py.
"""
import argparse
import hashlib
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

IPSW_URL = (
    "https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77006/"
    "1158E502-D76D-4226-AA06-ED5E30CD1111/"
    "iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw"
)

MEMBERS = [
    (
        "Firmware/087-86698-044.dmg.trustcache",
        "StaticTrustCache.trustcache",
        "63e01c03b31e1532a5581a24865490673f0b5c297b0199fe0095637c6100ef4b",
    ),
    (
        "Firmware/087-86593-047.dmg.trustcache",
        "SystemTrustCache.trustcache",
        "9cc478fe3525e2683b5b9ea1eea0851eaebebdab21d206556233400e59d2e361",
    ),
]

EXPECTED_BUNDLE_SHA256 = "eb1475f643f45a974ebd40596f6e2b1cdf40205d2ca3c6094d774886099399c3"


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--unixnu", type=Path, required=True, help="Path to UniXNU core checkout")
    ap.add_argument("--output", type=Path, required=True, help="Output bundled trustcache path")
    ap.add_argument("--cache-dir", type=Path, default=None, help="Optional directory to cache downloaded trustcaches")
    args = ap.parse_args()

    sys.path.insert(0, str(args.unixnu / "scripts"))
    from unixnu.ipsw import RangeFile

    work_dir = args.cache_dir
    tmp = None
    if work_dir is None:
        tmp = tempfile.TemporaryDirectory(prefix="pjh110-20h392-tc-")
        work_dir = Path(tmp.name)
    work_dir.mkdir(parents=True, exist_ok=True)

    try:
        paths = []
        missing = []
        for member, fname, want_sha in MEMBERS:
            dst = work_dir / fname
            if dst.is_file() and hashlib.sha256(dst.read_bytes()).hexdigest() == want_sha:
                print(f"[cache hit] {fname} ({dst.stat().st_size} B)")
            else:
                missing.append((member, dst, want_sha))
            paths.append(dst)

        if missing:
            print(f"Fetching {len(missing)} 20H392 trust cache(s) via HTTP Range from Apple CDN...")
            with RangeFile(IPSW_URL) as rf, zipfile.ZipFile(rf) as zf:
                for member, dst, want_sha in missing:
                    data = zf.read(member)
                    got_sha = hashlib.sha256(data).hexdigest()
                    if got_sha != want_sha:
                        raise SystemExit(f"SHA-256 mismatch for {member}: got {got_sha}, expected {want_sha}")
                    dst.write_bytes(data)
                    print(f"[fetched] {member} -> {dst.name} ({len(data)} B, sha256={got_sha[:16]}...)")

        args.output.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [sys.executable, str(args.unixnu / "scripts/bundle-ipsw-trust.py"), str(args.output), *map(str, paths)],
            check=True,
        )
        bundle_sha = hashlib.sha256(args.output.read_bytes()).hexdigest()
        if bundle_sha != EXPECTED_BUNDLE_SHA256:
            raise SystemExit(f"Bundle SHA-256 mismatch: got {bundle_sha}, expected {EXPECTED_BUNDLE_SHA256}")
        print(f"Verified 20H392 trustcache bundle: {args.output} ({args.output.stat().st_size} B, sha256={bundle_sha})")
    finally:
        if tmp is not None:
            tmp.cleanup()


if __name__ == "__main__":
    main()
