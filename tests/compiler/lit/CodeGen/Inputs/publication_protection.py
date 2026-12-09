"""Check failed emit preserves an existing published artifact byte for byte."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

source_root, emitter, valid, invalid, target, scratch = sys.argv[1:]
scratch_root = Path(scratch)
scratch_root.mkdir(parents=True, exist_ok=True)
private_run = tempfile.TemporaryDirectory(prefix="publication-", dir=scratch_root)
root = Path(private_run.name)
output = root / "published"
env = dict(
    os.environ,
    PYTHONPATH=str(Path(source_root) / "python"),
    PYCIRCUIT_EMITTER=emitter,
)


def invoke(source, replace=False):
    cmd = [
        sys.executable,
        "-m",
        "pycircuit.cli",
        "emit",
        source,
        "--target",
        target,
        "-o",
        str(output),
    ]
    if replace:
        cmd.append("--replace")
    return subprocess.run(cmd, env=env, text=True, capture_output=True)


def snapshot():
    return {
        str(path.relative_to(root)): (
            ("file", path.read_bytes()) if path.is_file() else ("directory", None)
        )
        for path in root.rglob("*")
    }


first = invoke(valid)
if first.returncode:
    raise AssertionError(f"valid emit failed: {first.stderr}")
before = snapshot()
assert before, "valid emitter published no files"
failed = invoke(invalid, replace=True)
assert failed.returncode != 0, "invalid hardware design was emitted"
assert snapshot() == before, "failed replacement mutated prior publication"

# A controlled helper process distinguishes tool failure from design rejection.
# Successful invocations still use the candidate emitter, including map checks.
wrapper = root / "controlled-emitter"
wrapper.write_text(
    f"#!{sys.executable}\n"
    "import os, resource, signal, sys\n"
    "stage = 'map' if '--verify-source-map' in sys.argv else 'emit'\n"
    "if stage == os.environ.get('FAIL_STAGE'):\n"
    "    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))\n"
    "    mode = os.environ['FAIL_MODE']\n"
    "    if mode == 'signal':\n"
    "        os.kill(os.getpid(), signal.SIGSEGV)\n"
    "    if mode == 'rejection':\n"
    "        sys.stderr.write('controlled native rejection\\n')\n"
    "        sys.exit(1)\n"
    "    sys.stdout.write('{\"partial_machine_report\":')\n"
    "    sys.exit(7)\n"
    f"os.execv({emitter!r}, [{emitter!r}, *sys.argv[1:]])\n"
)
wrapper.chmod(0o755)
env["PYCIRCUIT_EMITTER"] = str(wrapper)
existing = output
for stage, mode, expected in (
    ("emit", "signal", "SIGSEGV"),
    ("emit", "rejection", "controlled native rejection"),
    ("emit", "partial-json", "exit status 7"),
    ("map", "partial-json", "exit status 7"),
):
    env.update(FAIL_STAGE=stage, FAIL_MODE=mode)
    for replace in (False, True):
        output = existing if replace else root / f"new-{stage}-{mode}"
        before = snapshot()
        failed = invoke(valid, replace=replace)
        assert failed.returncode == 1, (stage, mode, failed)
        assert failed.stdout == "", failed.stdout
        assert expected in failed.stderr, failed.stderr
        if mode == "rejection":
            assert "exit status 1" in failed.stderr, failed.stderr
        assert ("native emit" if stage == "emit" else "source map") in failed.stderr
        assert "partial_machine_report" not in failed.stderr, failed.stderr
        assert "Traceback" not in failed.stderr, failed.stderr
        assert len(failed.stderr.splitlines()) == 1, failed.stderr
        if replace:
            assert snapshot() == before, "failed helper changed prior publication"
        else:
            assert not output.exists(), "failed helper published a new bundle"
