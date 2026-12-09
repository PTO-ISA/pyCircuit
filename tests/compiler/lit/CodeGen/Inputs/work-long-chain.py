"""Emit one long ordinary dependency chain with an ordinary native stack."""

import argparse
import json
import os
import resource
import subprocess
import sys
import tempfile
from pathlib import Path

DRIVER = r"""
#include "pycircuit_system.hpp"
#include "gfsim/WorkExecutor.h"
#include <cstdint>
#include <cstdlib>
#include <iostream>

void require(bool value) { if (!value) std::abort(); }
int main() {
  using B = gfsim::Bits<32>;
  using W = gfsim::wire<B>;
  gfsim::WorkExecutor pool(1);
  pyc_root root("chain", &pool);
  root.Build();
  for (std::uint32_t x : {17u, 0xfffffff0u}) {
    root.@INPUT@ = W::known(B{x});
    root.Work();
    const auto result = root.@OUTPUT@.packed();
    require(result.isFullyKnown());
    require(result.value() == B{std::uint32_t(x + 1500u)});
    root.DiscardNext();
  }
  // Only one input bit is X. Arithmetic must make every output bit X.
  root.@INPUT@ = W::fromPacked(gfsim::FourState<32>::fromMasks(
      B{17}, ~B{1}, B{0}));
  root.Work();
  const auto result = root.@OUTPUT@.packed();
  require(result.knownMask() == B{0});
  require(result.zMask() == B{0});
  root.DiscardNext();
  std::cout << "PASS\n";
}
"""


def main():
    parser = argparse.ArgumentParser()
    for option in ("repo", "source-compiler", "linker", "emitter", "cxx", "scratch"):
        parser.add_argument("--" + option, required=True)
    args = parser.parse_args()
    repo = Path(args.repo).resolve()
    scratch_root = Path(args.scratch).resolve()
    scratch_root.mkdir(parents=True, exist_ok=True)
    scratch = Path(tempfile.mkdtemp(prefix="chain-1500-", dir=scratch_root))
    source = scratch / "chain.py"
    source.write_text(
        "import pycircuit as ac\n\n@ac.module\n"
        "def Chain(x: ac.u32) -> ac.u32:\n    y = x\n"
        + "    y = y + 1\n" * 1500
        + "    return y\n"
    )
    env = dict(
        os.environ,
        PYTHONPATH=str(repo / "python"),
        PYTHONDONTWRITEBYTECODE="1",
        PYCIRCUIT_SOURCE_COMPILER=args.source_compiler,
        PYCIRCUIT_LINKER=args.linker,
        PYCIRCUIT_EMITTER=args.emitter,
    )

    def native_stack():
        _, hard = resource.getrlimit(resource.RLIMIT_STACK)
        soft = 8 * 1024 * 1024
        if hard != resource.RLIM_INFINITY:
            soft = min(soft, hard)
        resource.setrlimit(resource.RLIMIT_STACK, (soft, hard))
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    def run(label, command, *, limited=False):
        result = subprocess.run(
            list(map(str, command)),
            cwd=repo,
            env=env,
            text=True,
            capture_output=True,
            timeout=180,
            preexec_fn=native_stack if limited else None,
        )
        (scratch / (label + ".stdout")).write_text(result.stdout)
        (scratch / (label + ".stderr")).write_text(result.stderr)
        assert result.returncode == 0, (label, result.returncode, result.stderr)
        return result.stdout

    cli = [sys.executable, "-m", "pycircuit.cli"]
    unit, final = scratch / "unit", scratch / "chain.ac"
    run(
        "compile",
        [
            *cli,
            "compile",
            "-c",
            source,
            "--source-root",
            scratch,
            "--package-prefix",
            "chain",
            "-o",
            unit,
        ],
    )
    run("link", [*cli, "link", unit, "--top", "chain.chain.Chain", "-o", final])
    original = final.read_bytes()
    for target in ("cpp", "verilog"):
        payload = run(target, [args.emitter, final, "--target", target], limited=True)
        json.loads(payload)
        assert final.read_bytes() == original
    cpp = scratch / "cpp"
    run(
        "unpack",
        [
            sys.executable,
            Path(__file__).with_name("unpack_bundle.py"),
            scratch / "cpp.stdout",
            cpp,
        ],
    )
    driver = scratch / "driver.cpp"
    ports = json.loads((scratch / "cpp.stdout").read_text())["port_availability"]
    driver.write_text(
        DRIVER.replace("@INPUT@", ports["inputs"][0]["wire"]).replace(
            "@OUTPUT@", ports["outputs"][0]["wire"]
        )
    )
    toolroot = Path(args.emitter).resolve().parent.parent
    runtime = next(
        path
        for path in (
            toolroot / "runtime/libpyc6_runtime.a",
            toolroot / "lib/libpyc6_runtime.a",
        )
        if path.is_file()
    )
    binary = scratch / "runner"
    run(
        "build",
        [
            args.cxx,
            "-std=c++20",
            "-O0",
            "-pthread",
            "-I" + str(repo / "include"),
            "-I" + str(cpp),
            driver,
            "@" + str(cpp / "sources.rsp"),
            runtime,
            "-o",
            binary,
        ],
    )
    assert run("simulate", [binary]).strip() == "PASS"
    print("chain-1500: dual native emit at 8 MiB and public Work oracles PASS")


if __name__ == "__main__":
    main()
