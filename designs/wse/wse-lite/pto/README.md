# 从 PTOAS Linx IR 注入 WSE-Lite 程序

[导入器](import.cpp)使用 PTOAS 的 Linx 方言解析和校验 `.pto`。
[驱动](driver.py)结合部署 JSON，为每个 PE 生成有序的 `workload.json` 指令流。
双节点能运行其中的拷贝程序。计算指令目前可以导入和检查发射。

## 导入

从 `designs/wse/wse-lite` 执行以下命令。需要 Python 3.11+、CMake 3.25+、Ninja、
C++20、LLVM/MLIR 开发文件和包含 Linx 方言的 PTOAS 源码。已验证的版本见[验证记录](#验证记录)。

```bash
export PTOAS_ROOT=/path/to/PTOAS
export LLVM_ROOT=/path/to/llvm
out="$PWD/.pycircuit_out/pto"
bash pto/build.sh "$out"
python3 pto/driver.py pto/copy.pto pto/copy.json -o "$out/workload.json"
python3 pto/driver.py "$PTOAS_ROOT/test/lit/pto/linx/matmul.pto" \
  pto/matmul.json -o "$out/matmul.json"
```

- IR 给出函数、静态 FP32 视图、局部 Tile 的形状、布局和操作数。当前支持直线型程序中的
  TLOAD、TSTORE、TADD、TMATMUL、TEXP、TROWMAX、TROWSUM、TROWEXPANDSUB 和 TROWEXPANDDIV。
- [部署 JSON](matmul.json) 中的 `pes` 按 `core_id`（0–39）和 `pe_id`（0–3）指定指令流。
  `call` 选择函数，`args` 按形参顺序提供四字节对齐的 `addr` 和可选字节行距 `stride`，
  默认紧密排列。通信与同步需显式编排。已有控制指令可通过 `op` 原序传给目标 driver，
  它们不经过 Linx 校验。`inputs` 和 `outputs` 留给导入的 Tile 操作。
- 每次调用分配独立的逻辑 Tile 编号，每次写产生新版本。例如 `matmul_m16` 在核 39
  生成 TLOAD、TLOAD、TMATMUL、TSTORE。两个输入 Tile 分别为 m16 和 n8 布局。
  结果写到字节地址 768，行距 64 字节。导入器不分配物理 Tile 寄存器或推断 GM 地址别名。

## 双节点运行

[拷贝示例](copy.pto)由[部署文件](copy.json)调用两次。`data` 是按行排列的 FP32 激励，
`notify` 指定接收端的计数器和 SPR。节点 0 的 PE 0 是唯一输入流，目的节点由链路确定。

[回放工具](replay.py)按 Tile 编号及版本绑定数据，只在构建目录生成两份 ROM 和观察用的
`@ac.system`。沿用 [Node](../node.py)、[指令定义与 fetch](../kernel.py)。
节点 0 用 MOV 装入位模式并执行 WriteNotify。节点 1 执行 Subscribe、Wait 和 LOAD。
每次订阅使用该计数器的下一累计值。单块限 1 至 4 个连续 FP32 元素，
目的 SRAM 区间不能重叠。每个 ROM 最多 31 条指令，另留一个 HALT 地址。
此例不模拟源端 TLOAD 时延或 GM 写后读。含计算的程序不能在此拷贝示例上执行。

完成[本仓库 SDK 安装](../../../../docs/getting-started/installation.md)后运行以下命令。
完整测试还需要 Icarus Verilog 和 PTOAS 的 Linx 测试文件。

```bash
export PYC_TOOLCHAIN_ROOT=/path/to/pycircuit/install
bash pto/test.sh

# 可选，在旧版 Mesh 上逐条比对发射记录
bash ../wse-lite-backup/build.sh --target soc
bash pto/test.sh --mesh
```

自定义拷贝程序可用 `python3 pto/replay.py "$out/workload.json" "$out/source"` 生成源码，
再按 [test.sh](test.sh) 中的 CMake 和 CTest 命令构建运行。修改 ROM 后需要重新编译。
[独立检查](../verification/pto.py)中的期望值对应随附示例。

按 [ndf.lock](../ndf.lock) 将 NDF 源码检出到 `.pycircuit_out/ndf` 后，
可用 Rust 1.94.0 单独检查规格与源码关联。每次检查使用新的输出目录。

```bash
ndf="$PWD/.pycircuit_out/ndf"
cargo build --manifest-path "$ndf/Cargo.toml" --release --locked -p ndf-cli
"$PYC_TOOLCHAIN_ROOT/bin/pycircuit" spec-check . --ndf "$ndf/target/release/ndf" \
  --output "$PWD/.pycircuit_out/spec-$(date +%s)"
```

## 验证记录

验证基于 pyCircuit 的 `wse-model` 提交 `7ad716195d93ad816a036222f2621642fbceb88b`。
编译器和运行时与[项目锁定版本](../pycircuit.lock.json)相同。外部依赖为
[PTOAS](https://gitcode.com/cann/pto-as) 的 `f09cb9d9b46df9735127ca64cb39aa888b443f0f`
及 LLVM/MLIR 22.1.8。[验收条款](../spec/README.md#WSE-VER-002)仍为草案。

| dev 检查 | 结果 |
| --- | --- |
| NDF 0.2 | 规格检查通过，关联 8 处 Python 定义。所有条款均为草案，已生效条款的覆盖率不适用 |
| Linx 导入 | 核对矩阵乘布局、操作数及行距、Softmax 顺序和形状错误的拒绝 |
| 双节点拷贝 | 80 周期，C++ 单线程、双线程与 Icarus Verilog 日志一致，8 个 FP32 字按位相符，C1 最终为 2 |
| 旧版 5×8 Mesh | 40 个核各发射 4 条指令，逐条核对 160 条记录。只检查指令流兼容性 |

本次未验证算术结果、新版 40 核互连或 BSP。旧版 Mesh 的发射周期不能用来预测这些硬件的性能。
