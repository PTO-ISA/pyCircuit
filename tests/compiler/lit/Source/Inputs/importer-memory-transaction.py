"""Rule Memory access requires a transaction declaration (clocked GFIR).

The structured chain admits a transaction Memory only: a Rule-body receiver
call on a Memory primitive whose call carries no interface is refused by the
clocked analysis of the final link. Python cannot author such a call (the
Source ACIR-to-GFIR lowering always names the interface), so the check is pinned by
editing a correctly linked GFIR package: the write call's interface is
removed, the package manifest digest is recomputed for the edit, and the
final link refuses the package. The untouched package links to a final.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser()
for name in ("repo", "source-compiler", "linker", "emitter", "scratch"):
    parser.add_argument("--" + name, required=True)
args = parser.parse_args()
repo = Path(args.repo).resolve()
scratch = Path(args.scratch).resolve()
scratch.mkdir(parents=True, exist_ok=True)
build = Path(tempfile.mkdtemp(prefix="importer-memory-", dir=scratch))
env = dict(
    os.environ,
    PYTHONPATH=str(repo / "python"),
    PYTHONDONTWRITEBYTECODE="1",
    PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
    PYCIRCUIT_LINKER=args.linker,
    PYCIRCUIT_EMITTER=args.emitter,
)
commands = []
PACKAGE = "importer_memory"

DESIGN = (
    "import pycircuit as ac\n"
    "\n"
    "\n"
    "@ac.module\n"
    "def Store() -> None:\n"
    "    memory = ac.sync_mem[ac.u8](depth=8)\n"
    "\n"
    "    @ac.rule\n"
    "    def access() -> None:\n"
    "        memory.write(0, 1)\n"
)
INTERFACE = 'gfir.call @memory["write"]'
MUTATED = "gfir.call @memory"


def run(command, accepted):
    command = list(map(str, command))
    result = subprocess.run(
        command, env=env, cwd=repo, capture_output=True, text=True, timeout=300
    )
    record = {
        "command": command,
        "exit_status": result.returncode,
        "stdout": result.stdout,
        "stderr": result.stderr,
    }
    commands.append(record)
    (build / "commands.json").write_text(json.dumps(commands, indent=2) + "\n")
    assert "Assertion failed" not in result.stderr, record
    assert "Traceback" not in result.stderr, record
    assert result.returncode == (0 if accepted else 1), record
    return result


def cli(arguments, accepted=True):
    record = run([sys.executable, "-m", "pycircuit.cli", *arguments], accepted)
    if accepted:
        assert record.stdout == "", record
    return record


folder = build / "design"
folder.mkdir()
(folder / "memory.py").write_text(DESIGN)
unit = folder / "unit"
cli(
    [
        "compile",
        "-c",
        folder / "memory.py",
        "--source-root",
        folder,
        "--package-prefix",
        PACKAGE,
        "-o",
        unit,
    ]
)
graph = folder / "graph"
cli(
    [
        "link",
        "--target",
        "gfir",
        unit,
        "--top",
        PACKAGE + ".memory.Store",
        "-o",
        graph,
    ]
)

# Control: the published package links to a final.
control = build / "control.ac"
cli(["link", "--from-gfir", graph, "--target", "final", "-o", control])
assert control.is_file()

# Edit the package: the Rule's Memory write loses its interface name.
mutated = build / "graph-mutated"
shutil.copytree(graph, mutated)
design = mutated / "design.gfir.mlir"
text = design.read_text()
assert text.count(INTERFACE) == 1, "the write call is not unique"
lines = text.replace(INTERFACE, MUTATED, 1).splitlines(keepends=True)
hits = [
    (index, row)
    for index, row in enumerate(lines, start=1)
    if MUTATED + "(" in row
]
assert len(hits) == 1, hits
line, row = hits[0]
column = row.index(MUTATED) + 1
design.write_text("".join(lines))
manifest = json.loads((mutated / "gfir.json").read_text())
manifest["design"]["sha256"] = hashlib.sha256(design.read_bytes()).hexdigest()
(mutated / "gfir.json").write_text(json.dumps(manifest) + "\n")

# The final link runs the clocked analysis and refuses the interfaceless
# receiver call. Its staged directory is private; the operation texts are
# pinned byte for byte.
call = row.strip()
operands = re.match(r"gfir\.call @memory\(([^)]*)\)", call).group(1)
signature = re.search(r": \(([^)]*)\) -> \(\)", call).group(1)
op_error = re.escape(
    f"error: 'gfir.call' op Rule Memory access requires a transaction "
    f"declaration {call}"
)
note = re.escape(
    f'note: see current operation: "gfir.call"({operands}) '
    f"<{{receiver = @memory}}> : ({signature}) -> ()"
)
location = re.escape(f":{line}:{column}: ")
prefix = re.escape(
    "pycircuit link: GFIR refinement failed native verification: "
)
pattern = prefix + r"[^ ]*" + location + op_error + r" \^ [^ ]*" + location + note
record = cli(
    ["link", "--from-gfir", mutated, "--target", "final", "-o", build / "mutated.ac"],
    accepted=False,
)
assert re.fullmatch(pattern + r"\n", record.stderr), record
assert not (build / "mutated.ac").exists()
sys.stdout.write(
    "importer memory transaction: an interfaceless Rule Memory receiver call "
    "is refused by the clocked final link\n"
)
