# mt_bench 测量报告

> 目标：从零实现一个 pyCircuit 基准，用来检验多线程调度（`PYC_PARALLEL_DEPTH` +
> `PYC_WORKERS`）的正确性与性能，并给出真实测量数字。
> 设计只有一个严格两级层次：**top → 3 group → 42 leaf**；两个装配变体只差委派深度：
> `hier`（`PYC_PARALLEL_DEPTH=1`）与 `hier-nested`（`PYC_PARALLEL_DEPTH=2`）。
> 除标注“历史”的条目外，所有数字均来自本机 2026-12-14 的实际运行；测量期间机器
> 与其他构建共享（32 核，load average ≈ 20），绝对墙钟比空载高，正确性与任务数不受影响。

## 0. 结论摘要

| 项 | hier（top 派发 3 个 group） | hier-nested（group 再嵌套派发叶子） |
|---|---|---|
| 叶子数 / 组数 | 42 / 3 | 42 / 3 |
| 委派任务（`pyc_tasks`） | **3**（另有 3 个 xfer 任务） | **3 + 42**（另有 3 + 42 个 xfer 任务） |
| 单叶子 Work 时长 | 6.3 – 25.2 µs（中位 13.3，共享机器） | 同左（同一份叶子源码） |
| w=1 墙钟（700 周期） | 1.2600 s | 1.5050 s |
| w=8 墙钟 | 0.5741 s | 0.6015 s |
| **加速比 w=8** | **2.19×** | **2.50×** |
| 正确性 | 四档 SHA256 全同 + 与独立 Python 预言机逐字节相同 | 同左 |
| 构建总耗时 | 68.8 s | 68.1 s |

一句话结论：**两级层次下，emit 只把 top 的直接子实例（3 个 group）当任务，
并行度上限就是 3；要让 42 个叶子真正并行，必须把委派深度开到 2（hier-nested），
让 group Work 在 worker 上再派发叶子批次。** 两种装配的输出逐字节相同
（`4b81c098…`），差别只在调度。

## 1. 架构

### 1.1 层次

    MTBenchTop(seed: u32) -> u32                 top：每步写 seed、消费组结果、滚动哈希
      ├── GroupA(seed ^ 61)                      10 leaves，表长 640…497
      │     ├── Leaf00   table[640, u8]          单次 Work 17.90 µs（空载标定）
      │     ├── Leaf01   table[622, u8]          17.39 µs
      │     └── … Leaf09 table[497, u8]          13.76 µs
      ├── GroupB(seed ^ 4093)                    12 leaves，表长 483…355
      │     └── Leaf10 … Leaf21
      └── GroupC(seed ^ 65521)                   20 leaves，表长 345…202
            └── Leaf22 … Leaf41  table[202, u8]  单次 Work 5.25 µs

每个 group 持有自己的 `step` 计数器（组级状态），top 持有 32 位滚动哈希状态；group
没有 `byte_mem`（写而不读的 scratch 会挡住父级委派，见 §6.3）。叶子之间没有任何数据
依赖：每个叶子只读写自己的表和自己累加器，兄弟实例的输入输出互不相干。

### 1.2 每个 step 的数据流

一个 step = 一个时钟周期（host 需要 drive 低 + Step、drive 高 + Step 两次）：

1. top 把 `seed ^ {61, 4093, 65521}` 写给 3 个 group；
2. group 把 `seed ^ salt[i]` 写给自己的 10/12/20 个叶子；
3. 每个叶子的 Work：
   `idx = pos % N` → 读 `tbl[idx]` → `((v<<3)|(v>>5)) ^ (seed[0:8] + pos[0:8])`
   → 写回 `tbl[idx]` → 32 位累加器 `acc = acc*1664525 + v + 1013904223`；
4. group 用异或树汇总自己叶子的 `acc`（不含 `^ seed` 项），并推进组内 `step`；
5. top 计算 `mixed = (ga*3) ^ (gb*5) ^ (gc*7)`，再滚动
   `digest = digest*1664525 + mixed + 1013904223`，作为端口输出。

### 1.3 负载标定（关键技巧）

叶子只写一条**动态下标**的表读-改-写。发射器把 `ac.table[N, T]` 的表轴当作
lane 平面，一个表操作展开成 `for (pyc_lane = 0; pyc_lane < N; ++pyc_lane)`：

