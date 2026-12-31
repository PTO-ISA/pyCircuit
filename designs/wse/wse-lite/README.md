# WSE-Lite

WSE-Lite 用 pyCircuit 逐拍模拟 Calendar Mesh 的通信时序。拓扑固定为 5×8，
节点按行编号 0 至 39。134 条有向链路和节点内的 TX、RX FIFO 均为深度 4、延迟 1 拍。
[workloads/](workloads/) 下每个 case 独占一个目录，行为级 C++ 在启动时读取其中两份输入。
[workload.tsv](workloads/ffn_allgather/workload.tsv) 统一描述通信和本地 ADD 任务，
[calreg.tsv](workloads/ffn_allgather/calreg.tsv) 指定各路由器的预约窗口和装载边界。
两份输入可以独立替换。通信单元支持复制和接收端融合归约，本地计算核心独立执行向量加法。
源节点、落地点、分组、归约树和轮次顺序由 Workload 描述，网络时隙由 CalReg 描述。
切换集合通信算法时复用同一个仿真程序。

| Case | 通信过程 | 覆盖内容 |
| --- | --- | --- |
| [ffn_allgather](workloads/ffn_allgather/) | 32 节点先行后列 AllGather | 两次装表、跨轮复用、并行多播 |
| [allreduce](workloads/allreduce/) | 8 节点三轮二叉树归约、一轮广播 | 三地址归约、4 拍计算流水线、一次装表 |
| [allreduce_overlap](workloads/allreduce_overlap/) | 8 节点分块树归约和广播 | 同轮接收下一块并计算上一块，轮间同步 |
| [broadcast](workloads/broadcast/) | 节点 0 先广播到首行，再沿八列并行广播 | 覆盖全部 40 个节点 |
| [collectives](workloads/collectives/) | 全网行 AllGather、末行三轮 Reduce、全网列 AllGather | 多个 opcode 共用一次装表 |
| [multicast](workloads/multicast/) | 两个源各发两轮 | 分叉路由、非连续地址和尾片 |

Local Memory 只保存一拍的请求元信息。通信独占 1 读 1 写，计算独占 2 读 1 写，每端口每拍最多 52 B，
下一拍返回完成事件。模型不分配载荷数组，地址仍受 32 位字节地址和任务接收范围约束。
可用它分析通信时间、链路占用、分片和同步。模型无法校验实际数值、数据是否初始化、
跨轮覆盖或归约数值，未模拟 Bank 冲突、端口竞争、DDR 或真实浮点运算。

## 构建与运行

本例验证使用的[编译器版本](pycircuit.lock.json)为 `a0a0e4f0` 加上
[复现补丁](pycircuit.patch)。该版本已包含 Table 字段投影修正。
在 Clang 22.1.8 环境中，构建工具链前从仓库根目录执行以下命令，
为 DenseMap 添加显式初始化。构建脚本不会自动修改编译器。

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
默认发射为单线程；设置 `PYC_PARALLEL_DEPTH=1` 重新构建后，根模块中可独立的子调用块
按波次并行执行，运行时用 `PYC_WORKERS=N` 选择线程数。波次的串行耗时超过
`PYC_PAR_MIN_US`（默认 100 µs）时才会改用并行执行。默认值保持单线程生成码不变。

```bash
bash test.sh --no-build
bash tests/test-node.sh
./build/node-driver --long
python3 driver/benchmark.py
```

- `bash test.sh` 会先构建，再运行六个 case、串行对照和接收越界冻结检查。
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
- 归约接收端的 **Read done** 泳道中，`Reduce input` 表示本地操作数读回并进入流水线。
  比较它与 `Write request` 的起点可以看到 4 拍计算延迟。

## 负载输入

每行描述一个节点的一项任务，按从 1 开始的连续轮次排列。每轮每节点最多一条通信任务和一条
`ADD`。同轮按统一启动信号并行执行，文件行序不提供数据依赖。轮号变化表示隐式 Barrier。
通信成员与 ADD 节点的并集共同报到。全员通信完成、计算写回且网络排空后才启动下一轮。

下面是原有通信任务格式，一行可以同时描述发送和接收。
按空白分隔，可用十进制或十六进制，超过 64 位的路由写成十六进制。以下示例中节点 0
通过节点 1 多播给节点 1 和 2，目的地址为各自的 0x2000。每行 192 B，共八行。

```text
# round node opcode red_op dtype members routebits src_addr dst_addr row_count row_bytes src_stride dst_stride rx_base rx_capacity
1 0 1 0 0 0x7 0x3e 0 0x2000 8 192 192 1536 0 0
```

