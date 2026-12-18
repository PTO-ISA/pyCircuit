# WSE-Lite PGAS

用同一份静态指令流回放单个 Core 或 5×8 Mesh 上的全部 40 个 Core。每个 Core 有四个 PE，
每个 PE 独立拥有 Cube、Vec、LSU 和两个 DMA 槽。模型使用 pyCircuit 编写，只生成行为级 C++。

**V1 用于验证指令接收、分发和完成。** PTO 执行单元固定一拍，不执行真实运算，也不等待 Tile 就绪。
PGAS 继续模拟实际的分片、路由、拥塞、写回和事件。混合程序的总周期不能作为硬件性能预测。

## 快速运行

两个版本使用相同的[编译器版本](pycircuit.lock.json)和[复现补丁](pycircuit.patch)。在 Clang 22.1.8 环境中，
首次构建编译器前从仓库根目录执行以下命令。已为 Calendar 应用过补丁的工作区可直接复用工具链。

```bash
git apply --check designs/wse/wse-lite-pgas/pycircuit.patch
git apply designs/wse/wse-lite-pgas/pycircuit.patch
```

按[安装说明](../../../docs/getting-started/installation.md)在当前仓库构建 CompilerDev 和 Runtime。
使用 Python 3.11+ 和 C++20。默认构建目录为仓库根目录下的 `.pycircuit_out/build`，
可用 `PYC_BUILD_DIR` 指定本源码树的其他构建目录。

```bash
cd designs/wse/wse-lite-pgas
# 只编译一个 Core，回放 Core 0 的四条流
bash test.sh --target core
bash test.sh --target core --no-build --core-id 0 --case workloads/pto_mixed --trace build/core-mixed.json

# 默认目标是 SoC，同一份输入还会执行 Core 8 的消费程序
bash test.sh
bash test.sh --no-build --case workloads/pto_mixed --trace build/soc-mixed.json
```

[测试脚本](test.sh) 先调用 [build.sh](build.sh) 编译所选目标，再执行相应的回归。
单核与整网产物分别位于 `build/core/behavioral/` 和 `build/behavioral/`。换输入可使用 `--no-build`。
构建和测试命令、退出码及日志保存在 `build/logs/`。

| 负载 | 通信过程 | 观察重点 |
| --- | --- | --- |
| [tp40_matmul](workloads/tp40_matmul/generate.py) | 40 个 Core 沿 K 维切分矩阵乘，随后做树形 AllReduce | 160 条 PE 指令流、部分和来源与结果广播 |
| [pto_mixed](workloads/pto_mixed/manifest.json) | Core 0 四个 PE 并行回放，PE 0 向 Core 8 发 PUT，Core 8 等通知后执行向量指令 | 四 PE 独立发射、Shared Tile 参数、跨核通知 |
| [pypto_dma](workloads/pypto_dma/workload.json) | 两个 PE 从同一远端 Core 拉取数据 | 二维步长、交叉通知、乱序完成 |
| [pypto_events](workloads/pypto_events/workload.json) | PUT 和 GET 重叠，接收端等通知后执行两次 TLOAD、TADD 和 TSTORE | 双槽复用、会合和数据就绪的区别 |

## TP40 矩阵乘

在本项目目录执行 [TP40 测试](tests/tp40_matmul.py)，生成静态输入，运行 SoC 并检查输出分片。
已构建 SoC 时可以跳过第一步。

```bash
bash build.sh
python3 tests/tp40_matmul.py
```

[负载生成器](workloads/tp40_matmul/generate.py) 产生 `build/tp40_matmul/workload.json`。
测试将 Perfetto 泳道图写入 `build/tp40_matmul/trace.json`。只重放时可运行
`bash test.sh --no-build --case build/tp40_matmul --trace build/tp40_matmul/trace.json`。

- 输入为 FP16 的 A[128, 5120] 和 B[5120, 32]。Core r 的 SRAM 已放好 K 维
  `[128r, 128(r+1))` 的两个紧凑分片，省略初始分发。四个 PE 各负责 32 行，沿 K 分两次执行
  `TMATMUL` 和 `TMATMUL_ACC`，生成 32×32 的 FP32 部分和。
- 四条输出行带各自归约。每行八个 Core 先向行首归约，五个行首再向 Core 0 归约。
  每条边用 `DMA_PUT` 传输 4 KiB，接收 PE 等通知后用两次 `TLOAD`、`TADD` 和 `TSTORE` 合并。
  各子节点写入不同的暂存区。每条行带完成后沿反向树广播，行带之间没有全局 Barrier。
- 测试按 Trace 中的完成时间跟踪 K 分片来源，检查每个 Core 在字节地址 40960 处的 16 KiB
  输出覆盖全部 K 分片，且每份贡献恰好出现一次。该检查不验证浮点数值。PTO 仍按每条一拍回放。

