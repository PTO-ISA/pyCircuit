# WSE-Lite 模型规格

从整张 Mesh 开始，沿着一块 Tile 的传输路径，看生产者如何发送、消费者如何写回并唤醒等待指令。

## 1. WSE-Lite 整体架构

默认的 **3×3 Mesh 有 9 个独立计算节点和 24 条单向物理链路**，节点编号为 `3 * y + x`。
[5×8 Mesh](../model/mesh_5x8.py) 有 40 个节点，编号为 `8 * y + x`，X 范围为 0 到 7，Y 范围为 0 到 4。两种 Mesh 使用相同的节点架构和 BSP 语义。

```text
             WSE-Lite
 ┌───────────────────────────────────────────┐
 │                                           │
 │   ┌────────┐    ┌────────┐    ┌────────┐  │
 │   │ Node 0 │◄──►│ Node 1 │◄──►│ Node 2 │  │
 │   │ (0,0)  │    │ (1,0)  │    │ (2,0)  │  │
 │   └───┬────┘    └───┬────┘    └───┬────┘  │
 │       ↕             ↕             ↕       │
 │   ┌───┴────┐    ┌───┴────┐    ┌───┴────┐  │
 │   │ Node 3 │◄──►│ Node 4 │◄──►│ Node 5 │  │
 │   │ (0,1)  │    │ (1,1)  │    │ (2,1)  │  │
 │   └───┬────┘    └───┬────┘    └───┬────┘  │
 │       ↕             ↕             ↕       │
 │   ┌───┴────┐    ┌───┴────┐    ┌───┴────┐  │
 │   │ Node 6 │◄──►│ Node 7 │◄──►│ Node 8 │  │
 │   │ (0,2)  │    │ (1,2)  │    │ (2,2)  │  │
 │   └────────┘    └────────┘    └────────┘  │
 │                                           │
 └───────────────────────────────────────────┘

                  X ─────►
              Y
              │
              ▼
```

每个 Node 拥有独立的程序、计算资源、SRAM 和通信资源，可以自主推进。

## 2. 单个 Node 内部架构

同一个 Node 可以同时作为生产者和消费者。Core 执行 WriteNotify，SHA 和 LocalSRAM 一起完成接收写回。

```text
┌────────────────────────────── Node ─────────────────────────────┐
│                                                                 │
│  ┌─────────── Core ───────────┐          ┌─────── SHA ───────┐  │
│  │                            │          │                   │  │
│  │  Instruction Memory ×32    │Subscribe │  Subscription ×4  │  │
│  │  PC / RegFile / ALU        │─────────►│  Target / SPR     │  │
│  │  Branch / LOAD / STORE     │          │  Counter ×4       │  │
│  │  WriteNotify               │          │                   │  │
│  │  Wait / WaitAny            │          │                   │  │
│  └────┬──────────┬────────┬──┬┘          │                   │  │
│       │          │        │  │ Reserve   │                   │  │
│       │          │        │  │ Ready     │                   │  │
│       │          │        │  │ Consume   │                   │  │
│       │          │        │  ↕           │                   │  │
│       │          │        │ ┌─ SSA ─┐    │                   │  │
│       │          │        │ │SPR ×4 │◄───│ Notify(index)     │  │
│       │          │        │ └───────┘    │                   │  │
│       │          ↕ Read   ▼ STORE        │                   │  │
│       │    ┌───── LocalSRAM ──────┐      │                   │  │
│       │    │                      │ Tile │                   │  │
│       │    │  1R    Write Arbiter │◄─────│  Tile / Tail      │  │
│       │    │  │          │        │      │                   │  │
│       │    │  ▼          ▼        │      │  Writeback        │  │
│       │    │ 100 MiB · 1024 B/row │      │                   │  │
│       │    │                      │      │                   │  │
│       │    └──────────────────────┘      └───────────────────┘  │
│       │                                            ▲            │
│       ▼                                            │            │
│  ┌── TX FIFO ───┐                           ┌── RX FIFO ───┐    │
│  │   2 Tiles    │                           │   2 Tiles    │    │
│  └────┬─────────┘                           └──────────────┘    │
│       ▼                                            ▲            │
│  ┌──────────────────────── XY Router ──────────────┴─────────┐  │
│  │                                                           │  │
│  └─────────────────────────────┬─────────────────────────────┘  │
└────────────────────────────────┼────────────────────────────────┘
                                 ↕
                             Mesh NoC
```

