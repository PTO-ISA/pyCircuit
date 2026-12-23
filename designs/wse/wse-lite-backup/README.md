# WSE-Lite

用同一份静态指令流回放单个 Core 或 5×8 Mesh 上的全部 40 个 Core。每个 Core 有四个 PE，
每个 PE 独立拥有 Cube、Vec、LSU 和两个 DMA 槽。模型使用 pyCircuit 编写，只生成行为级 C++。

**V1 用于验证指令接收、分发和完成。** PTO 执行单元固定一拍，不执行真实运算，也不等待 Tile 就绪。
Calendar 和 PGAS 共享链路，模拟分片、路由、拥塞、写回和完成事件。混合程序的总周期不能作为硬件性能预测。

## 统一负载入口

每个用例的 [workload.json](workloads/mixed/workload.json) 给出全部 PE 的静态程序。
每个 `pes[]` 记录包含 `core_id`、`pe_id` 和有序的 `instructions`。
PTO、PGAS、Calendar 和同步操作可以出现在同一条流中。只有 Calendar 操作携带 `round`。
跨 PE 的相对顺序由程序中的等待、通知和对齐决定，JSON 中 PE 的排列顺序不决定时序。

包含 Calendar 网络通信时，另提供同目录的 [calreg.json](workloads/mixed/calreg.json)。
它只规定各路由器的预约窗口，可以独立替换。纯 PTO、PGAS 和仅本地会合的程序无需装表。
`trace.json` 是可选的输出文件。

[加载器](driver/pypto.py) 在运行时读取 JSON，将解码后的 PE 指令和可选的装表命令
通过标准输入传给 C++ 仿真器。[Replay](driver/replay.hpp) 在仿真开始前按轮汇总
POST 中的描述符并检查成员、指令顺序和预约。运行中每个 PE 由自己的 PC 取指，
只有执行到 POST 才向本核登记任务。更换程序或排程无需重新编译。

## 快速运行

按[安装说明](../../../docs/getting-started/installation.md)在当前仓库构建 CompilerDev 和 Runtime。
使用 Python 3.11+ 和 C++20。默认构建目录为仓库根目录下的 `.pycircuit_out/build`，
可用 `PYC_BUILD_DIR` 指定本源码树的其他构建目录。

```bash
cd designs/wse/wse-lite-backup
# 只编译一个 Core，回放 Core 0 的四条流
bash test.sh --target core
bash test.sh --target core --no-build --core-id 0 --case workloads/pto_mixed --trace build/core-mixed.json

# 默认目标是 SoC，运行三种模式的回归
bash test.sh
bash test.sh --no-build --case workloads/mixed --trace build/mixed.json
bash test.sh --no-build --case workloads/ffn_allgather --trace build/ffn.json
bash test.sh --no-build --case workloads/allreduce --trace build/allreduce.json
```

[测试脚本](test.sh) 先调用 [build.sh](build.sh) 编译所选目标，再执行相应的回归。
单核与整网产物分别位于 `build/core/behavioral/` 和 `build/behavioral/`。换输入可使用 `--no-build`。
构建和测试命令、退出码及日志保存在 `build/logs/`。