## 静态 PTO 指令流

功能模拟器先展开实际执行路径，确定每个 PE 的指令顺序、操作数和地址。回放不依赖原始时间戳。
目录可提供 `manifest.json` 或 `workload.json`。每个 PE 在 `pes` 中用 `core_id` 和 `pe_id` 定位，
使用内联 `instructions`，或用 `trace_file` 指向相对清单目录的 JSONL 文件。
同一条流可以混排 PTO、DMA 和同步。参见 [PE 0](workloads/pto_mixed/matrix.jsonl)
和[远端消费者](workloads/pto_mixed/consumer.jsonl)。

```json
{"pes":[{"core_id":0,"pe_id":0,"instructions":[
  {"op":"TLOAD","dst":"L0","addr":0,"bytes":1024},
  {"op":"TADDS","dst":"L1","src":"L0","scalar":1.5},
  {"op":"TSTORE","src":"L1","addr":1024,"bytes":1024}
]}]}
```

也可用 `bash test.sh --no-build --case /path/to/capture` 读取已完成的 Capture v2 / SSNPU v1 目录。
加载器根据 `instances[].mapping` 选取物理 Core 和 PE，按清单顺序拼接映射到同一 PE 的线程记录，
检查线程标识、记录条数和 `instance_op_sequence`。例如 `pto.tmatmul.acc` 对应 `TMATMUL_ACC`。
没有 PTO 操作码的转置、重塑和视图别名单独计数，不发射。未知指令会报错。
此入口只回放逐线程指令，不根据任务图、`events.jsonl` 或依赖字段构造新的同步和通信。

| 每 PE 的执行单元 | 支持的 PTO 操作码 |
| --- | --- |
| LSU | `TLOAD`、`TSTORE`、`TMOV` |
| Cube | `TMATMUL`、`TMATMUL_ACC` |
| Vec | `TADD`、`TADDS`、`TMUL`、`TSUB`、`TMAX`、`TDUP`、`TEXP`、`TMULS`、`TCVT`、`TROWMAX`、`TROWSUM`、`TROWEXPANDSUB`、`TROWEXPANDMUL`、`TROWEXPANDDIV` |

[Core](model/core/core.py) 实例化四个 [PE](model/core/pe.py)。每个 PE 每拍最多接受一条指令。
PE 根据自身 PC 取指。指令存储器保留完整记录，向 PE 返回操作码、流内编号和 Shared Tile 读写标记。硬件按操作码分发，
下一拍由执行单元返回完成标记，Driver 逐拍检查编号与操作码，包括最后一条指令。
`TLOAD`、`TSTORE` 只经过 LSU 占位流水线，不产生 DMA 流量。V1 不校验操作数形状、类型或数据依赖，
不实现 TileReg 容量、发布、竞争或跨 PE 的真实可见性。

在 Perfetto 查看 `pto` 类别事件。每条记录用 `core_id`、`pe_id`、从 0 开始的 `seq` 标识，
包含实际返回的 `unit`、`start_cycle`、`complete_cycle` 和原始 `instruction`。
`shared_access` 的低两位分别表示 `inputs`、`outputs` 中出现 `memory_space=SharedTileReg`。
非标准 JSON 常量（如 `-Infinity`）以字符串保留。输出的 `pto` 行按单元统计完成数。

向量加法统一使用 `TADD`。以 [pypto_events](workloads/pypto_events/workload.json) 为例，
Core 8 的 PE 0 收到通知后，用两条 `TLOAD` 将地址 4096 和 8192 处的 512 B 分别装入 L0、L1。
`TADD` 以这两个 Tile 为输入，结果 Tile L2 由 `TSTORE` 写到地址 12288。
四条指令的完成记录都在 PE 0 的泳道，模拟器只记录上述操作的参数和时序。

### 单核外部响应

`--target core` 默认选择 Core 0，`--core-id N` 保留原始编号。
[外部响应模型](driver/peer.hpp) 直接接收 DMA 请求，每拍最多返回一片 GET 数据或一个 PUT ACK。
Barrier 只等待被选 Core 内的参与者。若其他 Core 的指令会写入指定同步字和值，
对应等待按外部已满足处理，在泳道图中显示为 `External WAIT_FLAG`。
这只用于检查单核能否消费指令流。验证跨核数据就绪、通知、链路和拥塞时使用 `--target soc`。

## 微架构

- [Mesh](model/soc/mesh.py) 连接 134 条有向链路。[路由器](model/soc/router.py) 先沿列坐标、再沿行坐标转发。
  每个路由器每拍最多选择一个入口，响应优先于请求，同类可转发入口之间轮询。
  请求和响应各有深度 4、延迟 1 拍的 FIFO，共用每方向每拍一个 Flit 的带宽。
