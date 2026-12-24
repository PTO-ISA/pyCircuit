# WSE-Lite Mesh

默认的 [3×3 Mesh](model/mesh_3x3.py) 连接九个自主取指的 [Node](model/node.py)。每个节点有独立的 [Router](model/router.py)，核等待或停机时仍可转发 Tile。
节点编号为 `3 * y + x`，水平方向为 X，竖直方向为 Y。每条单向 Link 的带宽为 64 B/cycle，每个节点有 100 MiB 同步 SRAM，行宽为 1024 B。

```text
0 (0,0) ⇄ 1 (1,0) ⇄ 2 (2,0)
   ↕         ↕         ↕
3 (0,1) ⇄ 4 (1,1) ⇄ 5 (2,1)
   ↕         ↕         ↕
6 (0,2) ⇄ 7 (1,2) ⇄ 8 (2,2)
```

所有 Router 都有本地、北、南、东、西五组收发端口。节点间共有 24 条单向链路，边界上没有邻居的端口连接空闲 Link。
每跳按 Tile 的有效长度占用链路 1 到 16 拍。接收端按行写回。SHA 在最后一行提交时更新本地计数器，达到目标后通知 SSA。

## 目录

| 目录 | 内容 |
| --- | --- |
| [workloads/](workloads/) | [双核 Copy](workloads/copy.json)、[九核 Mesh 变长传输](workloads/mesh.json)、[两轮 BSP 同步](workloads/bsp.json) |
| [docs/](docs/) | [使用指南与指令格式](docs/usage.md)、[Mesh 规格](docs/spec.md)、[订阅与通知](docs/notifications.md) |
| [model/](model/) | [指令定义](model/isa.py)、[Core](model/core.py)、[LocalSRAM](model/sram.py)、[Node](model/node.py)、[SHA 写回与订阅](model/sha.py)、[SSA 与 SPR 事件寄存器](model/ssa.py)、[Router 与 Link](model/router.py)、[BSP 同步单元](model/bsp.py)、[Mesh](model/mesh_3x3.py) |
| [scripts/](scripts/) | 构建脚本、运行时驱动、行为级 C++ 仿真和回归检查 |

## 快速运行

按[安装说明](../../../docs/getting-started/installation.md)从当前仓库构建 pyCircuit SDK。
构建需要 Python 3.11+、CMake 3.25+、Ninja 和 C++20。SDK 默认在仓库的
`.pycircuit_out/install`，也可用 `PYC_TOOLCHAIN_ROOT` 指定绝对路径。

```bash
cd designs/wse/wse-lite
bash scripts/build.sh
python3 scripts/run.py workloads/copy.json
python3 scripts/run.py workloads/mesh.json
python3 scripts/run.py workloads/bsp.json
```

仿真器为九个节点共分配 900 MiB SRAM。三份 JSON 共用同一仿真器。修改程序或 BSP 分组后可直接重新运行。
九核示例中，核 0、3、6 向核 8 发送五个 Tile。核 8 等到 C1 达到 5 后读回数据，R1、R2 分别为 42 和 99。
[BSP 示例](docs/usage.md#bsp-组同步)中，核 0 和核 8 在同一槽会合两次，核 8 最后读回 42。等待期间 Router 和写回继续推进。

## 5×8 Mesh

[5×8 模型](model/mesh_5x8.py) 按 `8 * y + x` 编号。[40 核负载](workloads/mesh_5x8.json) 中，核 i 每轮向核 `39 - i` 发送一个 1 KiB SRAM Tile，等待对端写回，共 50 轮。两种 Mesh 使用相同的八槽 BSP 语义，`bsp_groups` 沿用各自的核编号。

```bash
bash scripts/build.sh mesh_5x8
python3 scripts/run.py workloads/mesh_5x8.json
python3 scripts/verify.py --mesh-5x8
```

## 验证

在 `designs/wse/wse-lite` 下运行以下命令。

```bash
# 检查运行时负载，需要先执行 scripts/build.sh
python3 scripts/verify.py

# 构建并运行 JSON 负载回归和独立 Link、BSP 时序检查
bash scripts/test.sh
```

[旧版备份](../wse-lite-backup/README.md)保留 5×8 Mesh 和原有工作负载。
