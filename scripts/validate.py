#!/usr/bin/env python3
"""Full validation of CyNodyr, as run before a release:

  1. configure and build everything with warnings as errors (/W4 or -Wall -Wextra -Wpedantic);
  2. run every regression test (each networked test runs on CyTransport::Loopback and on
     CyTransport::Udp, under a simulated lossy link), optionally several times to catch flakiness;
  3. run the four examples on both transports;
  4. install into build/install;
  5. build and run tests/package against the *installed* package only (find_package(CyNodyr));
  6. optionally run the measurements.

    python scripts/validate.py
    python scripts/validate.py --repeat 5 --measure
"""

from __future__ import annotations

import argparse
import os
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build import ROOT, find_cmake, find_cytransport  # noqa: E402

EXAMPLES = ["ClientServerPredictionDemo", "P2pHostMigrationDemo", "DynamicServerMeshingDemo",
            "ServerDatabasePersistenceDemo"]


def run(command: list[str], cwd: Path = ROOT) -> None:
    print("+", " ".join(str(c) for c in command), flush=True)
    result = subprocess.run(command, cwd=cwd, check=False)
    if result.returncode != 0:
        sys.exit(f"FAILED ({result.returncode}): {' '.join(str(c) for c in command)}")


def find_executable(build_dir: Path, config: str, name: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    for candidate in (build_dir / config / f"{name}{suffix}", build_dir / f"{name}{suffix}"):
        if candidate.exists():
            return candidate
    sys.exit(f"executable not found: {name}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default="build/dev")
    parser.add_argument("--config", default="Release")
    parser.add_argument("--cytransport-prefix", default=None)
    parser.add_argument("--generator", default=None)
    parser.add_argument("--repeat", type=int, default=1, help="run the regression tests this many times")
    parser.add_argument("--measure", action="store_true", help="also run the measurements")
    parser.add_argument("--prefix", default=str(ROOT / "build/install"))
    args = parser.parse_args()

    cmake = find_cmake()
    ctest = str(Path(cmake).with_name("ctest.exe" if os.name == "nt" else "ctest"))
    cytransport = find_cytransport(args.cytransport_prefix)
    if cytransport is None:
        sys.exit("CyTransport install not found: pass --cytransport-prefix or set CYTRANSPORT_PREFIX")
    build_dir = (ROOT / args.build_dir).resolve()

    build = [sys.executable, str(ROOT / "scripts/build.py"), "--build-dir", args.build_dir, "--config", args.config,
             "--cytransport-prefix", str(cytransport), "--install", "--prefix", args.prefix]
    if args.generator:
        build += ["--generator", args.generator]
    run(build)

    for iteration in range(args.repeat):
        print(f"--- regression tests, run {iteration + 1}/{args.repeat}", flush=True)
        run([ctest, "--test-dir", str(build_dir), "-C", args.config, "--output-on-failure"])

    for example in EXAMPLES:
        executable = find_executable(build_dir, args.config, f"CyNodyr{example}")
        run([str(executable)])
        if example != "ServerDatabasePersistenceDemo":  # the database example uses no transport
            run([str(executable), "--udp"])

    package_dir = ROOT / "build/package"
    configure = [cmake, "-S", str(ROOT / "tests/package"), "-B", str(package_dir),
                 f"-DCMAKE_PREFIX_PATH={Path(args.prefix).as_posix()};{cytransport.as_posix()}",
                 f"-DCMAKE_BUILD_TYPE={args.config}"]
    if args.generator:
        configure += ["-G", args.generator]
    run(configure)
    run([cmake, "--build", str(package_dir), "--config", args.config])
    run([str(find_executable(package_dir, args.config, "CyNodyrPackageCheck"))])

    if args.measure:
        run([str(find_executable(build_dir, args.config, "CyNodyrMeasurements"))])
    print("\nCyNodyr validation: OK")


if __name__ == "__main__":
    main()