| 字段 | 语义 |
| --- | --- |
| `round node` | 轮号、节点编号 |
| `opcode red_op dtype` | 1、5、6 执行复制，red_op 为 0。2、3、4 执行归约，red_op 取 1 至 4，分别表示 Sum、Max、Min、Prod，dtype 为 1 |
| `members` | 40 位参与掩码。同一装载批次中相同 opcode 共享成员，同一轮还需统一操作和类型 |
| `routebits` | 80 位，每节点两位，高位 P 表示经过，低位 L 表示落地。P 必须构成含源节点的连通无环诱导树。L 必须属于 P 和成员集 |
| `src_addr dst_addr` | 本地源地址和所有落地节点上的目的地址 |
| `row_count row_bytes` | 行数、每行有效字节数。行数为零表示只接收 |
| `src_stride dst_stride` | 相邻行起点的字节间距，各自至少为 row_bytes |
| `rx_base rx_capacity` | 本节点允许写入的起始字节地址和区域长度 |
| `local_addr` | 可选第 16 列，归约接收端的本地操作数基地址。省略时使用本节点的 `rx_base`，显式填 0 表示地址 0 |

未列出的成员由 Driver 自动提交零发送任务，默认接收范围为从 0 开始的
`0xffffffff` 个字节。若要覆盖最高地址，可显式指定接收区域。
Driver 检查地址溢出、同轮写区相交和路由合法性，
按所有远端来源的有效字节计算每节点的 `expected_bytes`。
归约接收端在本地描述符中配置 `local_addr`，发送端只指定源地址和结果地址。
15 列任务默认执行原址归约。旧版同轮多源写同一地址的任务需要按归约层拆分。
同一轮每个结果只能有一个远端贡献，多个源贡献到同一地址时需要拆成多轮。
通信单元只有一个读口，融合归约接收端在该轮必须是零发送节点，也不能自行落地。
普通复制仍允许全双工和自身落地。

[负载生成器](tools/generate.py) 的 `--kind` 支持 `allgather`、`allreduce`、
`broadcast` 等。参与范围为前 `--active-rows` 行，每行 8 个节点。
`--count` 指初始分片的 32 位字数。下面的命令创建独立的临时 case，保留原有输入。

```bash
mkdir -p build/custom
python3 -m tools.generate --kind allreduce --active-rows 5 --count 128 > build/custom/workload.tsv
python3 tools/schedule.py --shared build/custom/workload.tsv > build/custom/calreg.tsv
./build/behavioral/wse-task --case build/custom
```

## 分块 AllReduce 与本地 ADD

[示例](workloads/allreduce_overlap/workload.tsv)将每个节点的 16 KiB 输入切成四个 4 KiB Tile。
每层用普通复制把远端 Tile 放入暂存区，再用独立的三地址加法合并。以下摘自前两轮。

```text
# round node opcode red_op dtype members routebits src_addr dst_addr row_count row_bytes src_stride dst_stride rx_base rx_capacity
1 1 1 0 0 0xff 0xb 0x4000 0x18000 1 4096 4096 4096 0 0
# round node ADD lhs rhs dst bytes
2 0 ADD 0x8000 0x18000 0xc000 4096
2 1 1 0 0 0xff 0xb 0x5000 0x19000 1 4096 4096 4096 0 0
```

第一轮节点 1 把 T0 送到节点 0 的 `0x18000`。第二轮节点 0 读取本地 T0 和刚接收的
T0，结果写到 `0xc000`，同时接收 T1 到 `0x19000`。接收范围沿用未列出成员的默认值。
ADD 的三个地址和正字节数按 4 B 对齐。允许完全原址更新。Driver 拒绝错位重叠、
同轮读取或覆盖 RX 写区、覆盖 TX 读区或融合归约输入。检查只覆盖描述符可见的地址冲突，
跨轮输入来源由负载安排。

| 轮次 | 通信 | 本地 ADD |
| --- | --- | --- |
| 1 | 8 → 4，发送 T0 | 空闲 |
| 2 至 4 | 依次发送 T1 至 T3 | 依次处理 T0 至 T2 |
| 5 | 空闲 | 处理 T3 |
| 6 至 10 | 4 → 2 | 重复同样的五轮编排 |
| 11 至 15 | 2 → 1 | 重复同样的五轮编排 |
| 16 | 节点 0 向全行广播完整结果 | 空闲 |

[计算核心](model/compute.py)在第 t 拍同时读取两个操作数，t+1 拍进入四级流水线，
t+5 拍请求写回，t+6 拍写完成。每拍最多发起 13 个 FP32 元素，尾片按实际长度计。
泳道图可对照同一节点的 `Deliver` 和 `ADD issue` 查看重叠，`ADD done` 表示写完成。
`Wait ADD` 表示通信已结束，节点还在等计算排空。

```bash
./build/behavioral/wse-task --case workloads/allreduce_overlap --trace build/overlap.json
mkdir -p build/serial
python3 -m tools.tiles --words 4096 --tiles 4 --serial > build/serial/workload.tsv
python3 tools/schedule.py build/serial/workload.tsv > build/serial/calreg.tsv
./build/behavioral/wse-task --case build/serial --trace build/serial.json
```

