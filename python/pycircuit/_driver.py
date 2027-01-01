"""Public driver commands for pycircuit source compilation and emission.

The driver only orchestrates. It captures one stable source snapshot, hands
explicit inputs to a private repo-local helper, and publishes the verified
result under the shared publication protocol. It parses no MLIR, guesses no
imports, and selects no second semantic chain.
"""

from __future__ import annotations

import functools
import json
import re
import shutil
import subprocess
import tempfile
from collections.abc import Mapping, Sequence
from pathlib import Path

from . import _native_verify
from ._publication import (
    _paths_conflict,
    _paths_for,
    _publication_lock_set,
    _publication_owner_program,
    _PublicationError,
    _PublicationFileSystem,
    _PublicationInput,
    _PublicationLocks,
    _PublicationOutput,
    _PublicationResult,
    _publish_directory,
    _publish_file,
    _read_journal,
    _require_initialized_control,
    _validate_control,
)
from ._publication_fs import _PublicationFileSystemError
from ._source_capture import _read_stable_file_bytes
from ._source_compile import _compile_source_unit, _SourceCompileResult
from ._source_unit_files import (
    _discover_source_unit_owner,
    _read_full_source_unit,
    _reject_duplicate_keys,
    _validate_full_source_unit,
)

# Each entry names the bundled executable and the environment override a
# development tree uses when the toolchain bundle is not installed.
_HELPERS: dict[str, tuple[str, str]] = _native_verify._HELPERS


class _DriverError(RuntimeError):
    """A public driver command could not be carried out."""


def _native_helper(kind: str) -> Path:
    """Resolve one private native helper, or fail with the exact override."""

    return _native_verify.native_helper(kind)


def _require_published_unit(directory: str | Path, *, role: str) -> Path:
    """Accept a unit directory, including one whose transaction is unfinished.

    A unit whose last publication did not finish has no receipt at its
    destination yet, because the old target was moved aside. That is a
    legitimate managed state: discovery reads the validated journal owner and the
    lock set recovers the unit, so the preflight must not report it missing.
    """

    path = Path(directory)
    if path.is_dir() and (path / "unit.json").is_file():
        return path
    if _managed_transaction_exists(path):
        return path
    if not path.is_dir():
        raise _DriverError(f"{role} is not a directory: {path}")
    raise _DriverError(f"{role} is not a published source unit (no unit.json): {path}")


def _managed_transaction_exists(path: Path) -> bool:
    filesystem = _PublicationFileSystem()
    if not path.parent.is_dir():
        return False
    try:
        paths = _paths_for(path, filesystem)
    except (_PublicationError, _PublicationFileSystemError):
        return False
    return filesystem.kind(paths.control) == "directory"


def compile_command(
    *,
    source: str | Path,
    source_root: str | Path,
    output: str | Path,
    package_prefix: str = "",
    interface_units: Sequence[str | Path] = (),
    replace: bool = False,
) -> _SourceCompileResult:
    """``pycircuit compile``: one source into one published source unit."""

    for unit in interface_units:
        _require_published_unit(unit, role="compile interface unit")
    return _compile_source_unit(
        source,
        source_root=source_root,
        package=package_prefix,
        native_compiler=_native_helper("source-unit"),
        output=output,
        interface_units=tuple(interface_units),
        replace=replace,
    )


def _read_parameter_bindings(parameters: str | Path | None) -> list[dict[str, str]]:
    """Read one stable, closed-schema snapshot of named Integer overrides."""
    if parameters is None:
        return []
    try:
        text = _read_stable_file_bytes(Path(parameters)).decode("utf-8")
        value = json.loads(text, object_pairs_hook=_reject_duplicate_keys)
    except (OSError, UnicodeDecodeError, ValueError) as error:
        raise _DriverError(
            f"parameter bindings are not stable strict JSON: {error}"
        ) from error
    if type(value) is not list:
        raise _DriverError("parameter bindings must be a JSON array")
    names: set[str] = set()
    for entry in value:
        if type(entry) is not dict or set(entry) != {"name", "value"}:
            raise _DriverError("each parameter binding requires exactly name and value")
        name, number = entry["name"], entry["value"]
        if type(name) is not str or not name or name in names:
            raise _DriverError("parameter binding names must be nonempty and unique")
        if type(number) is not str or re.fullmatch(r"0|-?[1-9][0-9]*", number) is None:
            raise _DriverError(
                "parameter values must be canonical signed decimal strings"
            )
        names.add(name)
    return value


