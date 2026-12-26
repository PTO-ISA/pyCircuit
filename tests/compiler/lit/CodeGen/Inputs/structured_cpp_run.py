"""Build a split-file model against the GFSIM runtime, run it, print its events.

  structured_cpp_run.py --cxx CXX --include DIR --runtime LIB --dir DIR
                         --cycles N (--json X.json | --single VIEW.cpp)

With --json the bundle is unpacked into DIR first. The model sources become a
static library; the driver is compiled on its own and linked against that
library and the runtime. With --single the concatenated view is compiled
without -I DIR, which proves that it carries the definitions it uses.

Warnings are errors for the generated model code. The model writes its events
to standard output ("--events -"), because the runtime refuses to overwrite an
events file and lit keeps its temporary directory between runs.
"""

import argparse
import pathlib
import shlex
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("--cxx", required=True)
parser.add_argument("--include", required=True)
parser.add_argument("--runtime", required=True)
parser.add_argument("--dir", required=True)
parser.add_argument("--cycles", type=int, required=True)
parser.add_argument("--json")
parser.add_argument("--single")
arguments = parser.parse_args()
root = pathlib.Path(arguments.dir)
warnings = ["-Wall", "-Wextra", "-Wpedantic", "-Wshadow", "-Werror"]


def run(command):
    subprocess.run(command, check=True)


if arguments.json:
    run(
        [
            sys.executable,
            str(pathlib.Path(__file__).with_name("unpack_bundle.py")),
            arguments.json,
            str(root),
        ]
    )
build = root / "build"
build.mkdir(exist_ok=True)
objects = []
if arguments.single:
    # No -I here on purpose: the view must be complete by itself.
    run(
        [
            arguments.cxx,
            "-std=c++20",
            "-O2",
            *warnings,
            "-isystem",
            arguments.include,
            "-c",
            arguments.single,
            "-o",
            str(build / "view.o"),
        ]
    )
    objects.append(build / "view.o")
else:
    sources = [
        shlex.split(line)[0]
        for line in (root / "sources.rsp").read_text().splitlines()
        if line.strip()
    ]
    for index, source in enumerate(sources):
        objects.append(build / f"model-{index}.o")
        run(
            [
                arguments.cxx,
                "-std=c++20",
                "-O2",
                *warnings,
                "-isystem",
                arguments.include,
                "-I",
                str(root),
                "-c",
                source,
                "-o",
                str(objects[-1]),
            ]
        )
    library = build / "libmodel.a"
    run(
        [
            subprocess.check_output(
                [arguments.cxx, "--print-prog-name=ar"], text=True
            ).strip(),
            "rcs",
            str(library),
            *map(str, objects),
        ]
    )
    objects = [library]
executable = build / "pycircuit_sim"
run(
    [
        arguments.cxx,
        "-std=c++20",
        "-O2",
        *warnings,
        "-isystem",
        arguments.include,
        "-I",
        str(root),
        "-c",
        str(root / "simulation_main.cpp"),
        "-o",
        str(build / "main.o"),
    ]
)
run(
    [
        arguments.cxx,
        str(build / "main.o"),
        *map(str, objects),
        arguments.runtime,
        "-pthread",
        "-o",
        str(executable),
    ]
)
# The runtime refuses to overwrite an events file, and lit keeps %t between
# runs of one test, so the model writes its events to standard output here.
events = subprocess.run(
    [str(executable), "--cycles", str(arguments.cycles), "--events", "-"],
    check=True,
    capture_output=True,
    text=True,
)
sys.stdout.write(events.stdout)
