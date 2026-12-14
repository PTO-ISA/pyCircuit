# WSE-Lite

WSE-Lite 用 pyCircuit 逐拍模拟 Calendar Mesh 的通信时序。拓扑固定为 5×8，
节点按行编号 0 至 39。134 条有向链路和节点内的 TX、RX FIFO 均为深度 4、延迟 1 拍。
[workloads/](workloads/) 下每个 case 独占一个目录，行为级 C++ 在启动时读取其中两份输入。
[workload.tsv](workloads/ffn_allgather/workload.tsv) 描述发送者、路由、字节数和地址，
[calreg.tsv](workloads/ffn_allgather/calreg.tsv) 指定各路由器的预约窗口和装载边界。
两份输入可以独立替换。

| Case | 通信过程 | 覆盖内容 |
| --- | --- | --- |
| [ffn_allgather](workloads/ffn_allgather/) | 32 节点先行后列 AllGather | 两次装表、跨轮复用、并行多播 |
| [collectives](workloads/collectives/) | 40 节点行 AllGather、末行 Reduce、列 AllGather | 多个 opcode 共用一次装表、同地址归约 |
| [multicast](workloads/multicast/) | 两个源各发两轮 | 分叉路由、非连续地址和尾片 |

Local Memory 只保存一拍的请求元信息。每节点每拍可同时读、写各一个 Flit，
下一拍返回完成事件。模型不分配载荷数组，地址仍受 32 位字节地址和任务接收范围约束。
可用它分析通信时间、链路占用、分片和同步。模型无法校验实际数值、数据是否初始化、
跨轮覆盖或归约数值，未模拟 Bank 冲突、DDR 和计算核。

## 构建与运行

本例验证使用的[编译器版本](pycircuit.lock.json)为 `6a96db1c` 加上
[复现补丁](pycircuit.patch)。补丁显式初始化 DenseMap，并修正行为级 C++ 读取
Table 记录中非首字段的问题。构建脚本不会自动修改编译器。
在本 PR 的干净检出中，从仓库根目录执行以下命令后再构建工具链。

```bash
git apply --check designs/wse/wse-lite/pycircuit.patch
git apply designs/wse/wse-lite/pycircuit.patch
```

按[安装说明](../../../docs/getting-started/installation.md)在当前仓库构建 CompilerDev
和 Runtime，使用 Python 3.11+ 与 C++20。构建目录默认为仓库根目录下的
`.pycircuit_out/build`，可用 `PYC_BUILD_DIR` 指向本源码树的其他构建目录。

```bash
cd designs/wse/wse-lite
bash build.sh
./build/behavioral/wse-task --case workloads/ffn_allgather
```

[build.sh](build.sh) 独立编译模型源单元，链接为 `mesh.Mesh`，从验证后的 GFIR
只生成行为级 C++。省略输入参数时从当前目录的 `workloads/ffn_allgather/` 读取默认输入。
`--case DIR` 接受任意 case 目录，换负载无需重新构建。

```bash
bash test.sh --no-build
bash tests/test-node.sh
./build/node-driver --long
python3 driver/benchmark.py
```

- `bash test.sh` 会先构建，再运行三个 case 和接收越界冻结检查。
  默认回归直接读取各目录中的输入文件。显式设置 `WSE_ACTIVE_ROWS` 或 `WSE_COUNT` 时，
  脚本会在 `build/collectives/` 生成临时组合用例。单独运行一个 case 可用
  `bash test.sh --no-build --case workloads/multicast`。
- 节点测试单独链接 VirtualMemory 和 Node，检查双端口时序、长流去重和错误 epoch。
  `--long` 让该节点的 TX 与 RX 各传输 100 MiB。
- 构建和测试命令、退出码及输出记录在 `build/logs/`。性能测量运行两轮 FFN，
  排除一次预热后取七次仿真吞吐的中位数，写入 `build/logs/benchmark.json`。

