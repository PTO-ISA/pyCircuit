"""Unpack emitter artifacts; expected DUT values stay in independent harnesses."""

import json
import pathlib
import shlex
import sys

bundle = json.loads(pathlib.Path(sys.argv[1]).read_text())
root = pathlib.Path(sys.argv[2])
root.mkdir(parents=True, exist_ok=True)


def write(name, text):
    if text is None:
        return
    path = pathlib.PurePosixPath(name)
    if path.is_absolute() or ".." in path.parts:
        raise ValueError("artifact path escapes test directory")
    dest = root / path
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(text)


for key, name in (
    ("support_header", bundle.get("support_path", "pycircuit_support.hpp")),
    ("system_header", bundle.get("system_header_path", "pycircuit_system.hpp")),
    ("system_source", bundle.get("system_source_path", "system.cpp")),
    ("simulation_main", "simulation_main.cpp"),
    ("simulation_config", "config.json"),
):
    if key in bundle:
        write(name, bundle[key])
if "rtl_core" in bundle:
    write("design_top.sv", bundle["rtl_core"])
sources = []
for group in bundle.get("source_groups", []):
    if "files" in group:
        # Split-file layout: one source owner may own several generated files.
        for entry in group["files"]:
            write(entry["path"], entry["text"])
            if entry["kind"] == "source":
                sources.append(str(root / entry["path"]))
        continue
    write(group["header_path"], group["header"])
    if group.get("source_path"):
        write(group["source_path"], group["implementation"])
        sources.append(str(root / group["source_path"]))
for group in bundle.get("rtl_source_groups", []):
    write(group["path"], group["text"])
if "system_source" in bundle:
    # The system adapter defines the entry the simulation main calls.
    sources.append(str(root / bundle.get("system_source_path", "system.cpp")))

if "compile_order" in bundle:
    # The emitter states the compile order itself: the order it registered the
    # files, which is the definition order. The groups above are only where
    # the files come from and may list them in another order. The list must
    # name every implementation exactly once.
    order = bundle["compile_order"]
    if not isinstance(order, list) or not all(isinstance(path, str) for path in order):
        raise ValueError("compile_order must be an array of paths")
    listed = {str(root / path) for path in order}
    if len(listed) != len(order) or listed != set(sources):
        raise ValueError("compile_order does not name the emitted sources once each")
    sources = [str(root / path) for path in order]

(root / "sources.rsp").write_text(
    "\n".join(shlex.quote(path) for path in sources) + "\n"
)
