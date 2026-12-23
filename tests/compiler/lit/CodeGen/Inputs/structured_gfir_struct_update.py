"""Keep ordered Struct assignment in hierarchy GFIR and check the HWIR path."""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path


def exercise(args, out):
    source = args.repo.resolve() / "examples" / "enum_payload_pipeline"
    env = dict(
        os.environ,
        PYTHONPATH=str(args.repo.resolve() / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_OPT=args.opt,
    )

    def run(*command, reject=None):
        argv = list(map(str, command))
        result = subprocess.run(
            argv, env=env, cwd=out, capture_output=True, text=True, timeout=120
        )
        with (out / "commands.jsonl").open("a") as log:
            print(
                json.dumps(
                    {
                        "command": argv,
                        "rc": result.returncode,
                        "stdout": result.stdout,
                        "stderr": result.stderr,
                    }
                ),
                file=log,
            )
        assert result.returncode == (1 if reject else 0), result
        if reject:
            assert reject in result.stderr, result

    def compile_unit(directory, prefix):
        unit = out / (prefix + "-unit")
        run(
            sys.executable,
            "-m",
            "pycircuit.cli",
            "compile",
            "-c",
            directory / "enum_payload_pipeline.py",
            "--source-root",
            directory,
            "--package-prefix",
            "example_enum_payload_pipeline",
            "-o",
            unit,
        )
        return [
            args.linker,
            "--body",
            unit / "enum_payload_pipeline.acir",
            "--header",
            unit / "enum_payload_pipeline.interface.acir",
            "--top",
            "example_enum_payload_pipeline.enum_payload_pipeline.EnumPayloadPipeline",
        ]

    def link(command, name, preserve=True):
        folder = out / name
        extra = ["--preserve-hierarchy"] if preserve else []
        run(*command, *extra, "--output", folder)
        run(args.linker, "--verify-only", "--design", folder)
        return folder / "design.gfir.mlir"

    original = compile_unit(source, "original")
    high = link(original, "hierarchy")
    text = high.read_text()
    assert "ac.source.struct.set" not in text
    assert text.count("gfir.struct.update") == 2, text
    (first,) = re.findall(
        r'(%\w+) = gfir.struct.update (%\w+)\s*\["header", "mode"\]', text
    )
    updated, old = first
    assert re.search(rf'gfir.struct.update {updated}\s*\["matched"\]', text)
    assert re.search(rf'ac.struct.get {old}\["header"\]', text)
    assert not re.search(rf'ac.struct.get {updated}\["header"\]', text)
    repeat = out / "reprinted.mlir"
    run(args.opt, high, "--gfir-verify", "-o", repeat)
    assert repeat.read_text() == text
    print("ACCEPT nested update and original version")

    # The inner Header may still have a reader. Conversely, a Header from
    # a different Packet version cannot be folded into a nested patch.
    def variant(name, statements):
        folder = out / (name + "-source")
        folder.mkdir()
        template = (source / "enum_payload_pipeline.py").read_text()
        start = template.index("    result = item")
        end = template.index("    return result", start)
        body = "".join("    " + line + "\n" for line in statements)
        (folder / "enum_payload_pipeline.py").write_text(
            template[:start] + body + template[end:]
        )
        return link(compile_unit(folder, name), name).read_text()

    shared = variant(
        "shared",
        [
            "result = item",
            "revised = item.header",
            "revised.mode = Mode.RUN",
            "result.header = revised",
            "result.matched = revised.mode == Mode.RUN",
        ],
    )
    (inner,) = re.findall(r'(%\w+) = gfir.struct.update %\w+\s*\["mode"\]', shared)
    assert re.search(rf'ac.struct.get {inner}\["mode"\]', shared)
    assert '["header", "mode"]' in shared
    print("ACCEPT live inner version")

    distinct = variant(
        "distinct",
        [
            "result = item",
            "first = item",
            "first.header.opcode = 5",
            "revised = first.header",
            "revised.mode = Mode.RUN",
            "result.header = revised",
        ],
    )
    assert '["header", "mode"]' not in distinct
    assert re.search(r'gfir.struct.update %\w+\s*\["header"\]', distinct)
    print("ACCEPT distinct source version")

    for label, replacement, reason in (
        ("missing", '["header", "missing"]', "undeclared Struct field"),
        ("type", '["header", "opcode"]', "replacement type does not match"),
        ("empty", "[]", "field path must contain nonempty names"),
    ):
        bad = out / (label + ".mlir")
        bad.write_text(text.replace('["header", "mode"]', replacement, 1))
        run(args.opt, bad, "--gfir-verify", "-o", os.devnull, reject=reason)
        print("REJECT", label)

    legacy = link(original, "closed", preserve=False)
    assert "gfir.struct.update" not in legacy.read_text()
    assert "ac.struct.create" in legacy.read_text()
    run(
        args.opt,
        legacy,
        "--gfir-verify",
        "--gfir-to-hwir",
        "--ac-verify-hardware",
        "-o",
        out / "hardware.mlir",
    )
    print("ACCEPT closed GFIR through HWIR")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--repo", type=Path, required=True)
    parser.add_argument("--out", type=Path)
    for option in ("source-compiler", "linker", "opt"):
        parser.add_argument("--" + option, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error("run without Python optimization")
    if args.out:
        args.out.mkdir(exist_ok=True)
        assert not any(args.out.iterdir()), args.out
        exercise(args, args.out.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="struct-update-") as directory:
            exercise(args, Path(directory))


if __name__ == "__main__":
    main()
