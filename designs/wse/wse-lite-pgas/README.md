# WSE-Lite PGAS

WSE-Lite 对 PyPTO 的单设备 PGAS 通信做逐拍仿真。固定 5×8 Mesh 上的 40 个 Core 按行编号，
每个 Core 支持 4 个 PE，每个 PE 有两个 DMA 槽。模型使用 pyCircuit 编写，构建目标为行为级 C++。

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
bash test.sh
bash test.sh --no-build --case workloads/pypto_events --trace build/events.json
```

[测试脚本](test.sh) 默认先调用 [build.sh](build.sh) 编译模型，再验证两份 PE 程序和原生 DMA 记录的读取。
更换输入时可复用已构建的模型。构建和测试命令、退出码及日志保存在 `build/logs/`。

| 负载 | 通信过程 | 观察重点 |
| --- | --- | --- |
| [pypto_dma](workloads/pypto_dma/workload.json) | 两个 PE 从同一远端 Core 拉取数据 | 二维步长、交叉通知、乱序完成 |
| [pypto_events](workloads/pypto_events/workload.json) | PUT 和 GET 重叠，接收端等通知后执行 ADD | 双槽复用、会合和数据就绪的区别 |

## 微架构

- [Mesh](model/mesh.py) 连接 134 条有向链路。[路由器](model/noc.py) 先沿列坐标、再沿行坐标转发。
  每个路由器每拍最多选择一个入口，响应优先于请求，同类可转发入口之间轮询。
  请求和响应各有深度 4、延迟 1 拍的 FIFO，共用每方向每拍一个 Flit 的带宽。
- [DMA 控制器](model/dma.py) 每拍接收四个 PE 各自的队首指令。每个 PE 可以向自己的两个槽提交完整描述符。
  控制器在八个 DMA 槽和四个 PE 的 ADD 之间轮询，每拍向单行传输引擎或计算核心发射一条指令。
- [PGAS 传输引擎](model/pgas.py) 按槽标记在途请求、数据和 ACK。发起端可在等待请求完成时服务其他 Core。
  每个 Flit 最多携带 52 B 有效数据，尾片占一拍。
- [本地虚拟内存](model/memory.py) 只模拟访问地址、长度和一拍延迟。DMA 发起端和服务端各有独立的读写端口。
  [计算核心](model/compute.py) 有两个读口、一个写口和四拍加法流水线。每拍最多处理 13 个 FP32 元素。
  模型不保存实际载荷，不校验算术结果，也不模拟 Bank 冲突。
- [运行器](driver/driver.cpp) 在每拍提交前检查仿真输出。[检查器](driver/checker.hpp) 根据原始描述符
  独立核对行地址、分片、回写、ACK、完成通知和 ADD 流水时序。[泳道图导出器](driver/swimlanes.hpp) 输出 Chrome Trace JSON。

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

使用 [JSON 加载器](driver/pypto.py) 运行。Python 只负责解析文件，
[C++ Driver](driver/replay.hpp) 在 PE 端口上保持当前指令。模型接受 DMA、满足 Event 等待条件、
释放槽位或完成 ADD 后，对应 PE 才推进到下一条指令。
两种输入都使用同一套 Mesh 和 DMA 时序。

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
| `ADD` | `lhs`、`rhs`、`dst` 和 `bytes` 按 4 B 对齐，当前 PE 等到结果写回。其他 PE 和 DMA 可继续执行 |

- `request_id` 是本次运行中每个 Core 内唯一的 64 位请求编号。每 PE 独占两槽，
  编号为 `2 * pe_id` 和 `2 * pe_id + 1`，省略 `slot` 时自动选择空槽。
  提交时已经占满两槽会报错。提交顺序不限制完成顺序。
- 地址使用 32 位字节偏移。行数和行长必须为正，两端步长按相邻行起点计算，
  默认等于 `row_bytes`。源行可以重叠，目标行不能重叠。单个请求按行顺序传输。
  每个 Core 的 DMA 行和 ADD 轮询共用一个发射口。模型按槽标记在途请求和响应。
- `notify_offset` 与 `notify_value` 成对选填。完整 DMA 完成后只通知一次。
  Driver 用稀疏表保存 512 KiB Sync SRAM 中按 4 B 对齐的 32 位同步字，初值为零。
  通知和 SIGNAL 在下一拍对所有 PE 可见，同拍写同一个字会报冲突。
  完成通知表示数据就绪，消费完成及目标区复用需要另行同步。
- 组号 0 至 7。两个 PE 的组定义和两次会合见 [pypto_events](workloads/pypto_events/workload.json)。
- 目前建模单设备内 Core 间 SRAM 搬运。显式 DMA_PUT 是 WSE-Lite 扩展。
  不支持 GM 预取、跨设备 DMA、动态分支或从普通 TLOAD/TSTORE 自动推导 PGAS 请求。
  DMA 控制器产生 Notify 写请求。Driver 提供虚拟 Sync SRAM，处理 SIGNAL、WAIT_FLAG 和 BARRIER，
  未计入同步网络和 Sync SRAM 争用延迟。

### 查看结果

`pypto` 输出模式、完成的 DMA 数、通知数、单 Core 同时在途的最大行数和累计 PE 等待拍数。
`mesh` 输出实际发射的行与 ADD 总数、有效字节、转发跳数和拥塞。
`benchmark` 中的 `cycles` 包含复位，`wall_seconds` 是 C++ 仿真耗时。
在 [Perfetto](https://ui.perfetto.dev/) 中打开 Trace。时间轴上 1 µs 代表一个模拟周期。
展开 **Core 6**，对照 **PE 2**、**PE 3** 与 **DMA slot 4**、**DMA slot 6**。
每条 PE 指令区间包含等待时间，DMA 区间从提交延伸到整个请求完成。
点选 DMA 区间可以看到 `request_id`、槽号、总字节数及可选的通知信息。
