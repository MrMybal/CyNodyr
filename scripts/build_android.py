#!/usr/bin/env python3
"""Cross-compile the CyNodyr libraries for Android with the NDK.

    python scripts/build_android.py --cytransport-prefix <CyTransport Android install> [--abi arm64-v8a]

Needs ANDROID_NDK_HOME (or --ndk), Ninja, and CyTransport, CySkalyr and CySokl installs built for the
same ABI with the same NDK: CyNodyr downloads nothing and vendors nothing. CySkalyr and CySokl default
to the sibling checkouts' build/install-android-<abi> (static: one CySokl copy per process). Tests and examples are not built: they need
CyTransport::Loopback and CyTransport::Udp for the target, and a device to run on.
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build import ROOT, find_cmake  # noqa: E402


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--ndk", default=os.environ.get("ANDROID_NDK_HOME"))
    parser.add_argument("--abi", default="arm64-v8a")
    parser.add_argument("--platform", default="android-24")
    parser.add_argument("--cytransport-prefix", default=os.environ.get("CYTRANSPORT_ANDROID_PREFIX"))
    parser.add_argument("--cyskalyr-prefix", default=os.environ.get("CYSKALYR_ANDROID_PREFIX"))
    parser.add_argument("--cysokl-prefix", default=os.environ.get("CYSOKL_ANDROID_PREFIX"))
    parser.add_argument("--install", action="store_true")
    args = parser.parse_args()

    if not args.ndk or not (Path(args.ndk) / "build/cmake/android.toolchain.cmake").exists():
        sys.exit("Android NDK not found: set ANDROID_NDK_HOME or pass --ndk")
    if not args.cytransport_prefix or not (
            Path(args.cytransport_prefix) / "lib/cmake/CyTransport/CyTransportConfig.cmake").exists():
        sys.exit("pass --cytransport-prefix: a CyTransport install built for Android with the same ABI")
    roots = []
    for name in ("CyTransport", "CySkalyr", "CySokl"):
        given = getattr(args, f"{name.lower()}_prefix") or ROOT.parent / f"{name}/build/install-android-{args.abi}"
        if not (Path(given) / f"lib/cmake/{name}/{name}Config.cmake").exists():
            sys.exit(f"{name} for Android not found at {given}: pass --{name.lower()}-prefix")
        roots.append(Path(given).resolve().as_posix())

    cmake = find_cmake()
    build_dir = ROOT / f"build/android-{args.abi}"
    prefix = ROOT / f"build/install-android-{args.abi}"
    commands = [
        [cmake, "-S", str(ROOT), "-B", str(build_dir), "-G", "Ninja",
         f"-DCMAKE_TOOLCHAIN_FILE={Path(args.ndk).as_posix()}/build/cmake/android.toolchain.cmake",
         f"-DANDROID_ABI={args.abi}", f"-DANDROID_PLATFORM={args.platform}", "-DCMAKE_BUILD_TYPE=Release",
         # The NDK toolchain only searches its sysroot: the dependency installs are added to it.
         f"-DCMAKE_FIND_ROOT_PATH={';'.join(roots)}",
         f"-DCMAKE_INSTALL_PREFIX={prefix.as_posix()}", "-DCYNODYR_WARNINGS_AS_ERRORS=ON"],
        [cmake, "--build", str(build_dir), "--parallel"],
    ]
    if args.install:
        commands.append([cmake, "--install", str(build_dir)])
    for command in commands:
        print("+", " ".join(command), flush=True)
        result = subprocess.run(command, cwd=ROOT, check=False)
        if result.returncode != 0:
            sys.exit(result.returncode)


if __name__ == "__main__":
    main()
