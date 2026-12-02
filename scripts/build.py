#!/usr/bin/env python3
"""Configure, build and (optionally) test or install CyNodyr.

    python scripts/build.py                 # configure + build (tests, examples, measurements)
    python scripts/build.py --test          # ... then run every regression test
    python scripts/build.py --test Contracts
    python scripts/build.py --install       # ... then install into build/install
    python scripts/build.py --build-dir build/trace --trace  # optional CyInsightLib instrumentation

The normal C++ dependencies are never downloaded: each installed package is found through its --<name>-prefix
option, its <NAME>_PREFIX environment variable, or a sibling checkout (../<Name> or ../../<Name>,
build/install). CyTransport, CySkalyr and CySokl (which CySkalyr's package finds itself).
--trace optionally fetches the pinned CyInsightLib runtime, unless the application or an installed
package already provides it. --cyinsightlib-source selects an offline source checkout.

With --install, CyTransport is installed with CyNodyr: it is built from its source checkout
(--cytransport-source, CYTRANSPORT_SOURCE, or ../CyTransport, ../../CyTransport) into
<build-dir>/../deps/cytransport, installed into --prefix, and CyNodyr is built against that copy.
CyNodyr's public API is written on CyTransport's, so an installed CyNodyr needs it; CySkalyr and
CySokl stay in their own prefixes.
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def find_cmake() -> str:
    found = shutil.which("cmake")
    if found:
        return found
    if os.name == "nt":
        vswhere = Path(os.environ.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
        if vswhere.exists():
            out = subprocess.run([str(vswhere), "-latest", "-products", "*", "-property", "installationPath"],
                                 capture_output=True, text=True, check=False).stdout.strip()
            candidate = Path(out) / "Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
            if out and candidate.exists():
                return str(candidate)
    sys.exit("cmake not found: install CMake 3.24+ or Visual Studio's CMake component")


DEPENDENCIES = ("CyTransport", "CySkalyr", "CySokl")


def find_package_prefix(name: str, explicit: str | None) -> Path | None:
    candidates = [explicit, os.environ.get(f"{name.upper()}_PREFIX"),
                  ROOT.parent / f"{name}/build/install", ROOT.parent.parent / f"{name}/build/install"]
    for candidate in candidates:
        if candidate and (Path(candidate) / f"lib/cmake/{name}/{name}Config.cmake").exists():
            return Path(candidate).resolve()
    return None


def find_cytransport(explicit: str | None) -> Path | None:
    return find_package_prefix("CyTransport", explicit)


def add_prefix_options(parser: argparse.ArgumentParser) -> None:
    for name in DEPENDENCIES:
        parser.add_argument(f"--{name.lower()}-prefix", default=None)
    parser.add_argument("--cytransport-source", default=None,
                        help="CyTransport checkout built and installed with CyNodyr by --install")


def find_cytransport_source(explicit: str | None) -> Path:
    candidates = [explicit, os.environ.get("CYTRANSPORT_SOURCE"), ROOT.parent / "CyTransport",
                  ROOT.parent.parent / "CyTransport"]
    for candidate in candidates:
        if candidate and "project(CyTransport" in _read(Path(candidate) / "CMakeLists.txt"):
            return Path(candidate).resolve()
    sys.exit("CyTransport source not found: pass --cytransport-source or set CYTRANSPORT_SOURCE")


def _read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace") if path.is_file() else ""


def install_cytransport(cmake: str, source: Path, build_dir: Path, prefix: Path, config: str,
                        generator: str | None) -> Path:
    """Builds CyTransport from `source` and installs it into `prefix`; returns that prefix."""
    revision = subprocess.run(["git", "-C", str(source), "describe", "--always", "--dirty"],
                              capture_output=True, text=True, check=False).stdout.strip() or "unknown"
    print(f"--- CyTransport from {source} at {revision}, installed into {prefix}", flush=True)
    configure = [cmake, "-S", str(source), "-B", str(build_dir),
                 f"-DCMAKE_BUILD_TYPE={config}",
                 f"-DCMAKE_INSTALL_PREFIX={prefix.as_posix()}",
                 "-DCYTRANSPORT_INSTALL=ON", "-DCYTRANSPORT_BUILD_LOOPBACK=ON", "-DCYTRANSPORT_BUILD_UDP=ON",
                 "-DCYTRANSPORT_BUILD_CHANNELS=ON", "-DCYTRANSPORT_BUILD_TLS=OFF",
                 "-DCYTRANSPORT_BUILD_TESTS=OFF", "-DCYTRANSPORT_BUILD_EXAMPLES=OFF"]
    if generator:
        configure += ["-G", generator]
    run(configure)
    run([cmake, "--build", str(build_dir), "--config", config, "--parallel"])
    run([cmake, "--install", str(build_dir), "--config", config, "--prefix", str(prefix)])
    return prefix


def find_dependency_prefixes(args: argparse.Namespace) -> list[Path]:
    """The install prefix of every dependency, in DEPENDENCIES order; exits if one is missing."""
    prefixes = []
    for name in DEPENDENCIES:
        prefix = find_package_prefix(name, getattr(args, f"{name.lower()}_prefix"))
        if prefix is None:
            sys.exit(f"{name} install not found: pass --{name.lower()}-prefix or set {name.upper()}_PREFIX")
        prefixes.append(prefix)
    return prefixes


def prefix_path(prefixes: list[Path]) -> str:
    return ";".join(prefix.as_posix() for prefix in prefixes)


def run(command: list[str]) -> None:
    print("+", " ".join(command), flush=True)
    result = subprocess.run(command, cwd=ROOT, check=False)
    if result.returncode != 0:
        sys.exit(result.returncode)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default="build/dev")
    parser.add_argument("--config", default="Release", help="Release (default), RelWithDebInfo or MinSizeRel")
    add_prefix_options(parser)
    parser.add_argument("--generator", default=None, help="CMake generator (default: CMake's own choice)")
    parser.add_argument("--libs-only", action="store_true", help="skip tests, examples and measurements")
    parser.add_argument("--no-werror", action="store_true")
    parser.add_argument("--asan", action="store_true")
    parser.add_argument("--trace", action="store_true", help="instrument only CyNodyr with CyInsightLib")
    parser.add_argument("--cyinsightlib-source", default=None, help="optional offline CyInsightLib source checkout")
    parser.add_argument("--test", nargs="?", const="", default=None, metavar="REGEX",
                        help="run ctest, optionally only the tests matching REGEX")
    parser.add_argument("--install", action="store_true", help="install into --prefix")
    parser.add_argument("--prefix", default=str(ROOT / "build/install"))
    args = parser.parse_args()

    cmake = find_cmake()
    if args.install:
        # The installed CyNodyr carries the CyTransport it was built and tested against.
        install_cytransport(cmake, find_cytransport_source(args.cytransport_source),
                            (ROOT / args.build_dir).resolve().parent / "deps/cytransport", Path(args.prefix).resolve(),
                            args.config, args.generator)
        args.cytransport_prefix = str(Path(args.prefix).resolve())
    prefixes = find_dependency_prefixes(args)

    extras = "OFF" if args.libs_only else "ON"
    configure = [cmake, "-S", str(ROOT), "-B", args.build_dir,
                 f"-DCMAKE_PREFIX_PATH={prefix_path(prefixes)}",
                 # Explicit, so that a build directory configured earlier does not keep another copy.
                 f"-DCyTransport_DIR={(prefixes[0] / 'lib/cmake/CyTransport').as_posix()}",
                 f"-DCMAKE_BUILD_TYPE={args.config}",
                 f"-DCMAKE_INSTALL_PREFIX={Path(args.prefix).as_posix()}",
                 f"-DCYNODYR_BUILD_TESTS={extras}",
                 f"-DCYNODYR_BUILD_EXAMPLES={extras}",
                 f"-DCYNODYR_BUILD_MEASUREMENTS={extras}",
                 f"-DCYNODYR_WARNINGS_AS_ERRORS={'OFF' if args.no_werror else 'ON'}",
                 f"-DCYNODYR_SANITIZE_ADDRESS={'ON' if args.asan else 'OFF'}",
                 f"-DCYNODYR_TRACE={'ON' if args.trace else 'OFF'}"]
    if args.cyinsightlib_source:
        configure += [f"-DFETCHCONTENT_SOURCE_DIR_CYINSIGHTLIB={Path(args.cyinsightlib_source).resolve().as_posix()}"]
    if args.generator:
        configure += ["-G", args.generator]
    run(configure)
    run([cmake, "--build", args.build_dir, "--config", args.config, "--parallel"])

    if args.test is not None:
        ctest = str(Path(cmake).with_name("ctest.exe" if os.name == "nt" else "ctest"))
        command = [ctest, "--test-dir", args.build_dir, "-C", args.config, "--output-on-failure"]
        if args.test:
            command += ["-R", args.test]
        run(command)
    if args.install:
        run([cmake, "--install", args.build_dir, "--config", args.config, "--prefix", args.prefix])


if __name__ == "__main__":
    main()
