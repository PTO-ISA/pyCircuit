# 复现

本目录是 pyCircuit 生成的 **40 节点 WSE 定时机器模型**：每个节点的存储以独立子模块实例化，
可编译为 C++ 仿真并跑通 smoke 用例。

## 结构要点

| 项 | 数量 |
| --- | --- |
| `NodeBank` 实例（每节点 64 KiB bank） | 40 |
| `NodeStaging` 实例（每节点 64 KiB staging） | 40 |
| 其余子模块（`hop` / `ledger` / `epochs` / `configuration` / `queue`） | 5 |
| 生成代码中的 `pyc_tasks` | **85** |

网络为 5 行 × 8 列 mesh：上下为 `±8`，左右为 `±1`。账本每节点一行 1232 位，
`TOTAL_EARLY=80`、`TOTAL_SEEN=2240`。

## 环境

- 仓库内构建契约产出的工具链（`PYC_TOOLCHAIN_ROOT` 指向其 `install` 目录）。
- Python 3.11。

## 构建

```bash
export PYC_TOOLCHAIN_ROOT=<toolchain>/install
export PYTHONPATH=$PWD/src:$PWD/tools
export PYC_PARALLEL_DEPTH=1 PYC_SPLIT_EXCLUSIVE_MEM=1 PYC_SPLIT_RELAX=1
python3 tools/build_wse_machine.py --output /tmp/wse_node40 --model node --optimization O1
```

实测耗时（单线程编排）：`compile` 各单元 0–7.7 s，`link` 144.6 s，`emit-cpp` 187.7 s，
C++ `build` 1176.7 s，产物约 16.8 MB。40 节点完整构建约 20 分钟。

## 运行 smoke 套件

```bash
python3 tools/run_timed_wse_machine.py --simulator /tmp/wse_node40/build/wse_runner \
        --output /tmp/wse_node40_smoke --suite smoke
```

预期结果见 [VALIDATION.md](VALIDATION.md)。

## 并行开关

| 环境变量 | 作用 |
| --- | --- |
| `PYC_PARALLEL_DEPTH=N` | 按模块深度委派子模块 `Work()`；未设置即关闭 |
| `PYC_SPLIT_EXCLUSIVE_MEM=1` | 允许独占 `byte_mem` 的子树分裂（40 个 shard 依赖此项） |
| `PYC_SPLIT_RELAX=1` | 放宽表读与 `ac.expect` 判据 |
| `PYC_WORKERS=N` | 运行期线程数（含主线程） |
| `PYC_POOL_SPIN=N` | 任务池自旋次数，默认 2000 |
