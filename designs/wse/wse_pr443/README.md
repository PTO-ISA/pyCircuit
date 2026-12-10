# WSE 实现：基于 PR #443 编译器

从 Node 接收通信任务开始，用 pyCircuit 描述报到、按域对齐、接收登记、
发送、载荷写入和任务完成，不实现处理核。设计依据是
[Calendar 方案](../wse_pr393/docs/design/wse-calendar-scheme.md) 的 Step0–Step6。

## 模型范围

当前为 3×3 mesh、opcode 1、九个成员和两棵预安装的 multicast 树：

- node0 → node1 → {node2, node4}
- node7 → {node6 → node3, node8 → node5}

任务给出发送数量、载荷、目标偏移和树内落点。每个源最多发送四个 32 位字；
各节点有 32 字接收缓冲区，零发送节点也需报到。全组到齐后，AlignDomain
建立共同时间原点；准备窗口结束后，按固定时隙传输。
全体完成且链路排空后才退出本轮。报到和开始通知使用模块间连线。

本版本不支持自动路由排程、5×8 mesh、归约或多 opcode 并发。

## 源码

- `align.py`：独立 AlignDomain 报到控制模块及 DomainStatus 接口。
- `mesh.py`：Node 状态机、TX/RX 存储、Router、Calendar、链路和 Mesh。
- `generate_mesh_wiring.py`：生成规律性拓扑连接；重生成后需运行 Black 24.10.0。
- `driver.cpp`、`fixtures.hpp`：任务提交及独立结果检查。
- `probes/node_driver.cpp`：Node 重复包和冲突包检查。
- `figures/`：[模块图](figures/modules.png)、[执行流程图](figures/execution.png)，
  以及可缩放 SVG 和 Mermaid 图源。

## 编译器依赖与运行

历史验证使用 PR #443 的 `8aa4166f094c7cb3b0f3963637d6d035a9a09168`，
加本目录的 `compiler-densemap.patch` 和 `compiler-table-projection.patch`。
后者包含结构体数组读取修正及编译器回归用例。依赖固定在
[pycircuit.lock.json](pycircuit.lock.json)。这些补丁没有应用于本分支的编译器。

复现历史工具链时，在该依赖版本的独立 checkout 中应用两份补丁，
再按该 checkout 的构建说明编译工具和 Runtime；不要复用其他版本的生成物。
以下路径由使用者替换，`PYC_BUILD_DIR` 必须属于 `PYC_LOCAL_ROOT`：

```bash
export PYC_LOCAL_ROOT=/path/to/pinned-pycircuit
export PYC_BUILD_DIR="$PYC_LOCAL_ROOT/.pycircuit_out/build"
export PYC_LOCAL_PYTHON=python3
export CXX=clang++
cd designs/wse/wse_pr443
bash test.sh
bash test.sh --no-build --tasks tasks.tsv
bash test.sh --no-build --tasks tasks-source0-max.tsv
bash test-node.sh
bash env.sh python3 benchmark.py
```

先配置所需工具链环境。未设置路径时，脚本默认当前仓库及其
`.pycircuit_out/build`；这不表示当前主线已经通过验证。
构建依次执行前端 → SAC → GFIR → 行为级 C++，产物在 `build/`，
命令与运行日志在 `evidence/`。`test-node.sh` 复用 `test.sh` 生成的两个源单元。
本次导入仅将脚本改为可配置路径，硬件源码和独立 C++ 检查保持原样。

## 任务文件

每行描述某轮一个节点的任务：

```text
round node route tx_count dst_base word0 word1 word2 word3
```

数字支持十进制和十六进制。`dst_base` 是字偏移；从 `word0` 开始发送
`tx_count` 个字，目的位置连续递增。`route` 为每个节点使用两位：
第 `2*n+1` 位表示经过，第 `2*n` 位表示落地。经过节点必须匹配安装的树。

省略节点仍提交零发送任务并报到。驱动登记接收范围及预期远端字节数，
硬件独立核对该计量目标。轮次从 1 连续编号，接收缓冲区跨轮保留。
驱动错开任务到达，检查对齐；正常任务之后还执行预期失败的接收越界场景。

## 历史验证与性能

以下来自原目录的历史运行，不是本分支的重新仿真结果：

- 默认三轮通过，任务周期分别为 58、60、32，包含提交和等待对齐。
- 任务文件、源 0 最大发送量、重复包去重、冲突包拒绝、接收越界冻结通过。
- AlignDomain 拆成独立源单元后，上述功能重新验证通过。
- 拆分前版本单 worker、Clang 22 `-O2`，预热一次后七次运行的中位数为
  **9242.09 周期/秒**；每次 295 周期，包含实例构建、复位、三轮任务、
  缓冲区检查和故障场景，不含编译和进程启动。

当前导入检查见 [上层验证记录](../VALIDATION.md)。完整 WSE RTL 仿真未运行。
