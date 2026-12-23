# WSE-Lite 的 PTOAS Linx IR 运行时输入

双节点仿真器只需构建一次。更换拷贝程序或调度时，重新导入 IR 和部署文件即可。
若已有 `workload.json`，可以直接运行[装载器](replay.py)。

## 构建一次

先按[安装说明](../../../../docs/getting-started/installation.md)构建本仓库的 CompilerDev 和 Runtime。
需要 Python 3.11+、CMake 3.25+、Ninja、C++20、LLVM/MLIR 开发文件和包含 Linx 方言的 PTOAS 源码。
以下命令从 `designs/wse/wse-lite` 执行。

```bash
export PTOAS_ROOT=/path/to/PTOAS
export LLVM_ROOT=/path/to/llvm
export PYC_TOOLCHAIN_ROOT=/path/to/pycircuit/install
out="$PWD/.pycircuit_out/pto"
bash pto/build.sh "$out"
```

[构建脚本](build.sh)通过 SDK 编译、链接并生成固定的双节点硬件，构建 `linx-import` 和
`node/wse-pair`。构建不读取任何 `.pto` 或部署 JSON。

## 切换程序或调度

```bash
python3 pto/driver.py pto/copy.pto pto/copy.json -o "$out/workload.json"
python3 pto/replay.py "$out/workload.json"

# 修改调用顺序，复用同一份 IR 和仿真器
python3 - <<'PYTHON' > "$out/reverse.json"
import json
from pathlib import Path

placement = json.loads(Path("pto/copy.json").read_text())
placement["pes"][0]["instructions"].reverse()
print(json.dumps(placement))
PYTHON
python3 pto/driver.py pto/copy.pto "$out/reverse.json" -o "$out/reverse-workload.json"
python3 pto/replay.py "$out/reverse-workload.json"
```

第一轮按地址 64、80 发送两块数据，第二轮按 80、64 发送。
换 IR 时，将第一条命令的两个输入换成新的 Linx 文件和匹配的部署文件。
自定义构建目录可分别用 `--importer "$out/linx-import"` 和 `--sim "$out/node/wse-pair"` 指定可执行文件。

- [导入器](import.cpp)使用 PTOAS 的方言和校验器解析静态 FP32 视图、局部 Tile 和操作数。
  支持 TLOAD、TSTORE、TADD、TMATMUL、TEXP、TROWMAX、TROWSUM、TROWEXPANDSUB、TROWEXPANDDIV。
- [部署文件](copy.json)的 `pes` 给出 `core_id`（0–39）、`pe_id`（0–3）和有序的 `instructions`。
  `call` 选择函数，`args` 按形参顺序提供四字节对齐的字节地址 `addr` 和可选字节行距 `stride`。
  [驱动](driver.py)为每次调用独立分配 Tile 编号，写产生新版本，读引用最近一次写。
  显式 `op` 控制指令保留原序，由目标 driver 解释。`inputs` 和 `outputs` 留给导入的 Tile 操作。
- 双节点运行时限核 0 的 PE 0 上连续 FP32 拷贝。输入的 `data` 提供位模式，目的参数的 `notify`
  绑定计数器与 SPR。每块 1 至 4 个元素，目的区间不能重叠。计算程序可导入，拷贝装载器会拒绝执行。

## 仿真边界

[Pair](../node.py) 包含两个 Node 和两条单向 FIFO。每个 Node 有 32 项指令表，末尾保留 HALT。
闭合的 [`@ac.system`](../verification/bench.py) 用固定程序做回归。动态输入走 SDK 的
[typed C++ driver](host.cpp)，两者使用同一份 Pair 硬件和 `ProgramWord` 端口。

1. Python 按 Tile 编号和版本匹配读写，通过标准输入向新启动的仿真进程提供两份程序。
   每拍并行装载两条指令。每次运行使用独立的 DUT，避免上次运行的 SRAM 和计数器影响结果。
2. 装载期间两核不取指。启动后发送核执行 MOV、WriteNotify，接收核执行 Subscribe、Wait、LOAD。
   主机只驱动采样周期并观察硬件状态。源数据用立即数注入，未建模源端 TLOAD 时延或 GM 写后读。
3. 两个核均取到 HALT 后输出 JSON。`load_cycles` 单列装载拍数，`cycles` 统计执行拍数。
   `pcs` 和 `counts` 是最终硬件状态。`words` 按读回顺序给出 LOAD 地址和寄存器低 32 位的无符号整数。

## 验证

```bash
# 使用已经构建的二进制，测试原始部署、重排部署和不同的 Linx 程序
python3 verification/pto.py "$out"

# 可选，另在旧版 40 核 Mesh 上比对指令发射
bash ../wse-lite-backup/build.sh --target soc
python3 verification/pto.py "$out" --mesh
```

[一键构建和验证](test.sh)可用 `bash pto/test.sh` 或 `bash pto/test.sh --mesh`。
[独立验收](../verification/pto.py)检查仿真器 SHA-256 及修改时间、实际回读位模式和通知计数，
并覆盖[矩阵乘布局](matmul.json)、Softmax 顺序及错误形状的拒绝。

如需检查规格关联，按 [ndf.lock](../ndf.lock) 检出并构建 NDF 0.2 工具后执行以下命令。

```bash
"$PYC_TOOLCHAIN_ROOT/bin/pycircuit" spec-check . --ndf "$PWD/.pycircuit_out/ndf/target/release/ndf" \
  --output "$PWD/.pycircuit_out/spec-$(date +%s)"
```

dev 使用本项目[锁定的 SDK](../pycircuit.lock.json)、LLVM/MLIR 22.1.8 和
[PTOAS](https://gitcode.com/cann/pto-as) 的 `f09cb9d9b46df9735127ca64cb39aa888b443f0f`。
[验收条款](../spec/README.md#WSE-VER-003)仍为草案。

| 同一双节点仿真器 | 装载拍数 | 执行拍数 | 读回字数 | 接收端 C0–C3 |
| --- | ---: | ---: | ---: | --- |
| 两次 16 B 拷贝 | 15 | 27 | 8 | 0, 2, 0, 0 |
| 调换调用顺序，首笔改用 C2 和 SPR0 | 15 | 27 | 8 | 0, 1, 1, 0 |
| [另一份 IR](../verification/copy_pair.pto) 先加载 A 和 B，按 B、A 写出两个 8 B Tile | 11 | 17 | 4 | 0, 0, 0, 2 |

旧版 5×8 Mesh 逐条核对 160 条向量加法相关指令的发射。该项不验证算术数值、BSP 或新版 NoC 性能。