* 生成代码量与 N 无关（每个叶子固定几十条语句，见 §2.3）；
* 运行时间随 N 线性增长；实测 **≈ 32.7 ns / 表项**（一次索引读 + 一次索引写
  两个 lane 循环，4 态运算）。

因此单 Work 时长 ≈ `0.030 µs × N - 0.69 µs`。按目标时长 5.2–17.9 µs 反解，
得到 42 个表长 **202 … 640**（几何级数，相邻约 2.6–3.1%），并按“小组拿大表”
分配：A(10 个) 640…497、B(12 个) 483…355、C(20 个) 345…202，使三个批次在
串行执行时也尽量均衡：A/B/C 的表项和分别为 5658 / 4992 / 5348。

42 个表长之和 = 15998 个表项 ⇒ 全部叶子的串行 Work 合计约 520 µs/轮；
三个 group 任务的最大负载是 A 的 5658 项，因此 hier 的 Amdahl 上限是
15998 / 5658 ≈ **2.83×**。

## 2. 构建

### 2.1 两种装配（同一份叶子源码）

| 变体 | 源码顶层 | 委派结果 |
|---|---|---|
| `hier` | top 实例化 3 个 group，group 实例化 10/12/20 个叶子 | top 的 `pyc_tasks` = 3；group 类里**没有** `pyc_tasks`，42 个叶子的 Work 内联进 group 的 Work |
| `hier-nested` | 同一份源码，`PYC_PARALLEL_DEPTH=2` | top 的 `pyc_tasks` = 3；`groups_hier.hpp` 里另有 10/12/20 三个嵌套任务数组 |

构建命令：

    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant hier --output /tmp/vf_hier
    python3 tools/build_mt_bench.py --variant hier-nested --output /tmp/vf_hn

两个变体的 emit 环境只差 `PYC_PARALLEL_DEPTH`（1/2）；构建脚本的 `build.json`
里还会记录历史开关 `PYC_SPLIT_RELAX` / `PYC_SPLIT_EXCLUSIVE_MEM`，当前编译器已不
读取它们（§9.4）。

### 2.2 阶段耗时（2026-12-14，来自各 build.json）

| 阶段 | hier | hier-nested |
|---|---|---|
| compile ×3 | 0.69 s | 0.64 s |
| link | 0.42 s | 0.36 s |
| emit cpp | 0.42 s | 0.37 s |
| cmake configure | 0.42 s | 0.37 s |
| C++ 编译（Ninja -j8, -O1） | 66.90 s | 66.37 s |
| **合计** | **68.8 s** | **68.1 s** |

C++ 编译是唯一大头；link/emit 在当前基线上是亚秒级。更早的 74a0078d 基线里 hier
link 79 s + emit 48 s（内联展开成本），见 §9.3。

### 2.3 生成代码规模与任务数组

| 文件 | 行数 / 大小 | 说明 |
|---|---|---|
| hier/leaves.hpp | 10670 / 1.24 MB | 42 个叶子类 |
| hier/groups_hier.hpp | 4648 / 0.92 MB | 42 处叶子 Work 内联、68 个 `pyc_work_part`，0 个 `pyc_tasks` |
| hier/top_hier.hpp | 787 / 0.19 MB | 含 `std::array<gfsim::WorkItem, 3> pyc_tasks` 与 3 个 xfer 任务 |
| hier-nested/groups_hier.hpp | 1662 / 0.28 MB | 10/12/20 三个嵌套 `pyc_tasks` 数组 + 三个 xfer 数组 |
| hier-nested/top_hier.hpp | 787 / 0.19 MB | 同 hier |

因此“实际被委派的任务数”可以直接从生成代码读出：**hier = 3 个 group 任务
（+3 个 xfer），hier-nested = 3 个 group + 42 个叶子任务（+45 个 xfer）**。
top 自身不是一个可派发任务（它是根，串行执行）。

## 3. 正确性

运行 700 个周期（> 最大表长 640，因此表会绕回，读到之前写过的表项，真正覆盖
“读-改-写”语义）。驱动把每个周期的 top 输出 u32 写入文件。