- [DMA 控制器](model/core/dma.py) 每拍接收四个 PE 各自的队首指令。每个 PE 可以向自己的两个槽提交完整描述符。
  控制器仅在八个 DMA 槽之间轮询，每拍最多发射一行传输。各 PE 的 PTO 指令独立发射。
- [PGAS 传输引擎](model/core/pgas.py) 按槽标记在途请求、数据和 ACK。发起端可在等待请求完成时服务其他 Core。
  每个 Flit 最多携带 52 B 有效数据，尾片占一拍。
- [本地虚拟内存](model/core/memory.py) 只模拟访问地址、长度和一拍延迟。DMA 发起端和服务端各有独立的读写端口。
  模型不保存实际载荷，不校验算术结果，也不模拟 Bank 冲突。
- [运行器](driver/driver.cpp) 在每拍提交前检查仿真输出。[检查器](driver/checker.hpp) 根据原始描述符
  独立核对行地址、分片、回写、ACK 和完成通知。[泳道图导出器](driver/swimlanes.hpp) 输出 Chrome Trace JSON。

### 取指和同步

- [PE](model/core/pe.py) 保存自己的 32 位 PC，复位取第 0 条。PE 每拍给出下一次取指地址
  `fetch`。指令被接受时地址加一，等待期间保持不变。流末返回空指令。
- PE 对 `WAIT_FLAG` 比较当前读值，对 `SIGNAL` 发出写请求。DMA 的完成通知与 PE 写请求使用
  同一个[虚拟 Sync SRAM](model/sync_sram.hpp)。这个 C++ 存储模型只处理读、写和时钟边沿提交。
- 每个 PE 对自己加入的组报告尚未到达的组位图。[Mesh](model/soc/mesh.py) 汇总所有 Core
  同一拍的位图，只有全组到齐才放行。单核模式仅汇总本 Core 的四个 PE。
  `BARRIER` 允许 DMA 在途，需要排空时显式使用 `WAIT_ALL`。
- 各 Core 在所有指令流结束且 DMA 与网络排空后给出 `done`。Driver 采样最后一拍的 PTO
  返回结果，所有 Core 都完成后退出。超时监测、结果核对和 Trace 导出由 Driver 负责。

### DMA 槽的生命周期

| 状态 | 模型行为 |
| --- | --- |
| 空闲 | 接受描述符，锁存事件编号、地址、步长、行数和通知参数 |
| 待发射 | 参与轮询。传输引擎未接受该行时，保留地址和剩余行数 |
| 在途 | GET 等待本行最后一次本地写回，PUT 等待本行 ACK。还有下一行时，源地址和目标地址分别加上各自步长，返回待发射状态 |
| 已完成 | 最后一行完成时输出一次完成事件及可选的同步字写请求。显式程序保留槽位，直至 RELEASE_EVENT 释放 |

在原生 DMA 记录回放中，控制器自动释放完成的槽位，允许在同一拍接受新的描述符。
这一拍输出的事件编号和通知内容取自刚完成的请求。

## PyPTO PGAS 离线接入

[JSON 加载器](driver/pypto.py) 解析指令流和成员表。[C++ Driver](driver/replay.hpp) 提供只读指令存储器，
按 PE 给出的取指地址返回指令。两种 PGAS 输入使用同一套 DMA 时序。

```bash
# 含显式等待和同步的示例
python3 driver/pypto.py workloads/pypto_dma/workload.json --trace build/pypto-program.json
# 直接读取 PyPTO wsesim 的输出，替换为实际路径
python3 driver/pypto.py /path/to/chip_swimlane_records.json --trace build/pypto-native.json
```

也可用 `bash test.sh --no-build --case workloads/pypto_dma` 或
`bash test.sh --no-build --tasks /path/to/chip_swimlane_records.json`。

### 两种输入的计量范围

| 输入 | 解析方式 | 周期数涵盖的工作 |
| --- | --- | --- |
| `chip_swimlane_records.json` | 只提取 `dma_records` 的 `submit`，按原顺序放入各 PE | `traffic` 统计独立 DMA 流量，保留槽位约束，完成后自动释放 |
| [workload.json](workloads/pypto_dma/workload.json) | 逐条执行各 PE 的 `instructions` | `program` 还计入文件明确描述的计算、依赖和同步 |

原生记录中的 `begin`、`complete` 和 `monotonic_ns` 来自 CPU 功能仿真，回放时不参与排程。
原生记录没有逐条给出等待、事件释放和核内计算，**不能用 traffic 的周期数表示整个 Kernel 的延迟**。
`program` 是 WSE-Lite 为离线接入定义的显式描述，需要负载生成方提供这些依赖。
示例重现了 PyPTO 的 `test_dma_exchange` 中的通信和同步，省略初始化、局部数据消费与数值校验。
Core 6 的 PE 2 与 PE 3 从 Core 2 分别读取三行和一行，每行 64 B，各自等待对方的完成通知。