def _program_owner_from_report(report: object) -> dict[str, object]:
    """Turn the private entry-owner report into a publication owner."""

    if type(report) is not dict or set(report) != {"source", "definition"}:
        raise _DriverError("link helper entry owner report is not closed")
    source = report["source"]
    if type(source) is not dict or set(source) != {"package", "path"}:
        raise _DriverError("link helper entry owner report has no source owner")
    package = source["package"]
    path = source["path"]
    definition = report["definition"]
    if type(package) is not str or type(path) is not str or type(definition) is not str:
        raise _DriverError("link helper entry owner report is not textual")
    return _publication_owner_program(package=package, path=path, definition=definition)


def _validate_published_program(
    path: Path, owner: Mapping[str, object], *, require_final: bool = False
) -> None:
    """Publication callback validating one linked program artifact.

    The protocol calls this for the existing artifact before ``--replace``, for
    the new staging file, for the installed target and during recovery, each time
    with the owner that step is about: the request's owner when replacing, the
    journal's own owner when recovering. The artifact is judged by the shared
    native verifier, and its verified root owner must equal that owner exactly.
    """

    if not path.is_file() or path.is_symlink():
        raise _PublicationError("published program is not a regular file")
    try:
        text = path.read_text(encoding="utf-8")
    except UnicodeDecodeError as error:
        # An undecodable target is corruption, and must report in that family
        # rather than through the protocol's generic validation wrapper.
        raise _PublicationError("published program is not UTF-8 text") from error
    if not text.strip():
        raise _PublicationError("published program is empty")
    actual = _native_verify.verify_program_owner(path, require_final=require_final)
    if actual != dict(owner):
        raise _PublicationError("published program owner does not match")


_STRUCTURED_PROGRAM_FILES = ("design.gfir.mlir", "gfir.json")
_validate_structured_final = functools.partial(
    _validate_published_program, require_final=True
)


def _check_structured_program_files(path: Path, fs: _PublicationFileSystem) -> None:
    fs.assert_no_symlink_chain(path)
    fs.require_kind(path, "directory")
    if {entry.name for entry in path.iterdir()} != set(_STRUCTURED_PROGRAM_FILES):
        raise _PublicationError("GFIR program file set is not closed")
    for name in _STRUCTURED_PROGRAM_FILES:
        fs.require_kind(path / name, "file")


def _validate_structured_program(path: Path, owner: Mapping[str, object]) -> None:
    _check_structured_program_files(path, _PublicationFileSystem())
    actual = _native_verify.verify_structured_program_owner(path)
    if actual != dict(owner):
        raise _PublicationError("GFIR program owner does not match")


def _publish_structured_final(
    package: Path,
    scratch: Path,
    destination: Path,
    owner: Mapping[str, object],
    *,
    replace: bool,
    locks: _PublicationLocks,
) -> _PublicationResult:
    final = scratch / "final.ac"
    # Refine the same private file that passed the GFIR manifest check.
    _native_verify._run(
        [
            str(_native_helper("optimizer")),
            str(package / "design.gfir.mlir"),
            "--gfir-to-hwir",
            "--ac-verify-hardware",
            "-o",
            str(final),
        ],
        "GFIR refinement",
    )
    locks.filesystem.require_kind(final, "file")

    def build(stage: Path) -> None:
        shutil.copyfile(final, stage)

    return _publish_file(
        destination,
        owner={**owner, "kind": "program"},
        build=build,
        validate=_validate_structured_final,
        replace=replace,
        locks=locks,
    )