| 变体 | SHA256（w=1/2/4/8 全部相同） |
|---|---|
| hier | `4b81c098f8a56fd8e86f826de3b011b08c354fa29f0b7e02f1fc9d82db3878f4` |
| hier-nested | 同上 |

两变体输出逐字节相同：hier-nested 只是把叶子 Work 放到嵌套批次里执行，
寄存器语义与提交顺序不变。

输出还通过了**独立 Python 预言机**（`tools/reference_model.py`）的逐字节比对：
预言机不看仿真输出，按叶子读-改-写、group 异或树（不含 `^ seed`）、top 3/5/7
加权混合独立重算 700 个周期。叶子的寄存器 `snap` 输出在预言机里按 old-Q 语义
建模，但两级装配不消费它（§9.4）。

这个哈希与 74a0078d 的 hier 基线相同：`snap` 输出不被消费，语义没有变化。

## 4. 性能

### 4.1 墙钟与加速比（700 周期，3 次取中位）

hier（3 个任务）：

| PYC_WORKERS | 中位墙钟 (s) | µs/周期 | 加速比 |
|---|---|---|---|
| 1 | 1.2600 | 1800.0 | 1.00× |
| 2 | 0.7822 | 1117.5 | 1.61× |
| 4 | 0.5379 | 768.5 | 2.34× |
| 8 | 0.5741 | 820.2 | **2.19×** |

hier-nested（3 + 42 个任务）：

| PYC_WORKERS | 中位墙钟 (s) | µs/周期 | 加速比 |
|---|---|---|---|
| 1 | 1.5050 | 2150.0 | 1.00× |
| 2 | 0.9996 | 1428.0 | 1.51× |
| 4 | 0.5674 | 810.6 | 2.65× |
| 8 | 0.6015 | 859.2 | **2.50×** |

测量时机器有并发负载（load average ≈ 20），绝对值比空载高；上一轮空载基线见
§9.3。趋势一致：hier 的 w=8 不优于 w=4，hier-nested 在 w=4/w=8 才见收益。

### 4.2 一个周期里有两次 Work

host 协议是一个周期 = 时钟低 Step + 时钟高 Step，两次 Step 都会执行 Work。低电平那次
的 Work 只计算不提交（叶子读到的是同一个 q），高电平那次才真正 Xfer 提交；因此
`µs/周期` = 2 ×（Work 批 + Xfer 批）+ 两次 top 尾巴，而叶子状态每周期只前进一格。

### 4.3 空泡与 Amdahl

* hier 的 3 个 group 任务把并发锁在 3：Amdahl 上限 15998/5658 ≈ 2.83×，实测
  w=4 2.34×；w=8 的额外线程无法参与 3 个任务，只增加争用，所以 w=8（2.19×）
  低于 w=4。
* hier-nested 的 top 批仍是 3 个 group，但每个 group Work 会再派发 10/12/20 个
  叶子任务；尾波是 `20 % 8 = 4`、`12 % 8 = 4`、`10 % 8 = 2` 个叶子，加上每层
  批次的调度开销与 Xfer，实测 w=8 2.50×（空载基线 w=8 0.4060 s，2.85×）。
* Xfer（提交 42 个叶子的表状态，O(ΣN)）同样走任务池并行提交；hier-nested 的
  `groups_hier.hpp` 有 3 + 42 个 xfer 任务。
* top 串行尾巴（写引脚 + 三个组加权异或 + 哈希链）是每个 Step 的固定成本。

## 5. 42 个叶子的单次 Work 实测

用 `driver/microbench.cpp` 直接构造每个叶子、单独驱动，取 27 次 Work 的最小值
（最少干扰；CPU 频率状态会让绝对值上下浮动）。`run_bench.py` 跑 3 遍取每个叶子的
最小中位数。本次共享机器（load average ≈ 20）实测：hier 运行下中位 **13.29 µs**、
最小 6.29 µs、最大 25.23 µs；hier-nested 运行下 13.36 / 6.33 / 26.86 µs。

下表是 2026-12-11 的**空载标定**（74a0078d；叶子源码此后未变，含 `snap` 输出的
reg-q 版本与旧版 hier 哈希相同），按表长降序：

