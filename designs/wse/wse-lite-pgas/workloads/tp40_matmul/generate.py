"""Expand a K-sharded FP16 GEMM and FP32 AllReduce into 160 static PE streams."""

import json
from pathlib import Path

CORES, PES = 40, 4
M, K, N = 128, 5120, 32
ROWS, SHARD, STEP = M // PES, K // CORES, 64
TILE_BYTES = ROWS * N * 4

# Each Core starts with packed local slices A[:, k0:k1] and B[k0:k1, :].
A = 0
B = A + M * SHARD * 2
C = B + SHARD * N * 2
SCRATCH = C + M * N * 4


def partial(rank, pe):
    """One output stripe. Accumulate the two local K tiles in the same PE."""
    for k in range(0, SHARD, STEP):
        k0 = rank * SHARD + k
        yield {
            "op": "TLOAD",
            "dst": "L0",
            "addr": A + (pe * ROWS * SHARD + k) * 2,
            "shape": [ROWS, STEP],
            "dtype": "fp16",
            "stride": SHARD * 2,
            "tensor": "A",
            "origin": [pe * ROWS, k0],
        }
        yield {
            "op": "TLOAD",
            "dst": "L1",
            "addr": B + k * N * 2,
            "shape": [STEP, N],
            "dtype": "fp16",
            "stride": N * 2,
            "tensor": "B",
            "origin": [k0, 0],
        }
        product = {"lhs": "L0", "rhs": "L1", "shape": [ROWS, STEP, N], "dtype": "fp32"}
        if k == 0:
            yield dict(op="TMATMUL", dst="L2", **product)
        else:
            yield dict(op="TMATMUL_ACC", acc="L2", dst="L2", **product)
    yield {
        "op": "TSTORE",
        "src": "L2",
        "addr": C + pe * TILE_BYTES,
        "bytes": TILE_BYTES,
    }


def transfer(streams, src, dst, pe, reduce):
    # The upward and downward edges each own a distinct notification word.
    child = src if reduce else dst
    edge = (child * PES + pe) * 2 + int(not reduce)
    result = C + pe * TILE_BYTES
    # A parent may receive a later child before consuming the first one.
    target = SCRATCH + (child * PES + pe) * TILE_BYTES if reduce else result
    sender = streams[src, pe]
    receiver = streams[dst, pe]
    sender.extend(
        [
            {
                "op": "DMA_PUT",
                "request_id": edge,
                "dst_core": dst,
                "src_offset": result,
                "dst_offset": target,
                "rows": 1,
                "row_bytes": TILE_BYTES,
                "notify_offset": edge * 4,
                "notify_value": 1,
            },
            {"op": "WAIT_EVENT", "request_id": edge},
            {"op": "RELEASE_EVENT", "request_id": edge},
        ]
    )
    receiver.append({"op": "WAIT_FLAG", "offset": edge * 4, "value": 1})
    if reduce:
        receiver.extend(
            [
                {"op": "TLOAD", "dst": "L3", "addr": result, "bytes": TILE_BYTES},
                {"op": "TLOAD", "dst": "L4", "addr": target, "bytes": TILE_BYTES},
                {
                    "op": "TADD",
                    "lhs": "L3",
                    "rhs": "L4",
                    "dst": "L5",
                    "shape": [ROWS, N],
                    "dtype": "fp32",
                },
                {"op": "TSTORE", "src": "L5", "addr": result, "bytes": TILE_BYTES},
            ]
        )


def workload():
    streams = {(r, p): list(partial(r, p)) for r in range(CORES) for p in range(PES)}
    # In row-major 5x8, clearing the lowest set bit reduces within each
    # eight-Core row first, then among row leaders 0, 8, 16, 24 and 32.
    edges = [(r, r & (r - 1)) for r in range(1, CORES)]
    edges.sort(key=lambda pair: pair[0] - pair[1])
    for child, parent in edges:
        for pe in range(PES):
            transfer(streams, child, parent, pe, True)
    for child, parent in reversed(edges):
        for pe in range(PES):
            transfer(streams, parent, child, pe, False)
    return {
        "matmul": {"m": M, "k": K, "n": N, "split": "K", "tp": CORES, "result_addr": C},
        "pes": [
            {"core_id": r, "pe_id": p, "instructions": code}
            for (r, p), code in streams.items()
        ],
    }


if __name__ == "__main__":
    output = Path("build/tp40_matmul/workload.json")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(workload(), indent=2) + "\n")