def _link_from_gfir(
    package: str | Path,
    *,
    output: str | Path | None,
    replace: bool,
    filesystem: _PublicationFileSystem | None,
) -> _PublicationResult:
    fs = filesystem or _PublicationFileSystem()
    source = _paths_for(package, fs)
    owner: dict[str, object] | None = None
    if fs.kind(source.control) is not None:
        _require_initialized_control(source, fs)
        with fs.lock(source.lock, shared=True):
            _validate_control(source, fs, cleanup_temporary=False)
            journal = _read_journal(source, fs, cleanup_temporary=False)
            if journal is not None:
                owner = journal["owner"]
                if owner["kind"] != "structured-program":
                    raise _PublicationError(
                        "managed GFIR has a different artifact kind"
                    )
            else:
                _check_structured_program_files(source.destination, fs)
                owner = _native_verify.verify_structured_program_owner(
                    source.destination
                )

    destination = fs.absolute(output) if output is not None else None
    outputs = []
    if destination is not None:
        target = _paths_for(destination, fs)
        for left in (source.destination, source.control):
            for right in (target.destination, target.control):
                if _paths_conflict(left, right):
                    raise _PublicationError("GFIR input and publication output overlap")
        if replace and fs.kind(destination) is not None:
            _require_initialized_control(target, fs)
        outputs.append(_PublicationOutput(destination, _validate_structured_final))

    def validate_input(path: Path, _owner: Mapping[str, object]) -> None:
        _check_structured_program_files(path, fs)

    inputs = (
        [
            _PublicationInput(
                source.destination, owner, validate_input, _validate_structured_program
            )
        ]
        if owner is not None
        else []
    )
    with tempfile.TemporaryDirectory(prefix="pycircuit-gfir-link-") as scratch_name:
        scratch = Path(scratch_name).resolve()
        snapshot = scratch / "gfir"

        def capture(path: Path) -> None:
            _check_structured_program_files(path, fs)
            snapshot.mkdir()
            for name in _STRUCTURED_PROGRAM_FILES:
                (snapshot / name).write_bytes(_read_stable_file_bytes(path / name))

        with _publication_lock_set(
            inputs=inputs, outputs=outputs, filesystem=fs
        ) as locks:
            if owner is not None:
                locks.snapshot(source.destination, capture)
            else:
                if fs.kind(source.control) is not None:
                    raise _PublicationError(
                        "GFIR controls appeared before portable snapshot"
                    )
                capture(source.destination)
                if fs.kind(source.control) is not None:
                    raise _PublicationError(
                        "GFIR controls appeared while capturing portable snapshot"
                    )
            actual = _native_verify.verify_structured_program_owner(snapshot)
            if owner is not None and actual != owner:
                raise _PublicationError("GFIR owner changed while capturing")
            if destination is None:
                return _PublicationResult(committed=False)
            return _publish_structured_final(
                snapshot, scratch, destination, actual, replace=replace, locks=locks
            )