## 导出泳道图

```bash
./build/behavioral/wse-task --case workloads/ffn_allgather --trace build/ffn_trace.json
```

在 [Perfetto](https://ui.perfetto.dev/) 中选择 **Open trace file**，打开
`build/ffn_trace.json`。也可在 `bash test.sh --no-build --case 目录` 后追加
`--trace 输出路径`。不传 `--trace` 时，仿真程序只输出原有统计。

[导出器](driver/swimlanes.hpp) 使用 Chrome Trace JSON 格式，**时间轴上 1 µs 代表
1 个模拟周期**，不代表芯片实际时钟频率。时间从复位开始，跨轮连续。点击区间可查看
`round`、`opcode`、`epoch`、`start_cycle` 和 `cycles`。

- 展开 **WSE-Lite overview** 查看轮次、全局同步和各节点状态。用 `Accept` 和
  `Wait` 观察错峰报到，用 `Done` 和 `Retire` 区分本地完成与全局退役。
- 展开 **Node 0 (0,0)** 等节点组查看并行的访存请求、完成、TX 注入、RX 落地和
  每条出链路的传输。RX 包含自身副本。连续活动合并为一个区间，空拍保留为空白。
  访存地址跳变时另起区间，`address` 和 `bytes` 记录起始地址和有效字节总数。
- **Calendar (planned)** 显示 CalReg 文件为该节点预约的时隙，按实际运行区间截断。
  `source` 是发送节点，`ports` 为允许入口的位掩码。预约可以空闲，实际流量看
  TX、RX 和 Link 泳道。

## 负载输入

每行描述单个节点在一轮中的发送和接收。轮次从 1 开始连续排列，每轮每节点最多一条。
按空白分隔，可用十进制或十六进制，超过 64 位的路由写成十六进制。以下示例中节点 0
通过节点 1 多播给节点 1 和 2，目的地址为各自的 0x2000。每行 192 B，共八行。

```text
# round node opcode red_op dtype members routebits src_addr dst_addr row_count row_bytes src_stride dst_stride rx_base rx_capacity
1 0 1 0 0 0x7 0x3e 0 0x2000 8 192 192 1536 0 0
```

| 字段 | 语义 |
| --- | --- |
| `round node` | 轮号、节点编号 |
| `opcode red_op dtype` | 1、5、6 执行复制，red_op 为 0。2、3、4 允许同地址归约，red_op 取 1 至 4，分别表示 Sum、Max、Min、Prod，dtype 为 1 |
| `members` | 40 位参与掩码。同一装载批次中相同 opcode 共享成员，同一轮还需统一操作和类型 |
| `routebits` | 80 位，每节点两位，高位 P 表示经过，低位 L 表示落地。P 必须构成含源节点的连通无环诱导树。L 必须属于 P 和成员集 |
| `src_addr dst_addr` | 本地源地址和所有落地节点上的目的地址 |
| `row_count row_bytes` | 行数、每行有效字节数。行数为零表示只接收 |
| `src_stride dst_stride` | 相邻行起点的字节间距，各自至少为 row_bytes |
| `rx_base rx_capacity` | 本节点允许写入的起始字节地址和区域长度 |

未列出的成员由 Driver 自动提交零发送任务，默认接收范围为从 0 开始的
`0xffffffff` 个字节。若要覆盖最高地址，可显式指定接收区域。
Driver 检查地址溢出、复制写区相交和路由合法性，
按所有远端来源的有效字节计算每节点的 `expected_bytes`。归约允许多个源写同一地址，
每个贡献均占用接收和写端口，暂不另加算术延迟。

[负载生成器](tools/generate.py) 可生成自定义规模的组合通信。
`--count` 指初始分片的 32 位字数。下面的命令创建独立的临时 case，保留原有输入。

```bash
mkdir -p build/custom
python3 -m tools.generate --active-rows 4 --count 64 > build/custom/workload.tsv
python3 tools/schedule.py --shared build/custom/workload.tsv > build/custom/calreg.tsv
./build/behavioral/wse-task --case build/custom
```

## CalReg 输入

用 `--tasks FILE` 可直接指定任务文件，默认读取该文件同目录的 `calreg.tsv`。
`--calreg FILE` 可覆盖 `--case` 或 `--tasks` 对应的排程。
文件缺失或预约不匹配会报错，Driver 不会自动排程或填补窗口。

例如，给上面的 0 → 1 → 2 多播配置以下时隙。每行 192 B 分成四片，八行共占 32 拍。

```text
# load first_round
# schedule opcode members arm deadline
# window node start duration source ports
load 1
schedule 1 0x7 8 51
window 0 9 32 0 1
window 1 10 32 0 16
window 2 11 32 0 16
```

- `load` 指定从哪一轮起启用本批配置，从 1 开始递增。一批可包含多个不同 opcode 的
  `schedule`，后续轮次沿用当前批次，直到下一个 `load`。每次装载均包含一次真实复位，
  清空旧表和 epoch 计数器。只有前一轮全部写回并退役后才能开始下一批。
- `schedule` 规定参与掩码、准备期和超时 tick。arm 至少为 8，首个有效窗口最早
  从 tick `arm + 1` 开始。每轮全员报到后 tick 从 0 开始。
- `window` 属于最近的 `schedule`。指定节点、起始 tick、持续拍数、源节点和入口掩码。
  本地、北、东、南、西依次对应 1、2、4、8、16。每节点每 opcode 最多 64 个窗口，
  窗口不可重叠。源端取第一个本地窗口，沿途每跳增加一拍。

[离线排程工具](tools/schedule.py) 仅依赖 Python 标准库，可由手写排程或外部编译器替换。
它在已有预约之间寻找可容纳整棵树的最早空档，允许无冲突的树同时发送。
默认每轮独立装表，`--shared` 将所有轮次放入同一批，按 opcode 合并各轮预约。
用同一份 FFN Workload 对照常驻表模式可执行以下命令。

```bash
python3 tools/schedule.py --shared workloads/ffn_allgather/workload.tsv > build/shared.tsv
./build/behavioral/wse-task --case workloads/ffn_allgather --calreg build/shared.tsv
```

## FFN AllGather

[Mesh 拓扑](figures/mesh-5x8.png) · [两轮通信](figures/ffn-allgather.png) ·
[首波行多播](figures/ffn-row-wave1.png) · [首波列多播](figures/ffn-col-wave1.png)

在本地浏览器打开 [Mesh 回放](figures/ffn-mesh.html)，可逐拍查看发送、转发和落地。
页面使用随附的拓扑图和默认 FFN 排程的 Trace 快照。更换输入后请导出新的泳道图。

[FFN 输入](workloads/ffn_allgather/workload.tsv) 使用前四行的 32 个节点，共 64 条描述符。
两轮都使用 opcode 1。[配套 CalReg](workloads/ffn_allgather/calreg.tsv) 分批装载，
第一轮四行并行，第二轮八列并行。第二轮 `src_addr` 与第一轮的接收区起点相同。
两轮之间没有拷贝或回填数据。虚拟内存只模拟访问时序，不验证复位前后的数据内容。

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

参考 [PR393 Calendar 方案](https://github.com/PTO-ISA/pyCircuit/blob/e275740be06d6e80e1fbc03998dc5f14b0a754d8/designs/wse/wse_pr393/docs/design/wse-calendar-scheme.md)
和[白皮书第 5 节](https://github.com/PTO-ISA/pyCircuit/blob/e275740be06d6e80e1fbc03998dc5f14b0a754d8/designs/wse/wse_pr393/docs/design/wse-system-architecture-whitepaper.md)。
WSE-Lite 通过源节点的 L 位写入自身副本。PR393 示例另做本地复制。
同一批内同 opcode 的 epoch 逐轮递增。分批装载时每批从 1 重新开始。
周期数受静态排程和换表开销影响，不能直接与 PR393 控制模型对比。

## 微架构与计量

1. [对齐域](model/align.py) 在启动前装载各 opcode 的 Calendar，首次启动后锁定至复位。
   每轮一次只运行一个域。Driver 按节点编号每隔三拍提交一份任务，所有成员报到后统一
   从 tick 0 开始。各成员更新该 opcode 的 8 位 epoch，先登记 RX，再准备 TX。
2. [TX](model/tx.py) 按行独立分片。沿用 [PR393 包头约定](https://github.com/PTO-ISA/pyCircuit/blob/e275740be06d6e80e1fbc03998dc5f14b0a754d8/designs/wse/wse_pr393/src/wse_model/noc/flit.py)，
   每拍链路 64 B，头部 12 B，有效载荷最多 52 B。尾片也占一拍。源编号、分片编号、
   目的地址等仿真元信息不另占带宽。每个在途读请求都预占一个 TX FIFO 位置。
3. [CalReg 加载器](driver/calreg.hpp) 核对文件中的成员、路由树各跳的到达时间、
   入口和窗口长度。预约允许留空，未使用的时隙不会触发发送。
4. [CalReg](model/calendar.py) 逐拍选择窗口。[Router](model/router.py) 检查来源、
   入口和分片序号，每拍最多接受一个入口，可同时落地和转发到多个方向。
   采用硬预约，冲突、出口无空间、错误时隙或超时会锁存故障，不动态重排。
5. [RX](model/rx.py) 按源维护下一个分片序号，丢弃重复分片，遇到序号跳跃、
   越界或错误 epoch 则报错。仅在[虚拟内存](model/memory.py)返回写完成后计入
   远端有效字节，本地副本只计入写流量。[Node](model/node.py) 等待发送结束、
   远端计量达标和本地流水线排空。全员完成且网络排空才允许退役。

[Driver](driver/driver.cpp) 每拍读取模型状态。[检查器](driver/checker.hpp) 独立按行号
和分片位置推导地址，检查每次访问及完成时序、注入、链路和落地。
[统计](driver/statistics.hpp) 按轮输出以下指标。

- `task_cycles` 从启动命令后的第一拍到退役，含报到和准备。总 `cycles`
  还包含复位、Calendar 装载和启动命令。`setup_cycles` 单列复位和装表开销。仿真墙钟时间与模型周期分开报告。
- `tx_bytes`、`rx_bytes` 和对应 Flit 数统计源注入和远端接收。
  `read_bytes`、`write_bytes` 统计完成访问，`delivery_ratio` 为总写入量除以源注入量。
- `link_utilization` 为链路传输总拍数除以 134 条链路的可用总拍数。
  `fifo_avg`、`fifo_peak` 按链路和节点收发共 214 个 FIFO 的逐拍占用统计。
  `reserved_slots`、`used_slots`、`idle_slots` 只统计该轮实际运行期间的路由预约。

## 文件职责

| 目录 | 内容 |
| --- | --- |
| [model/](model/) | pyCircuit 微架构，[固定参数](model/config.py)、[接口类型](model/types.py)和[静态连线](model/mesh.py) |
| [driver/](driver/) | 行为级 C++ 入口、[负载解析](driver/workload.hpp)、[端口映射](driver/ports.hpp)、装表、校验和统计 |
| [workloads/](workloads/) | 每个 case 的 `workload.tsv` 和 `calreg.tsv` |
| [tools/](tools/) | 离线生成任务和排程 |
| [tests/](tests/) | 组件测试与[两轮 FFN 独立检查](tests/ffn.py) |
| [scripts/](scripts/) | 构建环境和命令日志 |
| `build/` | 生成源码、可执行文件和日志，均不进入版本库 |