[`Node`](../model/node.py) 只负责连接各个模块。Core 分别向 SHA 和 LocalSRAM 提供订阅请求和写请求。Core 和 SHA 访问同一个 SSA 实例。

```python
ssa = SSA()
sha, counts = SHA(rx, sub, ssa)
sram = LocalSRAM(program.loading, store, sha)
core, store, sub, bsp = Core(program, tx, sha, sram, ssa, bsp_start)
```

`sha` 是模块实例，`counts` 是它输出的计数表。`sub` 使 SHA 在写回当拍就能看到新订阅。`store` 携带写使能、地址和 32 位数据。pyCircuit 允许模块参数引用后面一行的模块输出，这条连接不增加寄存器或延迟。
Core 保存 BSP 成员配置 `groups`，按已提交 PC 生成 `ready`，并在 `execute` 中等待放行。Node 将节点状态和 `bsp` 作为两个独立输出连接到 Mesh。Mesh 汇总全部 9 个或 40 个节点的逐槽请求，交给共享的 BspSync。

| 模块 | 保存的状态 | 主要职责 |
|---|---|---|
| [Mesh](../model/mesh_3x3.py) / [Node](../model/node.py) | 无独立状态 | Mesh 连接节点和链路，Node 连接节点内部模块 |
| [Core](../model/core.py) | 指令存储、PC、通用寄存器、多拍指令进度、发送数据快照和 BSP 成员配置 | 取指执行、访存、发送、消费 SPR 事件和 BSP 报到 |
| [BspSync](../model/bsp.py) | 八个槽的放行状态 | 接收 Mesh 汇总的成员和就绪信息，广播逐槽放行信号 |
| [LocalSRAM](../model/sram.py) | SRAM 数据 | 同步读取、写端口仲裁、数据对齐和字节掩码 |
| [SHA](../model/sha.py)（Sync Home Agent） | 按 C 索引的计数和订阅、跨行 Tile 的剩余部分 | 登记订阅，在最后一行写入时递增计数并检查该 C 的目标 |
| [SSA](../model/ssa.py)（Sync Subscribe Agent） | 四个 SPR 的占用、请求和完成位 | 接收 SHA 通知，保留事件直到 Core 消费 |
| [Router](../model/router.py) | 轮转指针 | 选择输入，按 XY 路由转发 |
| Link（[链路实现](../model/router.py)） | FIFO、槽位索引和传输倒计时 | 模拟单向链路的带宽和反压 |
| [LocalFIFO](../model/router.py) | Tile 队列 | 分别作为本地 TX 和 RX 缓冲 |

### SRAM 读写端口

LOAD 和以 SRAM 为源的 WriteNotify 共用一个同步读端口。本地 STORE 和远端 Tile 共用一个写端口，由 LocalSRAM 的 `writeback` Rule 每拍选择写入来源。

```text
                 Core STORE?
                      │
           Yes ┌──────┴──────┐ No
               ▼             ▼
        ┌────────────┐  ┌─────────────────┐
        │ 32-bit word│  │ SHA.writeback() │
        └──────┬─────┘  │ RX FIFO or tail │
               │        └────────┬────────┘
               └────────┬────────┘
                        ▼
             ┌─────────────────────┐
             │ Row / Data / Mask   │
             └──────────┬──────────┘
                        ▼
                   SRAM Write
```

