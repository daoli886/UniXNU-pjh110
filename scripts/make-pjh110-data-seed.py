#!/usr/bin/env python3
"""Create a compact packed APFS Data ramdisk seed (.dbr) for PJH110 iPadOS 17.7.11.

Runs on macOS (CI runner) using hdiutil + UniXNU's packed_ramdisk.py to create
a 512 MiB sparse APFS 'Data' volume populated with the standard iPadOS 17.7.11
/private/var directory skeleton and setup-skip / framebuffer preferences.
NativeRamBlock (<= 2 GiB volatile RamSparseDisk mode) allocates 4 KiB pages on
demand in RAM with zero UFS partition changes.
"""
import argparse
import os
import plistlib
import subprocess
import sys
import tempfile
from pathlib import Path

DIRS = [
    ("Keychains", 0o755),
    ("Managed Preferences/mobile", 0o755),
    ("MobileAsset/PreinstalledAssetsV2", 0o755),
    ("MobileDevice/ProvisioningProfiles", 0o755),
    ("MobileSoftwareUpdate", 0o755),
    ("OOPJit", 0o777),
    ("audit", 0o755),
    ("buddy", 0o755),
    ("containers/Bundle", 0o755),
    ("containers/Data/Application", 0o755),
    ("containers/Data/PluginKitPlugin", 0o755),
    ("containers/Data/System", 0o755),
    ("containers/Shared/SystemGroup", 0o755),
    ("containers/Temp", 0o755),
    ("datamigrator", 0o755),
    ("db/DumpPanic", 0o755),
    ("db/ExtensibleSSO/Configuration", 0o755),
    ("db/Sandbox", 0o755),
    ("db/UpdateMetrics", 0o777),
    ("db/accessoryupdater", 0o755),
    ("db/analyticsd", 0o755),
    ("db/astris", 0o755),
    ("db/biome", 0o755),
    ("db/com.apple.dt.automationmode", 0o755),
    ("db/com.apple.findmy.findmybeaconingd", 0o755),
    ("db/com.apple.xpc.launchd/config", 0o755),
    ("db/com.apple.xpc.roleaccountd.staging", 0o755),
    ("db/coreml", 0o755),
    ("db/darwindaemon/Library", 0o755),
    ("db/datadetectors", 0o755),
    ("db/diagnostics", 0o755),
    ("db/diskimagesiod", 0o755),
    ("db/eligibilityd", 0o755),
    ("db/findmydevice", 0o755),
    ("db/fpsd", 0o755),
    ("db/gpsd", 0o755),
    ("db/knowledgegraphd", 0o755),
    ("db/lockdown", 0o755),
    ("db/lsd", 0o755),
    ("db/mmaintenanced", 0o755),
    ("db/nearbyd", 0o755),
    ("db/ondemand", 0o755),
    ("db/os_eligibility", 0o755),
    ("db/reportmemoryexception", 0o755),
    ("db/rmd", 0o755),
    ("db/sysdiagnose/com.apple.ScreenshotServicesService", 0o755),
    ("db/sysdiagnose/com.apple.sysdiagnose", 0o755),
    ("db/systemstats", 0o755),
    ("db/timed", 0o755),
    ("db/timezone", 0o755),
    ("dextcores", 0o755),
    ("empty", 0o755),
    ("folders", 0o755),
    ("hardware", 0o755),
    ("installd", 0o755),
    ("keybags", 0o755),
    ("log/asl", 0o755),
    ("log/com.apple.xpc.launchd", 0o755),
    ("log/mDNSResponder", 0o755),
    ("log/ppp", 0o755),
    ("logs/Baseband", 0o755),
    ("logs/WindowServer", 0o755),
    ("logs/hidfw-crashlogs", 0o755),
    ("logs/mediaserverd", 0o755),
    ("mobile/Applications", 0o755),
    ("mobile/Library/AddressBook", 0o755),
    ("mobile/Library/Application Support", 0o755),
    ("mobile/Library/Caches", 0o755),
    ("mobile/Library/Cookies", 0o755),
    ("mobile/Library/ExternalAccessory", 0o755),
    ("mobile/Library/Inboxes", 0o755),
    ("mobile/Library/Keyboard", 0o755),
    ("mobile/Library/Logs/CrashReporter/DiagnosticLogs", 0o755),
    ("mobile/Library/Preferences", 0o755),
    ("mobile/Library/Safari", 0o755),
    ("mobile/Library/WebClips", 0o755),
    ("mobile/Media/DCIM", 0o755),
    ("mobile/Media/PhotoData", 0o755),
    ("mobile/Media/Photos", 0o755),
    ("mobile/tmp", 0o1777),
    ("msgs", 0o755),
    ("networkd", 0o755),
    ("preferences/Logging/Processes", 0o755),
    ("preferences/Logging/Subsystems", 0o755),
    ("preferences/SystemConfiguration", 0o755),
    ("protected/trustd", 0o755),
    ("root/Library/Preferences", 0o755),
    ("run", 0o1777),
    ("select", 0o755),
    ("staged_system_apps", 0o755),
    ("tmp", 0o1777),
    ("vm", 0o755),
    ("wireless/Library", 0o755),
    ("wireless/baseband_data", 0o755),
]