| 负载 | 通信过程 | 观察重点 |
| --- | --- | --- |
| [mixed](workloads/mixed/workload.json) | Calendar、PGAS PUT/GET 和 PTO 并发 | [同向抢占和不同方向并行](workloads/mixed/trace.json) |
| [ffn_allgather](workloads/ffn_allgather/workload.json) | 32 核先行后列多播 | 轮间重装 CalReg |
| [calendar_allreduce](workloads/calendar_allreduce/workload.json) | 8 核树形归约后广播 | 接收端融合归约 |
| [allreduce_overlap](workloads/allreduce_overlap/workload.json) | 分块通信和本地 TADD | 接收和计算重叠 |
| [broadcast](workloads/broadcast/workload.json) | 从 0 号核广播到 40 核 | 两轮多播 |
| [multicast](workloads/multicast/workload.json) | 两源多播 | 分支和非整片尾部 |
| [collectives](workloads/collectives/workload.json) | 多个集合操作 | 同次装载的不同 opcode |
| [allreduce](workloads/allreduce/workload.json) | 40 个 Core 对本地 FP32 张量做树形求和并广播 | 四条行带独立推进、DMA 通知和接收端 TADD |
| [tp40_matmul](workloads/tp40_matmul/workload.json) | 40 个 Core 沿 K 维切分矩阵乘，随后做树形 AllReduce | 160 条 PE 指令流、部分和来源与结果广播 |
| [pto_mixed](workloads/pto_mixed/workload.json) | Core 0 四个 PE 并行回放，PE 0 向 Core 8 发 PUT，Core 8 等通知后执行向量指令 | 四 PE 独立发射、Shared Tile 参数、跨核通知 |
| [pypto_dma](workloads/pypto_dma/workload.json) | 两个 PE 从同一远端 Core 拉取数据 | 二维步长、交叉通知、乱序完成 |
| [pypto_events](workloads/pypto_events/workload.json) | PUT 和 GET 重叠，接收端等通知后执行两次 TLOAD、TADD 和 TSTORE | 双槽复用、会合和数据就绪的区别 |

## 共享 Mesh 和混合指令流

[Mesh](model/soc/mesh.py) 有 134 条有向链路，每方向每拍最多传送一片 64 B 的 Flit，
其中有效负载上限 52 B。各方向的 Calendar、PGAS 响应和 PGAS 请求分别使用独立 FIFO，
深度 4，延迟 1 拍。[Calendar 转发](model/calendar/reservation.py)按 CalReg 放行，
用 RouteBits 指定多播和落地。一次多播需要的所有方向同拍取得，预约冲突会报错。
[动态路由器](model/soc/router.py)逐方向扣除实际使用的 Calendar 带宽，
再依次服务 PGAS 响应、请求，同类可发送入口轮询。空预约可复用。
连续满载的 Calendar 可使同方向 PGAS 长时间等待。

[混合指令流](workloads/mixed/workload.json) 中，Core 0 和 Core 1 的 PE 0
在 POST 中分别给出发送和接收参数。同时两个核的 PE 1 回放 PGAS 指令。
每个参与核由 PE 0 负责集合操作。以下是模拟器伪操作，`round` 从 1 开始。

| 操作 | PE 何时继续执行 |
| --- | --- |
| `CALENDAR_POST_RECEIVE` | 本核接受本轮收发描述符，登记目标范围和预期字节数 |
| `CALENDAR_ALIGN` | 所有参与者登记并报到，统一开始本轮计时，TX 根据预约自动发送 |
| `CALENDAR_DRAIN_SEND` | 本地 TX 已注入全部分片。远端写入可能仍在途 |
| `CALENDAR_WAIT_RECEIVE` | 本地预期的远端和自身分片已全部写回 |
| `CALENDAR_WAIT_ROUND` | 本轮成员完成且 Calendar 网络排空 |

每轮每个成员按顺序提交一次 POST 和 ALIGN。发送几何、源地址和路由随描述符预装，
源数据依赖须在 ALIGN 前满足。PGAS 仍使用现有的事件、通知和同步指令，
不参加 Calendar 对齐。重装表只影响已退役的 Calendar 域，保留各 PE 的 PC 和 PGAS 在途请求。
退出前需要全部指令流结束且两种网络流量均排空。单核目标仅支持 PTO 和 PGAS。

在 Perfetto 打开混合 Trace，查看 Core 0 的两条 Link 泳道。
`0 → 1` 上 832 B 的 Calendar 传输占 16 拍，前后分别是 PGAS 请求。
同一时段 `0 → 8` 的 PGAS 仍持续转发。Core 1 在写回后加载数据并执行 TADD。
[混合测试](tests/mixed.py)检查这些时序关系。