STORE 优先。它占用写端口时，SHA 暂停取数，保留跨行 Tile 的剩余部分。其余周期，SHA 优先续写剩余数据，再从 RX FIFO 取下一块。RX FIFO 直接缓冲远端写入。Core 阻塞在 Wait 或已经 HALT 时，写回仍可继续。

### 每个节点的资源

| 资源 | 当前配置 |
|---|---|
| Instruction Memory | 32 条指令 |
| PC | 5 bit |
| RegFile | 8 × 128 bit |
| SRAM | 100 MiB |
| SRAM 行宽 | 1024 B |
| Counter | 4 × 32 bit |
| SPR | 每个节点 4 个事件 |
| TX / RX FIFO | 各 2 个 Tile |
| 最大 Tile | 1024 B |

## 3. Router 和 Link

每个 Router 有五个方向，采用 XY 路由。

```text
                       North
                         ↕
                         │
                ┌────────┴────────┐
                │                 │
       West ◄──►│    XY Router    │◄──► East
                │                 │
                │    Arbitration  │
                └────┬───────┬────┘
                     │       │
                     ↕       ↕
                   South   Local
                             │
                       ┌─────┴─────┐
                       │ TX / RX   │
                       │   FIFO    │
                       └───────────┘
```

Router 每拍只选择一个输入端口。如果选中的输入为空、目标输出忙或队列已满，Router 跳过本拍的转发，下一拍照常轮转。每个输入每五拍有一次转发机会。

```text
 Local → North → South → East → West
   ▲                              │
   └──────────────────────────────┘
```

链路采用 Tile 粒度的带宽模拟。

```text
 Router A                                  Router B
┌────────┐    ┌────────────────────────┐    ┌────────┐
│        │    │          Link          │    │        │
│        │───►│                        │───►│        │
│        │    │  ┌──────┬──────┐       │    │        │
│        │    │  │Tile 0│Tile 1│       │    │        │
│        │    │  └──────┴──────┘       │    │        │
│        │    │                        │    │        │
│        │    │  BW = 64 B/cycle       │    │        │
│        │    │  Countdown             │    │        │
└────────┘    └────────────────────────┘    └────────┘
```

链路占用时间由 Tile 大小决定。

```text
Tile Size        Link Occupancy

   4 B           █                 1 cycle
  64 B           █                 1 cycle
  65 B           ██                2 cycles
 256 B           ████              4 cycles
 512 B           ████████          8 cycles
1024 B           ████████████████ 16 cycles
```

Link 以完整 Tile 为单位传输。发送时预留一个 FIFO 槽，链路占用 `ceil(length / 64)` 拍，发送当拍计入其中。当前 Tile 传完后才能继续转发。若队首还有上一块已传完的 Tile，下游仍可取走它。

## 4. 生产者与消费者之间的通信

以消费者等待两块 Tile 为例。生产者每次将一块 Tile 送入本地 TX FIFO，WriteNotify 就可以返回。消费者要等到两块 Tile 都写入本地 SRAM，才能通过 Wait。

```text
       Producer                              Consumer
 ┌──────────────────┐              ┌────────────────────────────┐
 │       Core       │              │            Core            │
 │    Reg / SRAM    │              │   Subscribe(C1, 2, SPR3)   │
 │        │         │              │         Wait(SPR3)         │
 │        ▼         │              └─────────────┬──────────────┘
 │   WriteNotify    │                            ↕
 │    notify=C1     │                   ┌─────────────────┐
 └────────┬─────────┘                   │ SSA.Notify(3)   │
          ▼                             └────────▲────────┘
     ┌─────────┐                                 │ C1 == 2
     │ TX FIFO │                    ┌────────────┴───────────────┐
     └────┬────┘                    │   SHA          LocalSRAM   │
          │                         │   C1++         Last write  │
          ▼                         │      └── same commit ──┘   │
       Router                       └────────────▲───────────────┘
          │                                      │
          │                                   RX FIFO
          │                                      ▲
          └───────────── Mesh NoC ───────────► Router
```

