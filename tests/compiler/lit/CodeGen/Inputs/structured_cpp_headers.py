"""Compile every generated header on its own, before anything else is included.

  structured_cpp_headers.py CXX INCLUDE DIR

A header that needs another translation unit to include its dependencies first
is a defect of the emitter, so each one becomes a tiny program of its own.
"""

import pathlib
import subprocess
import sys

cxx, include, root = sys.argv[1:4]
root = pathlib.Path(root)
flags = [
    "-std=c++20",
    "-Wall",
    "-Wextra",
    "-Wpedantic",
    "-Wshadow",
    "-Werror",
    "-fsyntax-only",
    "-isystem",
    include,
    "-I",
    root,
]
headers = sorted(root.rglob("*.hpp"))
if not headers:
    raise SystemExit("no generated header found")
for index, header in enumerate(headers):
    unit = root / f"standalone-{index}.cpp"
    unit.write_text(
        f'#include "{header.relative_to(root).as_posix()}"\n'
        "int main() { return 0; }\n"
    )
    subprocess.run([cxx, *flags, str(unit)], check=True)
print(f"{len(headers)} headers compile on their own")