| 叶子 | 表长 N | 中位 (µs) | 最小 (µs) | 叶子 | 表长 N | 中位 (µs) | 最小 (µs) |
|---|---|---|---|---|---|---|---|
| Leaf00 | 640 | 17.90 | 17.79 | Leaf21 | 355 | 9.89 | 9.83 |
| Leaf01 | 622 | 17.39 | 17.21 | Leaf22 | 345 | 9.72 | 9.64 |
| Leaf02 | 605 | 17.05 | 16.96 | Leaf23 | 335 | 9.34 | 9.30 |
| Leaf03 | 588 | 16.41 | 16.30 | Leaf24 | 326 | 9.20 | 9.11 |
| Leaf04 | 572 | 15.89 | 15.81 | Leaf25 | 317 | 8.85 | 8.81 |
| Leaf05 | 556 | 15.47 | 15.43 | Leaf26 | 308 | 8.78 | 8.53 |
| Leaf06 | 541 | 15.10 | 15.00 | Leaf27 | 299 | 7.80 | 7.76 |
| Leaf07 | 526 | 14.80 | 14.59 | Leaf28 | 291 | 7.68 | 7.64 |
| Leaf08 | 511 | 14.63 | 14.57 | Leaf29 | 283 | 7.45 | 7.40 |
| Leaf09 | 497 | 13.76 | 13.71 | Leaf30 | 275 | 7.20 | 7.17 |
| Leaf10 | 483 | 14.26 | 13.80 | Leaf31 | 268 | 7.11 | 7.03 |
| Leaf11 | 470 | 13.30 | 13.23 | Leaf32 | 260 | 6.86 | 6.83 |
| Leaf12 | 457 | 13.26 | 13.05 | Leaf33 | 253 | 6.85 | 6.82 |
| Leaf13 | 444 | 12.49 | 12.45 | Leaf34 | 246 | 6.54 | 6.49 |
| Leaf14 | 432 | 12.03 | 11.97 | Leaf35 | 239 | 6.58 | 6.55 |
| Leaf15 | 420 | 11.89 | 11.84 | Leaf36 | 233 | 6.30 | 6.27 |
| Leaf16 | 408 | 11.53 | 11.41 | Leaf37 | 226 | 5.92 | 5.88 |
| Leaf17 | 397 | 11.15 | 11.12 | Leaf38 | 220 | 5.82 | 5.76 |
| Leaf18 | 386 | 10.87 | 10.75 | Leaf39 | 214 | 5.61 | 5.57 |
| Leaf19 | 375 | 10.53 | 10.48 | Leaf40 | 208 | 5.33 | 5.25 |
| Leaf20 | 365 | 10.68 | 10.51 | Leaf41 | 202 | 5.25 | 5.17 |

* 空载标定分布：最小 **5.25 µs**，中位 **10.21 µs**，最大 **17.90 µs**，42 个值两两不同。
* 42 个表长两两不同（相邻 2.6–3.1%）。
* 相邻时长间隔：中位 2.90%，最大 12.7%；**20/41 对 ≥3%，27/41 对 ≥2%，37/41 对 ≥1%**。
  这是设计的固有边界：42 份负载塞进 5–20 µs 的 4× 窗口，几何间隔最多 3.36×，
  即平均 2.9%/档；而 5 µs 处 3% 只有 0.16 µs，与测量噪声（0.05–0.1 µs）同量级。
  若要严格“每对 ≥3%”，必须放宽窗口（例如 5–28 µs）或减少叶子数。报告如实记录
  这一点，不伪造数据。

## 6. 踩坑记录（pyCircuit 限制与写法）

### 6.1 委派只发生在“直接子实例”这一层

emit 的委派前沿由 `parallelLevel` 与 `PYC_PARALLEL_DEPTH` 决定：
`parallelLevel(top)=0`、`groups=1`、`leaves=2`。`depth=1` 时只有 top 的直接子实例
（3 个 group）变成任务；group 的直接子实例（10/12/20 个叶子）不会生成任务，而是把
整段 Work **内联**进 group 的 Work 里串行执行。

生成代码可以直接核对（`/tmp/vf_hier/cpp/sources/mt_bench/`）：