[架构依据](https://github.com/PTO-ISA/wse-model/blob/1361e38/docs/design/wse-system-architecture-whitepaper.md#L332)
采用白皮书 v0.3 的链路优先级。单时钟仿真给各引擎独立的虚拟 SRAM 端口，
地址和长度可见，不保存数据。暂未模拟跨时钟域、Bank 竞争、TMU 代际和真实 Tile 发布。
跨引擎地址复用与依赖由输入程序保证。

## 40 核 AllReduce

[静态程序](workloads/allreduce/workload.json) 假设每核 SRAM 的字节地址 0 已有一份
128×32 FP32 张量。四个 PE 各处理 32 行，每条行带 4 KiB。先在每行的八个 Core 内归约，
再由五个行首向 Core 0 归约。接收端等到写回通知后，执行两次 `TLOAD`、`TADD` 和
`TSTORE`。各行带沿反向树独立广播，结果原地覆盖输入。全程无需全局 Barrier。

可直接查看 [40 核泳道图总览](workloads/allreduce/overview.svg)，或用 Perfetto 打开
[完整 Trace](workloads/allreduce/trace.json)。完成 SoC 构建后，在本项目目录执行以下命令可重新导出 Trace。

```bash
bash test.sh --no-build --case workloads/allreduce --trace workloads/allreduce/trace.json
```

## TP40 矩阵乘

在本项目目录执行 [TP40 测试](tests/tp40_matmul.py)，读取[静态指令流](workloads/tp40_matmul/workload.json)，运行 SoC 并检查输出分片。
已构建 SoC 时可以跳过第一步。

```bash
bash build.sh
python3 tests/tp40_matmul.py
```

测试直接使用 `workloads/tp40_matmul/workload.json`，将 Perfetto 泳道图写入
`build/tp40_matmul/trace.json`。只重放时可运行
`bash test.sh --no-build --case workloads/tp40_matmul`。

修改[负载生成器](workloads/tp40_matmul/generate.py)后，运行
`python3 workloads/tp40_matmul/generate.py` 更新同目录下的 `workload.json`。
正常测试和重放会保留对输入文件的手动修改。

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
[四 PE 用例](workloads/pto_mixed/workload.json) 将各条流内联在 `instructions` 中。
兼容外部采集程序时，也可使用 `manifest.json`，各 PE 的 `trace_file` 相对于清单目录，
指向每行一条指令的 JSONL 文件。同一条流只能选择一种存储形式。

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
  每个输出方向每拍最多选择一个入口，本地每拍最多接收一个 PGAS 包。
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

## Calendar 任务和装表

`CALENDAR_POST_RECEIVE` 同时描述本核的发送和接收。每个成员在 PE 0 上显式执行
POST 和 ALIGN，未发送数据的成员也要提交。ALIGN 之后，发送由 CalReg 指定的窗口触发。
以下片段来自[混合用例](workloads/mixed/workload.json)，Core 0 向 Core 1 发送 832 B。

```json
{
  "core_id": 0, "pe_id": 0,
  "instructions": [
    {
      "op": "CALENDAR_POST_RECEIVE", "round": 1,
      "opcode": 1, "members": "0x3", "routebits": "0xe",
      "src_addr": 0, "dst_addr": 4096, "row_count": 1, "row_bytes": 832,
      "rx_capacity": 0
    },
    {"op": "CALENDAR_ALIGN", "round": 1},
    {"op": "CALENDAR_DRAIN_SEND", "round": 1}
  ]
}
```

| POST 字段 | 含义 |
| --- | --- |
| `round` | 全部 Calendar 轮次从 1 连续编号，每个核只提交自己参加的轮次 |
| `opcode` | 1、5、6 为复制，2、3、4 为接收端融合归约，7 为无网络传输的本地会合 |
| `red_op`、`dtype` | 默认均为 0。归约要求 dtype 为 1，red_op 取 1 至 4，分别表示 Sum、Max、Min、Prod |
| `members` | 40 位成员掩码。同轮的 opcode、操作、类型和成员必须一致，同一装载批次内相同 opcode 共用成员 |
| `routebits` | 80 位，每节点两位，高位 P 表示经过，低位 L 表示落地。P 构成含源节点的连通无环诱导树，L 必须同时属于 P 和成员集 |
| `src_addr`、`dst_addr` | 本核源地址和所有落地核的目的地址，默认 0 |
| `row_count`、`row_bytes` | 行数和每行有效字节。省略行数或填 0 表示不发送，此时可省略路由和发送参数 |
| `src_stride`、`dst_stride` | 相邻行起点的字节间距，各自默认等于 row_bytes，不能更小 |
| `rx_base`、`rx_capacity` | 本节点允许写入的起始地址和字节数，默认从 0 开始的 4294967295 字节 |
| `local_addr` | 融合归约接收端的本地输入基地址。省略时使用 rx_base，显式填 0 表示地址 0 |
| `fence` | 默认 false。为 true 时，本轮退役还需等待本 PE 到达同轮 CALENDAR_WAIT_ROUND |

地址和长度以字节为单位，使用 JSON 整数。建议 `members` 和 `routebits` 使用十六进制字符串，
避免大整数丢失精度。Driver 检查路由、地址范围和同轮写区冲突，并从所有发送端推导接收字节数。
普通复制支持全双工和自身落地。融合归约接收端在该轮不能发送或自行落地，每个结果只能有一个远端贡献。
多个来源要归约到同一个地址时需要拆成多轮。

[分块 AllReduce](workloads/allreduce_overlap/workload.json) 把上一块的两条 TLOAD、TADD 和 TSTORE
直接排在下一块的 ALIGN 和 WAIT_ROUND 之间。每组处理至多 52 B，最后一块使用 opcode 7 会合。
启用 fence 时，加载器对带有显式 addr 和 bytes 的连续 TLOAD、TSTORE 检查当前 PE 未完成的
Calendar 收发区冲突。这不能代替跨 PE 数据依赖分析。接收端[融合归约](model/calendar/reduce.py)
仍由四拍流水线执行。

[负载生成器](tools/generate.py) 支持 AllGather、AllReduce、Broadcast 等。参与范围为前
`--active-rows` 行，每行 8 个节点。`--count` 指初始分片的 32 位字数。以下命令生成并运行一个独立用例。

```bash
mkdir -p build/custom
python3 -m tools.generate --kind allreduce --active-rows 5 --count 128 > build/custom/workload.json
python3 tools/schedule.py --shared build/custom/workload.json > build/custom/calreg.json
bash test.sh --no-build --case build/custom
```

## CalReg 输入

`--tasks FILE.json` 可以直接指定程序文件，`--calreg FILE` 覆盖默认排程。
使用 Calendar 网络通信时，缺少排程或预约不匹配都会报错。Driver 不会自动排程或填补窗口。
上面 832 B 的单行传输分成 16 片，经过一跳。对应的 [CalReg](workloads/mixed/calreg.json) 如下。

```json
{
  "loads": [{
    "first_round": 1,
    "schedules": [{
      "opcode": 1, "members": "0x3", "arm": 8, "deadline": 48,
      "windows": [
        {"node": 0, "start": 9, "duration": 16, "source": 0, "ports": 1},
        {"node": 1, "start": 10, "duration": 16, "source": 0, "ports": 16}
      ]
    }]
  }]
}
```

- `first_round` 从 1 开始递增，指定从哪一轮启用本批配置。每批可装载多个 opcode 的排程，后续轮次沿用至下次重装。重装须等前一轮退役，保留 epoch 计数器。
- `schedules` 中每项规定参与掩码、准备期和超时 tick。arm 至少为 8，首个有效窗口最早从 tick `arm + 1` 开始。每轮全员报到后 tick 从 0 开始。deadline 只约束通信完成和链路排空。
- `windows` 指定节点、起始 tick、持续拍数、源节点和入口掩码。本地、北、东、南、西对应 1、2、4、8、16。每节点每 opcode 最多 64 个窗口，窗口不可重叠。源端取第一个本地窗口，沿途每跳增加一拍。

[离线排程工具](tools/schedule.py) 读取内联的 POST 指令，在已有预约之间寻找能容纳整棵树的最早空档。
连续通信轮的预约输入相同时沿用上一张表。opcode 7 无需窗口。可使用 `--shared` 按 opcode 合并各轮预约，
用同一份 FFN 程序对照常驻表模式。

```bash
python3 tools/schedule.py --shared workloads/ffn_allgather/workload.json > build/shared.json
bash test.sh --no-build --case workloads/ffn_allgather --calreg build/shared.json
```

## 三地址归约

下面是同一轮中两个核各自的 POST 指令。Core 1 向 Core 0 发送 256 B，Core 0 在本地读出另一个操作数。
两条指令分别放在对应 PE 0 的指令流中，之后各自执行 ALIGN。

```json
[
  {"op": "CALENDAR_POST_RECEIVE", "round": 1, "opcode": 2, "red_op": 1, "dtype": 1,
   "members": "0x3", "routebits": "0xb", "src_addr": 4096, "dst_addr": 12288,
   "row_count": 1, "row_bytes": 256},
  {"op": "CALENDAR_POST_RECEIVE", "round": 1, "opcode": 2, "red_op": 1, "dtype": 1,
   "members": "0x3", "rx_base": 12288, "rx_capacity": 256, "local_addr": 8192}
]
```

这两条指令描述 `Node0[0x3000] = Node0[0x2000] + Node1[0x1000]`。
对于每个分片，RX 将结果地址相对于接收区起点的偏移加到本地输入基地址上。

```text
offset      = flit.dst_addr - task.rx_base
local_read  = task.local_addr + offset
writeback   = flit.dst_addr
```

本地输入与结果共享行距和分片布局。允许完全原址或输入输出分离，Driver 会拒绝
32 位读地址溢出和同轮错位重叠的读写区。每个接收端可以独立选择本地输入地址。
RX 在读请求发出时保存结果地址，读完成后将结果地址随长度送入计算流水线。
`local_addr` 不进入 Flit，路由和 CalReg 窗口不变。

## FFN AllGather

[Mesh 拓扑](figures/mesh-5x8.png) · [两轮通信](figures/ffn-allgather.png) ·
[首波行多播](figures/ffn-row-wave1.png) · [首波列多播](figures/ffn-col-wave1.png)

在本地浏览器打开 [Mesh 回放](figures/ffn-mesh.html)，可逐拍查看发送、转发和落地。
页面使用随附的拓扑图和默认 FFN 排程的 Trace 快照。更换输入后请导出新的泳道图。

[FFN 输入](workloads/ffn_allgather/workload.json) 使用前四行的 32 个节点，共 64 条描述符。
两轮都使用 opcode 1。[配套 CalReg](workloads/ffn_allgather/calreg.json) 分批装载，
第一轮四行并行，第二轮八列并行。第二轮 `src_addr` 与第一轮的接收区起点相同。
两轮之间没有拷贝或回填数据。虚拟内存只模拟访问时序，不验证数据内容。

| 每节点 | 行 AllGather | 列 AllGather |
| --- | ---: | ---: |
| 组数 × 组内节点 | 4 × 8 | 8 × 4 |
| 源地址 | 0x0000 | 0x2000 |
| 目的地址 | 0x2000 + col × 192 | 0x8000 + row × 1536 |
| 行数 × 每行字节 | 8 × 192 | 8 × 1536 |
| 源行距 / 目的行距 | 192 / 1536 | 1536 / 6144 |
| 发送 Flit 数 | 32 | 240 |
| 远端接收字节 | 10,752 | 36,864 |
| 含自身副本的写入字节 | 12,288 | 49,152 |

[独立检查器](driver/calendar/checker.hpp)按源、路由树与分片几何验证每拍的传输和写回，
[统计](driver/calendar/statistics.hpp)逐轮输出链路使用、访存字节与等待拍数。
运行 `bash tests/test-node.sh` 后可用 `build/node-driver --long` 检查 100 MiB 长流。