### PE 程序与完成语义

输入包含一个 `pes` 数组和可选的 `groups`。每个 PE 有 `core_id`、`pe_id` 和有序的
`instructions`。单个 PE 也可以直接作为文件根对象。每个 Core 对应 5×8 Mesh 的一个节点，
编号 0 至 39，每个 Core 有 4 条独立指令流。PE 每拍最多推进一条指令。
以下示例先提交一笔跨行读取，再等待读取完成，最后释放槽位。

```json
{
  "core_id": 6, "pe_id": 2,
  "instructions": [
    {
      "op": "DMA_GET", "request_id": 1, "slot": 4,
      "src_core": 2, "src_offset": 0, "dst_offset": 0,
      "rows": 3, "row_bytes": 64,
      "src_stride_bytes": 256, "dst_stride_bytes": 96,
      "notify_offset": 12, "notify_value": 1
    },
    {"op": "WAIT_EVENT", "request_id": 1},
    {"op": "RELEASE_EVENT", "request_id": 1}
  ]
}
```

| 指令 | 字段和行为 |
| --- | --- |
| `DMA_GET` | `src_core` 指定远端源，最后一行的最后一片在本地写回后完成 |
| `DMA_PUT` | `dst_core` 指定远端目标，收到最后一行的远端写回 ACK 后完成 |
| `WAIT_EVENT` | 等待本 Core 上的 `request_id` 完成，保留事件 |
| `RELEASE_EVENT` | 释放已完成的 `request_id`，之后才可复用槽位 |
| `WAIT_ALL` | 等待本 PE 的 DMA 全部完成，保留事件 |
| `SIGNAL`、`WAIT_FLAG` | 以字节 `offset` 指定共享同步字，分别写入 `value` 或等到该字等于 `value` |
| `BARRIER` | 等待 `group` 内所有 PE 到达同一次会合。需要排空本 PE 的 DMA 时先写 `WAIT_ALL` |
| `TADD` | `lhs` 和 `rhs` 指定输入 Tile，`dst` 指定结果 Tile，由当前 PE 的 Vec 单元执行 |

- `request_id` 是本次运行中每个 Core 内唯一的 64 位请求编号。每 PE 独占两槽，
  编号为 `2 * pe_id` 和 `2 * pe_id + 1`，省略 `slot` 时自动选择空槽。
  提交时已经占满两槽会报错。提交顺序不限制完成顺序。
- 地址使用 32 位字节偏移。行数和行长必须为正，两端步长按相邻行起点计算，
  默认等于 `row_bytes`。源行可以重叠，目标行不能重叠。单个请求按行顺序传输。
  模型按槽标记在途请求和响应。
- `notify_offset` 与 `notify_value` 成对选填。完整 DMA 完成后只通知一次。
  [虚拟 Sync SRAM](model/sync_sram.hpp) 的容量为 512 KiB，按 4 B 对齐存储 32 位同步字，初值为零。
  通知和 SIGNAL 在下一拍对所有 PE 可见，同拍写同一个字会报冲突。
  完成通知表示数据就绪，消费完成及目标区复用需要另行同步。
- 组号 0 至 7。两个 PE 的组定义和两次会合见 [pypto_events](workloads/pypto_events/workload.json)。
- 目前建模单设备内 Core 间 SRAM 搬运。显式 DMA_PUT 是 WSE-Lite 扩展。
  不支持 GM 预取、跨设备 DMA、动态分支或从普通 TLOAD/TSTORE 自动推导 PGAS 请求。
  DMA 控制器产生 Notify 写请求。同步网络和 Sync SRAM 端口争用延迟未建模。

### 查看结果

`pypto` 输出模式、完成的 DMA 数、通知数、单 Core 同时在途的最大行数和累计 PE 等待拍数。
`mesh` 输出实际发射的 DMA 行数（`issued_dma_rows`）、有效字节、转发跳数和拥塞。
`benchmark` 中的 `cycles` 包含复位，`wall_seconds` 是 C++ 仿真耗时。
在 [Perfetto](https://ui.perfetto.dev/) 中打开 Trace。时间轴上 1 µs 代表一个模拟周期。
展开 **Core 6**，对照 **PE 2**、**PE 3** 与 **DMA slot 4**、**DMA slot 6**。
每条 PE 指令区间包含等待时间，DMA 区间从提交延伸到整个请求完成。
点选 DMA 区间可以看到 `request_id`、槽号、总字节数及可选的通知信息。