* `top_hier.hpp`：`std::array<gfsim::WorkItem, 3> pyc_tasks`（3 个 group）与 3 个 xfer 任务；
* `groups_hier.hpp`：**42 处** `pyc_instance_LeafNN->pyc_instance_tbl_state->work(...)`
  （10/12/20 个叶子全部内联）、68 个 `pyc_work_part`，**没有任何 `pyc_tasks`**。

因此 hier 的并行度上限就是 3，与叶子数量无关；42 份 5–18 µs 的负载在 3 个任务里
各自串行执行，Amdahl 上限 2.83×。把 `PYC_PARALLEL_DEPTH` 开到 2，叶子才会在 group
的 Work 里变成嵌套任务（hier-nested）。

补充观测（历史）：当 top 因故无法委派 group（例如 group 拥有自己的 `byte_mem`）时，
emit 会把 group 的定义体整段内联进 top 的 Work。此时 group 类里**已经生成**的
`pyc_tasks` 不会被调用，成为死代码。

### 6.2 嵌套委派：历史死锁与修复

在早期基线（6a96db1c 之前的 spike）上把 `PYC_PARALLEL_DEPTH` 设为 2：top 派发 3 个
group，每个 group 的 Work 里再 `pyc_module_pool::run(10..20 个叶子)`。此时 group 的
Work 运行在 worker 线程上，而 `pyc_module_pool` 的 `busy_` 是 `thread_local` 且只在
**派发线程**的 `run()` 里置位，worker 线程上仍是 false ⇒ 嵌套 `run()` 会重新分发、
重置 `slots_`，外层批次的槽位被清掉。实测 `PYC_WORKERS=2 PYC_PARALLEL_DEPTH=2`、
20 个周期，进程 **120 s 没有任何进展**，只能杀掉。

修复（§9.1 bugbot #1/#2）后同一路径可用：本次 `hier-nested` 20 周期在 w=2 用时
0.0300 s、w=8 用时 0.0277 s；700 周期 w=2/w=4/w=8 分别为 0.9996 / 0.5674 /
0.6015 s，四档输出与 hier 逐字节相同。

### 6.3 group 内的 scratch 会挡住父级委派（历史，74a0078d）

group 只要拥有自己的 `ac.byte_mem`，委派判定就认为该子树含 work-dependent 读取，
top 不再委派它。hier 的 group scratch 在早期版本里只写不读、对哈希没有影响，却会让
top 一个任务都派不出去；因此现在的 group 只保留 `step` 计数器，没有 `byte_mem`，
hier 的 SHA256 与早期基线相同（`4b81c098…`）。

### 6.4 source check 与历史开关（74a0078d）

叶子里的 `pos % N`、动态表下标会生成 source expect；旧基线的委派判定默认拒绝含
expect 的子树，必须靠 `PYC_SPLIT_RELAX=1`（以及 `PYC_SPLIT_EXCLUSIVE_MEM=1`）
才放行。当前编译器已不读取这两个开关（§9.4），hier/hier-nested 不需要它们。

### 6.5 DSL 写法坑（都已换写法绕过）

| 写法 | 报错 | 采用写法 |
|---|---|---|
| `acc = (acc << 5) ^ (acc >> 27) ^ v` | `binary operands require equal bits types`（左移后位宽变大） | `acc = acc * 1664525 + v32 + 1013904223` |
| `scratch.write(step[0:6], total, mask=4294967295)` | `integer interval is not proven within destination bounds` | `slot: ac.u6 = (step % 64)[0:6]`，并**省略 mask**（默认全字节） |
| `scratch.write(slot_u32, ...)`（depth=64） | `memory address width disagrees with depth-derived signature` | 地址位宽必须恰为 `log2(depth)`（这里是 u6） |
| `mask: ac.u64 = 4294967295`（u32 payload） | `unsigned boundary implicit narrowing is unsupported` | 不传 mask |
| `ac.table[N, ac.u8]` + u8 混算 | 无（可用） | `v32: ac.u32 = v` 显式扩宽后参与 32 位累加 |
| 模块返回 tuple | 未使用（rv32i 里有 `-> tuple[...]`，本设计不需要） | 叶子/组/top 都返回单个 u32 |

### 6.6 编译时间

