#!/usr/bin/env python3
"""Use the installed CMake package from an unrelated consumer after moving it."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


CONSUMER = r"""cmake_minimum_required(VERSION 3.16)
project(consumer LANGUAGES CXX)
find_package(excheck CONFIG REQUIRED)
add_executable(consumer api.cpp)
target_link_libraries(consumer PRIVATE excheck::contracts)
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/installed-$<CONFIG>.txt"
     CONTENT "$<TARGET_FILE:excheck::excheck>\n${excheck_CONFIG}\n$<JOIN:$<TARGET_PROPERTY:excheck::contracts,INTERFACE_INCLUDE_DIRECTORIES>,\n>\n")
"""

SOURCE = """#include <excheck/throws.hpp>
struct Expected {};
struct Unexpected {};
EXCHECK(Expected) void good() { throw Expected{}; }
EXCHECK(Expected) void bad() { throw Unexpected{}; }
int main() noexcept { return 0; }
"""


def main(cmake, project_build, config, compiler):
    config_args = ["--config", config] if config else []
    with tempfile.TemporaryDirectory() as work:
        root = Path(work).resolve()
        stage = root / "initial prefix"
        prefix = root / "relocated prefix"
        source = root / "consumer"
        build = root / "build"
        env = os.environ.copy()
        env.pop("DESTDIR", None)
        if os.name == "posix":
            # Keep even absolute install destinations inside this test's image.
            env["DESTDIR"] = str(root / "image")
        subprocess.run([cmake, "--install", project_build, "--prefix", stage, *config_args], env=env, check=True)
        if "DESTDIR" in env:
            stage = Path(env["DESTDIR"]) / stage.relative_to(stage.anchor)
        stage.rename(prefix)
        source.mkdir()
        (source / "CMakeLists.txt").write_text(CONSUMER, encoding="utf-8")
        (source / "api.cpp").write_text(SOURCE, encoding="utf-8")
        subprocess.run([cmake, "-S", source, "-B", build, f"-DCMAKE_PREFIX_PATH={prefix}",
                        f"-DCMAKE_CXX_COMPILER={compiler}", f"-DCMAKE_BUILD_TYPE={config}",
                        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"], check=True)
        subprocess.run([cmake, "--build", build, *config_args], check=True)

        manifest = build / f"installed-{config}.txt"
        binary, package, *includes = map(Path, manifest.read_text(encoding="utf-8").splitlines())
        for path in (binary, package, *includes):
            path.resolve().relative_to(prefix)  # Reject paths to the build tree or another installation.
        extra = shlex.split(os.environ.get("EXCHECK_TEST_CLANG_FLAGS", ""))
        if (build / "compile_commands.json").is_file():
            args = ["-p", build]
        else:
            args = ["api.cpp"]
            extra.extend("-I" + str(path) for path in includes)
        result = subprocess.run([binary, *args, "--", *extra], cwd=source, text=True, capture_output=True)
        errors = [line for line in result.stderr.splitlines() if ": error:" in line]
        if (result.returncode != 1 or len(errors) != 1 or
                "[EX002] bad does not cover Unexpected" not in errors[0] or
                "note: throw Unexpected" not in result.stderr):
            raise RuntimeError(f"Unexpected installed analyzer result ({result.returncode})\n{result.stderr}")


if __name__ == "__main__":
    main(*sys.argv[1:])