def _link_structured(
    units: Sequence[str | Path],
    *,
    top: str,
    output: str | Path,
    target: str,
    reset_semantics: str,
    execution: str | None,
    parameters: str | Path | None,
    preserve_hierarchy: bool,
    replace: bool,
    filesystem: _PublicationFileSystem | None,
) -> _PublicationResult:
    """Publish one closed ACIR unit set as a GFIR directory or final HWIR file."""

    if reset_semantics not in ("strict", "if_one"):
        raise _DriverError("reset semantics must be strict or if_one")
    parameter_bindings = _read_parameter_bindings(parameters)
    fs = filesystem or _PublicationFileSystem()
    destination = Path(output)
    validate_output = (
        _validate_structured_final
        if target == "final"
        else _validate_structured_program
    )
    inputs: list[_PublicationInput] = []
    directories: dict[tuple[str, str], Path] = {}
    owners: dict[tuple[str, str], dict[str, object]] = {}
    for unit in units:
        directory = _require_published_unit(unit, role="structured link unit")
        owner = _discover_source_unit_owner(directory)
        declared = owner["source"]
        assert isinstance(declared, dict)
        key = (str(declared["package"]), str(declared["path"]))
        if key in directories:
            raise _DriverError("two link units declare the same source")
        directories[key] = directory
        owners[key] = owner
        inputs.append(
            _PublicationInput(
                destination=directory,
                owner=owner,
                stable_validate=_validate_full_source_unit,
                recovery_validate=_validate_full_source_unit,
            )
        )
    if not inputs:
        raise _DriverError("structured link requires at least one unit")
    if replace and (destination.exists() or destination.is_symlink()):
        _require_initialized_control(_paths_for(destination, fs), fs)

    scratch = Path(tempfile.mkdtemp(prefix="pycircuit-structured-link-")).resolve()
    try:
        with _publication_lock_set(
            inputs=inputs,
            outputs=[_PublicationOutput(destination, validate_output)],
            filesystem=fs,
        ) as locks:
            command = [
                str(_native_helper("design")),
                "--reset-semantics",
                reset_semantics,
            ]
            if preserve_hierarchy:
                command.append("--preserve-hierarchy")
            if execution is not None:
                command += ["--execution", execution]
            if parameter_bindings:
                parameter_snapshot = scratch / "parameters.json"
                parameter_snapshot.write_text(
                    json.dumps(parameter_bindings), encoding="utf-8"
                )
                command += ["--parameters", str(parameter_snapshot)]
            for index, key in enumerate(sorted(directories)):
                view = locks.snapshot(
                    directories[key],
                    functools.partial(
                        _read_full_source_unit, owner=owners[key], filesystem=fs
                    ),
                )
                body = scratch / f"{index}.body.acir"
                header = scratch / f"{index}.interface.acir"
                body.write_text(view.body, encoding="utf-8")
                header.write_text(view.interface, encoding="utf-8")
                command += ["--body", str(body), "--header", str(header)]
            program = scratch / "gfir"
            command += ["--top", top, "--output", str(program)]
            completed = subprocess.run(
                command, text=True, capture_output=True, check=False
            )
            if completed.returncode != 0:
                detail = _native_verify._native_failure_detail(completed)
                raise _DriverError(f"native GFIR link rejected the unit set: {detail}")
            _check_structured_program_files(program, fs)
            owner = _native_verify.verify_structured_program_owner(program)
            if target == "final":
                return _publish_structured_final(
                    program, scratch, destination, owner, replace=replace, locks=locks
                )

            def build(stage: Path) -> None:
                for name in _STRUCTURED_PROGRAM_FILES:
                    shutil.copyfile(program / name, stage / name)

            return _publish_directory(
                destination,
                owner=owner,
                build=build,
                validate=validate_output,
                replace=replace,
                filesystem=fs,
                locks=locks,
            )
    finally:
        shutil.rmtree(scratch, ignore_errors=True)


def link_command(
    *,
    units: Sequence[str | Path] = (),
    top: str | None = None,
    output: str | Path | None = None,
    parameters: str | Path | None = None,
    reset_semantics: str | None = None,
    execution: str | None = None,
    target: str | None = None,
    from_gfir: str | Path | None = None,
    verify_only: bool = False,
    preserve_hierarchy: bool = False,
    replace: bool = False,
    filesystem: _PublicationFileSystem | None = None,
) -> _PublicationResult:
    """``pycircuit link``: one closed unit set into one published program.

    ``filesystem`` exists so a test can drive the real publication fault hooks,
    exactly as the private per-source entry already allows.
    """

    if execution not in (None, "timing", "functional"):
        raise _DriverError("execution requires timing or functional")
    if from_gfir is not None:
        if preserve_hierarchy:
            raise _DriverError("--from-gfir forbids --preserve-hierarchy")
        if (
            units
            or top is not None
            or parameters is not None
            or reset_semantics is not None
            or execution is not None
        ):
            raise _DriverError("--from-gfir forbids units and rebinding options")
        if verify_only:
            if output is not None or target is not None or replace:
                raise _DriverError(
                    "--verify-only forbids output and transformation options"
                )
        elif target != "final" or output is None:
            raise _DriverError("--from-gfir refinement requires --target final and -o")
        return _link_from_gfir(
            from_gfir, output=output, replace=replace, filesystem=filesystem
        )
    if verify_only:
        raise _DriverError("--verify-only requires --from-gfir")
    if target not in (None, "gfir", "final"):
        raise _DriverError("structured link target must be gfir or final")
    if preserve_hierarchy and target != "gfir":
        raise _DriverError("--preserve-hierarchy requires --target gfir")
    if top is None or output is None:
        raise _DriverError("structured link requires --top and -o")
    return _link_structured(
        units,
        top=top,
        output=output,
        target=target or "final",
        reset_semantics=reset_semantics or "strict",
        execution=execution,
        parameters=parameters,
        preserve_hierarchy=preserve_hierarchy,
        replace=replace,
        filesystem=filesystem,
    )