* 当前基线：hier 的 link 0.42 s、emit 0.42 s（内联了 42 份叶子 Work，生成 2.35 MB
  C++）；hier-nested 为 0.36 s / 0.37 s。C++ 编译（-j8、-O1，66–67 s）是主要成本。
* 历史：6a96db1c 起 link/emit 已是秒级；更早 74a0078d 的 hier link 79 s + emit 48 s
  （内联展开成本）见 §9.3。
* 42 个叶子、总表项 15998，**没有**出现分钟级编译；表规模不是问题。

## 7. 这套基准暴露了什么

1. **并行度上限由“委派前沿”而不是负载决定**：同一份 42 个 5–18 µs 负载，depth=1
   只有 3 个 group 任务（Amdahl 上限 2.83×，实测 w=4 2.34×），depth=2 才有 42 个
   叶子任务（实测 w=8 2.50×，空载基线 2.85×）。
2. **零层嵌套的层次不会自动并行**：top→group→leaf 只是结构；不把叶子放上委派
   前沿，它们就会内联进 group 的串行 Work。
3. **嵌套批已经可用**：hier-nested 在 w=2 起就没有历史死锁，四档输出与 hier 逐字节
   相同；剩余收益受 group 内 20 个叶子的尾波（20 % 8 = 4）与每层批次开销限制。
4. **空泡有两个固定来源**：group 内叶子的尾波和每个 step 的 Xfer 状态提交；前者
   可以靠任务数取 worker 数的倍数或更细粒度切分消除，后者是 4 态状态提交的固有成本。
5. **编译时间由 C++ 编译主导**：link/emit 已是亚秒级，67 s 花在生成代码的 C++ 编译
   上；内联规模仍然决定生成代码体积（hier group 0.92 MB vs nested 0.28 MB）。
6. **负载旋钮可预测**：`ac.table[N]` 的 32.7 ns/表项非常稳定（同一天多次测量线性
   拟合残差 <0.1 µs），可以直接用 N 反解目标时长；但 CPU 频率与并发负载会让绝对值
   浮动，所以“5–20 µs”这类硬件窗口应留 10% 余量。

## 8. 产物与复现

    /tmp/vf_hier/                  hier：final.ac、cpp/、build/mt_runner、build/mt_micro、build.json
    /tmp/vf_hn/                    hier-nested：同上
    /tmp/vf_hier-results/          results.json、out-w*-r*.bin、reference.bin
    /tmp/vf_hn-results/            results.json、out-w*-r*.bin、reference.bin

    # 复现
    cd designs/mt_bench
    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant hier --output /tmp/vf_hier
    python3 tools/build_mt_bench.py --variant hier-nested --output /tmp/vf_hn
    python3 tools/run_bench.py --build /tmp/vf_hier --out /tmp/vf_hier-results --cycles 700 --reps 3
    python3 tools/run_bench.py --build /tmp/vf_hn --out /tmp/vf_hn-results --cycles 700 --reps 3

## 9. 任务池加固与基线记录

### 9.1 Cursor Bugbot 5 条逐条处理（历史，6a96db1c）

| # | 严重度 | 结论 | 位置 |
|---|---|---|---|
| 1 | High | 已修：worker 批次期间置位自己的 `busy_`，嵌套 `run()` 走内联 | `CppWorkOutlining.h:313-321` |
| 2 | Medium | 已修：tag 偏移到 `[1, 2^30]`，永不等于 `kEmpty`/`kDone` | `CppWorkOutlining.h:233-238` |
| 3 | Medium | 已随探针移除：诊断通道不再随本 PR 提供，竞争点消失 | `CppWorkOutlining.h`、`bench_driver.cpp`（探针段已删） |
| 4 | Medium | 已核实并修：CollectionOp 任务成本不再为 0 | `HardwareEmitCppDefinition.cpp:355-392` |
| 5 | High | 已核实并修：`parallelLevel` BFS 纳入 CollectionOp | `HardwareEmitCommon.cpp:661-691` |

1. **Collection 任务成本为 0**：`taskCost` 只 `dyn_cast<ac::InstanceOp>(task)`，而
   返回同时包含 `CollectionOp` 与 `InstanceOp`；collection 任务拿到 `callee=nullptr`
   并返回 0，被 LPT 排到最后。修复：collection 用 `resolveCallee(CollectionOp)`、
   `bindInstance(CollectionOp, …)` 和 `resolveShape` 的元素数作为 per-lane 倍数。
   mt_bench 没有 collection，排序与任务数不变（hier 3、hier-nested 45）。
