#!/usr/bin/env python3
"""Publish both public preview bundles from one final snapshot."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [
    str(ROOT / "python"),
]

from pycircuit._driver import _validate_published_program  # noqa: E402
from pycircuit._emit import _validate_emitted_bundle  # noqa: E402
from pycircuit._native_verify import verify_program_owner  # noqa: E402
from pycircuit._publication import (  # noqa: E402
    _paths_for,
    _publication_owner_generated,
    _publish_directory,
    _read_journal,
    _read_published,
    _require_initialized_control,
    _validate_control,
)
from pycircuit._publication_fs import _PublicationFileSystem  # noqa: E402
from pycircuit._source_capture import _read_stable_file_bytes  # noqa: E402


def final_snapshot(path: Path) -> bytes:
    filesystem = _PublicationFileSystem()
    path = filesystem.absolute(path)
    filesystem.assert_no_symlink_chain(path)
    paths = _paths_for(path, filesystem)
    while filesystem.kind(paths.control) is None:
        try:
            filesystem.require_kind(path, "file")
            snapshot = _read_stable_file_bytes(path)
        except (OSError, ValueError, RuntimeError):
            if filesystem.kind(paths.control) is None:
                raise
            break
        # A publisher may have bootstrapped management during the read.
        # Discard that snapshot and enter the managed recovery/lock path.
        if filesystem.kind(paths.control) is None:
            return snapshot
    filesystem.require_kind(paths.control, "directory")
    filesystem.require_kind(paths.lock, "file")
    with filesystem.lock(paths.lock, shared=True):
        _validate_control(paths, filesystem, cleanup_temporary=False)
        journal = _read_journal(paths, filesystem, cleanup_temporary=False)
        owner = journal["owner"] if journal else verify_program_owner(path)
    if owner["kind"] != "program":
        raise ValueError("preview input is not a managed final design")
    return _read_published(
        path,
        owner=owner,
        stable_validate=_validate_published_program,
        recovery_validate=_validate_published_program,
        read=_read_stable_file_bytes,
        filesystem=filesystem,
    )


def materialize(final: Path, output: Path, helper: Path) -> None:
    snapshot = final_snapshot(final)
    filesystem = _PublicationFileSystem()
    output = filesystem.absolute(output)
    filesystem.assert_no_symlink_chain(output)
    targets = ("cpp", "verilog")
    for target in targets:
        destination = output / target
        if destination.exists() or destination.is_symlink():
            _require_initialized_control(
                _paths_for(destination, filesystem), filesystem
            )

    with tempfile.TemporaryDirectory(prefix="pycircuit-preview-") as temporary:
        staged = Path(temporary)
        saved = staged / "design.ac"
        saved.write_bytes(snapshot)
        environment = os.environ.copy()
        environment["PYCIRCUIT_EMITTER"] = str(helper.resolve())
        environment["PYTHONPATH"] = os.pathsep.join(
            value
            for value in (str(ROOT / "python"), environment.get("PYTHONPATH"))
            if value
        )
        # Emit and validate both targets before replacing either preview.
        for target in targets:
            emitted = subprocess.run(
                [
                    sys.executable,
                    "-m",
                    "pycircuit.cli",
                    "emit",
                    str(saved),
                    "--target",
                    target,
                    "-o",
                    str(staged / target),
                ],
                capture_output=True,
                text=True,
                check=False,
                env=environment,
            )
            if emitted.returncode:
                raise ValueError(
                    emitted.stderr.strip() or "native preview emission failed"
                )

        output.mkdir(parents=True, exist_ok=True)
        for target in targets:
            bundle = staged / target
            receipt = json.loads(
                (bundle / "generated.json").read_text(encoding="utf-8")
            )
            owner = _publication_owner_generated(
                **receipt["entry_source"],
                definition=receipt["entry"]["definition"],
                target=target,
            )

            def build(stage: Path, bundle: Path = bundle) -> None:
                shutil.copytree(bundle, stage, dirs_exist_ok=True)

            _publish_directory(
                output / target,
                owner=owner,
                build=build,
                validate=_validate_emitted_bundle,
                replace=True,
            )


def main() -> int:
    if len(sys.argv) != 4:
        print(
            "usage: materialize_source_preview.py FINAL OUTPUT NATIVE_HELPER",
            file=sys.stderr,
        )
        return 2
    try:
        materialize(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
    except Exception as error:
        print(f"migration preview: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