一块 Tile 可能跨两行。SHA 在最后一行写入时将 `Cnt[C]` 加一，只检查该 C 的订阅。上例中，C1 从 1 增至 2 时，SHA 调用 `ssa.Notify(3)`。下一拍 Core 就能通过 Wait 消费 SPR3。

如果计数已经达标，SSA 在分配 SPR 时直接将它标为就绪。如果订阅和写回同拍到达，SHA 使用新订阅判断本次写回是否达标。具体时序见[通知与等待](notifications.md#通知与等待)。

- `Subscribe` 需要一个空闲 SPR。同一个 C 同时最多有一个尚未达到阈值的订阅。
- `Wait(SPR)` 等待指定位就绪，成功后清除该位。累积计数保持不变。
- `WaitAny(mask)` 从掩码选中的就绪位中取编号最小的 SPR，将编号写入目标寄存器，仅清除该位。

例如，SPR1 和 SPR3 都已就绪，连续执行两次 `WaitAny(0b1010)` 会依次得到 1 和 3。

### BSP 组同步

一个 Mesh 构成一个同步域，共有八个独立槽。运行时 JSON 的 `bsp_groups` 为每个槽指定成员，配置随程序装载，执行期间固定。一个核可以加入多个组。复位清除放行状态，装载期间关闭报到。Core 的已提交 PC 指向 `BSP` 时，保持所选槽的 `ready` 和 PC，收到该槽的 `start` 后前进。HALT 保持未报到状态。

Mesh 先按行合并每个槽的请求，再汇总全网。只有槽内至少有一个成员且所有成员均已报到时，BspSync 才放行。两级汇总均为组合逻辑。模型假设某槽在执行拍 t 首次到齐，所有成员在 t+1 同拍收到持续一拍的 `start` 并推进 PC。放行拍保留的 `ready` 归属当前轮，下一条指令最早在 t+2 执行，可以再次使用同一槽。不同槽可以同时放行。

BSP 等待期间，Router 和 SRAM 写回继续推进，SHA 和 SSA 仍可更新计数器和 SPR。BSP 本身只对齐程序进度。接收程序通过 Subscribe 和 Wait 确认数据已写回。本模型省略配置开销，覆盖单个同步域。

[独立时序检查](../scripts/bench.py)覆盖连续两轮、不同槽同时放行和成员跨组会合。[运行时检查](../scripts/verify.py)覆盖逻辑核映射、交替迟到、缺席成员超时和等待期间的网络写回。[BSP 负载](../workloads/bsp.json)中，核 8 在两轮会合后读回 42，C1 为 1。

## 5. 多节点通信实例

以当前 [mesh.json](../workloads/mesh.json) 为例，三个生产者向同一个消费者发送五个 Tile。

```text
   Producer
   1024B + 65B
      │
      ▼
   ┌─────┐      ┌─────┐      ┌─────┐
   │  0  │─────►│  1  │─────►│  2  │
   └─────┘      └─────┘      └──┬──┘
                                │
   Producer                     │
   1024B × 2                    ▼
   ┌─────┐      ┌─────┐      ┌─────┐
   │  3  │─────►│  4  │─────►│  5  │
   └─────┘      └─────┘      └──┬──┘
                                ║
   Producer                     ║ Shared Link
   4B                           ▼
   ┌─────┐      ┌─────┐      ╔═════╗
   │  6  │─────►│  7  │─────►║  8  ║
   └─────┘      └─────┘      ╚═════╝
                               │
                            Consumer
                         Subscribe(C1,5,SPR3)
                            Wait(SPR3)
```

其中 `5 → 8` 是两个生产者共享的链路，可以观察带宽竞争和反压。

Node 8 每写完一块 Tile，C1 就加一。第五块写回后，SPR3 就绪。

```text
 5 个 Tile 写回

 C1     0 ───► 1 ───► 2 ───► 3 ───► 4 ───► 5
                                           │
 SPR3   ───────────────────────────────────┐
                                           └── Ready

 Core8  ───────────── WAIT ────────────────┬── LOAD
                                           │
                                      Dependency
                                       Resolved
```

### 最后一块 Tile 如何跨行写回

Node 0 发出的 65 B Tile 从地址 2044 开始写入 Node 8。第一行只剩 4 B，余下 61 B 在下一拍写入第二行。

```text
                Row 1          Row 2
           2044      2048                 2108
             │         │                    │
             ▼         ▼                    ▼
  ───────────┬─────────┬─────────────────────┬────
             │   4 B   │        61 B         │
  ───────────┴─────────┴─────────────────────┴────
             └─────────── 65 B ──────────────┘

  Cycle          106         107         108         109
                  │           │           │           │
  RX FIFO       Arrive        │           │           │
  SRAM                      4 B         61 B          │
  C1 at commit    4           4           5           5
  SPR3          Waiting     Waiting     Waiting     Ready
  Core 8        ─────────────── WAIT ───────────────► Resume
```

第 108 拍末，最后 61 B 和第五次计数一起提交。SHA 在提交时通知 SSA 将 SPR3 标为就绪。第 109 拍，Core 执行 Wait 消费该事件，下一拍进入 LOAD。以地址 2108 开始的 32 位字只更新最低字节，原有的 `0xAABBCCDD` 变为 `0xAABBCC44`。

该负载装载 14 拍、执行 127 拍。[回归用例](../scripts/verify.py) 将目的地址和相关的 STORE、LOAD 一起后移 4 B 后，整块落在同一行，执行时间缩短到 126 拍。

## 6. 整个仿真系统的软件结构

```text
          ┌───────────────────────┐
          │    Workload JSON      │
          │                       │
          │  copy.json            │
          │  mesh.json            │
          └───────────┬───────────┘
                      │
                      ▼
          ┌───────────────────────┐
          │   Python Driver       │
          │      run.py           │
          └───────────┬───────────┘
                      │
                      ▼
          ┌───────────────────────┐
          │     C++ Host          │
          │     host.cpp          │
          └───────────┬───────────┘
                      │ Program Loading
                      ▼
  ┌─────────────────────────────────────┐
  │      pyCircuit Generated C++        │
  │                                     │
  │       [0] ◄──► [1] ◄──► [2]         │
  │        ↕        ↕        ↕          │
  │       [3] ◄──► [4] ◄──► [5]         │
  │        ↕        ↕        ↕          │
  │       [6] ◄──► [7] ◄──► [8]         │
  │                                     │
  │          Cycle Simulation           │
  └──────────────────┬──────────────────┘
                     │
                     ▼
          ┌───────────────────────┐
          │    Results JSON       │
          │ PC / Reg / Counter    │
          │ Execution Cycles      │
          └───────────────────────┘
```

[Python Driver](../scripts/run.py) 读取 JSON，[C++ Host](../scripts/host.cpp) 装载程序、推进仿真并采样。自主取指、指令执行、网络传输、SRAM 写回和订阅等待都由 pyCircuit 模型完成。更换 JSON 负载无需重新编译硬件模型。

`cores` 使用连续逻辑核号。九核输入按 `3 * y + x` 映射，四核输入按原 2×2 坐标映射到物理节点 0、1、3、4，双核输入映射到节点 0、1。四十核输入按 `8 * y + x` 映射。`bsp_groups` 使用相同的逻辑核号，每个槽的成员列表非空且无重复。驱动在装载前校验槽号、成员和 BSP 指令的组归属。完整字段见[输入格式](usage.md#输入格式)。

### 仿真结束条件

某个 Core 停机后，节点仍可转发和接收 Tile。Host 采样到所选 Mesh 的全部 Core HALT 时立即返回结果，不额外等待网络排空。需要确认远端写入完成的负载，应让消费者在 HALT 前执行相应的等待指令。