2. **parallelLevel 跳过 collection 分支**：BFS 只 `dyn_cast<ac::InstanceOp>`，collection
   的 callee 永不进入 `parallelLevels_`，返回 `~0u`，`level < depth` 永远为假。修复：
   BFS 同时接受 `CollectionOp` 的 callee；一个 collection 在委派判定里就是一个独立
   子树，所以按一个 child 参与 branching 判定，子 level = `level + (branching ? 1 : 0)`。
   mt_bench 不含 collection，任务数保持 hier 3、hier-nested 45，默认生成代码不变。

### 9.2 默认等价、lint、幂等（历史结论 + 本次复验）

* **默认等价**（历史，6a96db1c）：从 6a96db1c 源码构建 origin/main 编译器，与当时
  编译器分别在不设任何 `PYC_PARALLEL_*` 的情况下 emit，`diff -r` 生成代码逐字节相同；
  任务池支持头只在设置 `PYC_PARALLEL_DEPTH` 时才发射。
* **lint**（本次）：用 pre-commit 缓存的 pinned 版本（ruff 0.11.8、black 24.10.0）
  对改动的 5 个 py 文件（`plan.py`、`tools/gen_design.py`、`tools/build_mt_bench.py`、
  `tools/run_bench.py`、`tools/reference_model.py`）运行，`ruff check` 与
  `black --check` 均通过；`markdownlint-cli2 0.18.1` 对 `README.md` / `REPORT.md` 通过。
* **幂等**（本次）：连续两次 `python3 tools/gen_design.py` 后
  `git diff --exit-code designs/mt_bench/src` 为空；生成物已提交，不手改。

### 9.3 历史基线（空载，6a96db1c）

同一份 hier 源码在空载机器上的旧测量，供纵向对比：

* hier：w=1、700 周期 0.9693 s；SHA256 `4b81c098…`（与本次相同）。
* hier-nested：700 周期 w=1 1.1569 s、w=2 0.7371 s、w=4 0.4037 s、w=8 0.4060 s；
  四档 SHA256 全同 `4b81c098…`（w=8 加速比 2.85×）。
* 构建：hier 46.2 s、hier-nested 47.0 s（6a96db1c 的 link/emit 已是秒级）。更早
  74a0078d 的 hier link 79 s + emit 48 s 是内联展开成本，现已消失。

本次共享机器（load average ≈ 20）的绝对值比上表高约 30–50%（w=8 受争用影响更大），
SHA、任务数与趋势一致。

### 9.4 与旧记录的偏离与覆盖范围

* 旧的 flat 委派视图已删除：本 PR 只保留 hier 与 hier-nested 两种装配。旧报告
  里“42 个叶子任务、7.7–8.3×”的数字随该变体一起删除，不再可复现，也不再作为验收
  口径。
* 叶子仍保留寄存器驱动的 `snap` 输出（`acc_q + 1`，保证编译器保留真实寄存器 q），
  但两级 hier 装配**不消费**它：group 的异或树只汇总 `acc`。因此本基准不再覆盖
  “父 Work 批之后读取子寄存器输出”的路径；该覆盖原本来自已删除的 flat 视图。
  若仍需要这条覆盖，需要新的消费点或另设基准；这也是 hier 的 SHA256 与 74a0078d
  相同的原因。
* 构建脚本仍传递 `PYC_SPLIT_RELAX` / `PYC_SPLIT_EXCLUSIVE_MEM`；当前编译器已无对应
  `getenv`（`grep -rn PYC_SPLIT compiler/` 无匹配），传入是 no-op，属于历史遗留，
  后续可清理。
* `hier-nested` 是新增的构建变体（`tools/build_mt_bench.py`），用于让嵌套池路径
  可复现：

      PYC_TOOLCHAIN_ROOT=<install> python3 tools/build_mt_bench.py \
          --variant hier-nested --output /tmp/vf_hn

* 双输出（`snap`）曾让委派实例名回退成 callee 名（`Leaf00`），这只影响生成代码
  命名，任务数与语义不变。