def write_plist(mount: Path, home: str, name: str, values: dict) -> None:
    path = mount / home / "Library/Preferences" / f"{name}.plist"
    path.parent.mkdir(parents=True, exist_ok=True)
    content = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    content.update(values)
    path.write_bytes(plistlib.dumps(content, fmt=plistlib.FMT_BINARY))
    path.chmod(0o644)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--unixnu", type=Path, required=True, help="Path to UniXNU core checkout")
    parser.add_argument("--size-mib", type=int, default=512, help="Logical APFS volume size in MiB (<= 2048)")
    parser.add_argument("--build", default="20H392")
    parser.add_argument("--version", default="16.7.16")
    args = parser.parse_args()

    if not 32 <= args.size_mib <= 2048:
        parser.error("--size-mib must be between 32 and 2048 for volatile RamSparseDisk")

    sys.path.insert(0, str(args.unixnu / "drivers/DarwinBoot/Test"))
    import packed_ramdisk

    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pjh110-data-") as td:
        work = Path(td)
        raw = work / "data.cdr"
        subprocess.run(
            [
                "hdiutil", "create",
                "-size", f"{args.size_mib}m",
                "-layout", "NONE",
                "-fs", "APFS",
                "-volname", "Data",
                "-type", "UDTO",
                str(raw),
            ],
            check=True,
        )
        mount = work / "mount"
        mount.mkdir()
        attached = plistlib.loads(
            subprocess.check_output(
                ["hdiutil", "attach", "-nobrowse", "-owners", "off", "-mountpoint", str(mount), "-plist", str(raw)]
            )
        )
        device = attached["system-entities"][0]["dev-entry"]
        try:
            for rel, mode in DIRS:
                target = mount / rel
                target.mkdir(parents=True, exist_ok=True)
                target.chmod(mode)
            for marker in ("OOPJit/anchor", "msgs/bounds", "mobile/Library/.localized", "mobile/.forward"):
                p = mount / marker
                p.touch()
                p.chmod(0o644)
            zi = mount / "db/timezone/zoneinfo"
            if not zi.exists() and not zi.is_symlink():
                zi.symlink_to("/usr/share/zoneinfo")
            tz = mount / "db/timezone/localtime"
            if not tz.exists() and not tz.is_symlink():
                tz.symlink_to("/var/db/timezone/zoneinfo/US/Pacific")

            # Skip Setup Assistant (PurpleBuddy) & disable watchdogs / deep or compressed framebuffers
            write_plist(
                mount, "mobile", "com.apple.purplebuddy",
                dict(SetupDone=True, SetupFinishedAllSteps=True, SetupVersion=11, daemonizeNeedsToRun=False),
            )
            write_plist(
                mount, "mobile", "com.apple.purplebuddy.notbackedup",
                {
                    k: False
                    for k in (
                        "ShouldRunDiagnosticsMiniBuddy",
                        "ShouldRunHSA2MiniBuddy",
                        "ShouldRunKeychainSyncMiniBuddy",
                        "ShouldRunMesaMiniBuddy",
                        "ShouldRunPaymentMiniBuddy",
                        "ShouldRunStandardMiniBuddy",
                        "SilentICDPUpgrade",
                    )
                },
            )
            write_plist(
                mount, "mobile", "com.apple.managedconfiguration.notbackedup",
                dict(LockdownActivationIndicatesCloudConfigurationAvailable=False),
            )
            write_plist(
                mount, "mobile", "com.apple.springboard",
                dict(
                    BKNoWatchdogs=True,
                    FBLaunchWatchdogExceptions={"com.apple.purplebuddy": 100.0},
                    MCForceShowCloudConfigurationUI=False,
                    SBAutoLockTime=-1,
                    SBDisableAutoLock=True,
                ),
            )
            pm_plist = mount / "preferences/SystemConfiguration/com.apple.PowerManagement.plist"
            pm_plist.parent.mkdir(parents=True, exist_ok=True)
            pm_plist.write_bytes(plistlib.dumps(
                {"SystemPowerSettings": {"SleepDisabled": True}},
                fmt=plistlib.FMT_BINARY,
            ))
            pm_plist.chmod(0o644)
            for home in ("mobile", "root"):
                write_plist(
                    mount, home, "com.apple.migration",
                    dict(
                        LastBuildVersion=args.build,
                        LastProductVersion=args.version,
                        LastSystemVersion=args.version,
                        DMUserDataDisposition=dict(SyntheticDidUpgrade=False, buildVersion=args.build),
                    ),
                )
            for home in ("root", "mobile"):
                for pref in ("backboardd", ".GlobalPreferences"):
                    write_plist(
                        mount, home, pref,
                        dict(
                            CAEnableDeepFramebuffer=False,
                            CAEnableFramebufferCompression=False,
                            CAEnableIOSurfaceCompression=False,
                        ),
                    )
        finally:
            subprocess.run(["hdiutil", "detach", device], check=True)

        packed_ramdisk.pack(raw, args.output)
    print(f"pjh110-data-seed: {args.output} ({args.output.stat().st_size} bytes, logical {args.size_mib} MiB)")


if __name__ == "__main__":
    main()