去掉 `--serial` 生成重叠版本。[对照测试](tests/overlap.py)按轮追踪每块的贡献节点，
核对每层真实 RX 与 ADD 的重叠区间、写完成先于退役、两版读写字节相等及总周期变化。
这两个版本都采用独立 ADD。原有 `allreduce` 使用接收端融合归约。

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
工具忽略 ADD 行，连续通信轮的预约输入相同时沿用上一张表。纯计算轮无需窗口，
Driver 用内部启动码 7 同步 ADD 节点。整个负载只有计算时，CalReg 文件可仅含注释。
网络 deadline 只约束通信完成和链路排空，计算可继续运行至写回。`--shared` 将所有轮次放入同一批，按 opcode 合并各轮预约。
用同一份 FFN Workload 对照常驻表模式可执行以下命令。

```bash
python3 tools/schedule.py --shared workloads/ffn_allgather/workload.tsv > build/shared.tsv
./build/behavioral/wse-task --case workloads/ffn_allgather --calreg build/shared.tsv
```

## 三地址归约

以节点 1 向节点 0 发送 256 B 为例，下面两行属于同一轮。第一行是发送任务，
第二行的 `row_count = 0` 表示只接收，其 `rx_base` 和 `local_addr` 指定两个独立的基地址。

```text
# round node opcode red_op dtype members routebits src_addr dst_addr row_count row_bytes src_stride dst_stride rx_base rx_capacity local_addr
1 1 2 1 1 0x3 0xb 0x1000 0x3000 1 256 256 256 0 0 0
1 0 2 1 1 0x3 0x0 0 0 0 0 0 0 0x3000 256 0x2000
```

这两行描述 `Node0[0x3000] = Node0[0x2000] + Node1[0x1000]`。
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

## Tree AllReduce 和 Broadcast

```bash
./build/behavioral/wse-task --case workloads/allreduce --trace build/allreduce.json
./build/behavioral/wse-task --case workloads/broadcast
```

[8 节点任务](workloads/allreduce/workload.tsv) 中奇数节点从 `0x1000`、偶数节点从 `0x2000` 提供 256 B 初始输入。
[常驻表](workloads/allreduce/calreg.tsv) 共装载一次。每轮退役后下一轮重新计时，
后续发送均按描述符从本地内存读取。没有跨轮转发或全局固定等待拍数。

| 轮次 | 发送 → 接收 | 操作 |
| --- | --- | --- |
| 1 | 1 → 0、3 → 2、5 → 4、7 → 6 | 相加写至 `0x3000` |
| 2 | 2 → 0、6 → 4 | 从双方的 `0x3000` 读取，写至 `0x4000` |
| 3 | 4 → 0 | 从双方的 `0x4000` 读取，汇总至 `0x5000` |
| 4 | 0 → 0 至 7 | 从 `0x5000` 广播至各节点的 `0x100` |

归约的单个分片在第 `t` 拍落地后按下表推进。连续分片可以每拍进入一个。
[ReduceUnit](model/reduce.py) 传递地址和长度，所有归约操作共用相同时序。
普通复制从 RX FIFO 直接请求写入，跳过本地读和归约。

| 时刻 | 归约接收端动作 |
| --- | --- |
| t | 进入 RX FIFO |
| t + 1 | 发起本地读 |
| t + 2 | 读完成，进入归约流水线 |
| t + 6 | 发起结果写回 |
| t + 7 | 写完成，提交远端字节 |

CalReg 只预约网络传输。离线工具为归约的 `deadline` 额外预留 1 拍读和 4 拍计算。
节点以实际写回、流水线排空和字节计数判断完成。

[40 节点广播](workloads/broadcast/workload.tsv) 第一轮由节点 0 多播到第 0 行，
第二轮第 0 行各节点读取第一轮的结果，沿各自列多播至其余四行。
[独立测试](tests/reduction.py) 用来源集合核对两种算法的覆盖范围，
并从 AllReduce Trace 检查连续五个分片的流水时序和末拍写回。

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
   远端计量达标和本地流水线排空。独立 ADD 也必须完成写回。全员完成且网络排空才允许退役。

[Driver](driver/driver.cpp) 每拍读取模型状态。[检查器](driver/checker.hpp) 独立按行号
和分片位置推导地址，检查每次访问及完成时序、注入、链路和落地。
[统计](driver/statistics.hpp) 按轮输出以下指标。

- `task_cycles` 从启动命令后的第一拍到退役，含报到和准备。总 `cycles`
  还包含复位、Calendar 装载和启动命令。`setup_cycles` 单列复位和装表开销。仿真墙钟时间与模型周期分开报告。
- `tx_bytes`、`rx_bytes` 和对应 Flit 数统计源注入和远端接收。
  `reduce_bytes` 统计进入归约流水线的本地操作数字节。
  `add_bytes` 统计独立 ADD 的结果字节。总 `read_bytes` 和 `write_bytes` 含 ADD 的两读一写，
  `delivery_ratio` 只使用通信写入量除以源注入量。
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
| [tests/](tests/) | 组件测试、[两轮 FFN 检查](tests/ffn.py)和[归约与广播检查](tests/reduction.py) |
| [scripts/](scripts/) | 构建环境和命令日志 |
| `build/` | 生成源码、可执行文件和日志，均不进入版本库 |
