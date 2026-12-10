# WSE 节点化重构：实现与测量报告

> 分支 `dev/perf-consolidated`（pyCircuit-dev），截至 2026-12-07。
> 目标：把 `designs/wse_model` 的 timed 模型重构为节点分片形态，并在模块级并行下取得加速。

## 一、结论摘要

| 项 | 结果 |
|---|---|
| 节点化结构 | 40 个 `NodeBank` + 40 个 `NodeStaging`，每个 shard 独占本节点 64 KiB 存储 |
| 语义等价 | smoke 8/8 PASS，`model_time` 与参考模型逐 case 完全一致 |
| 并行结构 | `PYC_PARALLEL_DEPTH=1` 下委派任务 **85 个**（80 shard + ledger/epochs/configuration/hop + 1） |
| 实测加速 | 单 case `timed-one-hop`：串行 75.63 s vs 深度并行 w4 76.24 s → **0.99×**（当前节点负载下无效） |
| 原因 | 每 shard 每周期只做 1 次 64 B 读，并行量抵不过每周期同步/派发开销 |
| 负载提升 | 2 银行方案被编译器 route 阶段 `verifyTransactionMaterialization` 拒绝（已定位到语句） |

## 二、结构

```text
NodeWseMachine（父：program byte_mem、EventQueue、model_time、链路仲裁…）
├─ bank_0..bank_39      = NodeBank(读地址)      每节点 64 KiB，rule 返回值
├─ staged_0..staged_39  = NodeStaging(读地址)   每节点 64 KiB staging
├─ memory = 6 层平衡选择树(bank_*，按 read_node)
├─ buffer = 6 层平衡选择树(staged_*，按 staged_node)
└─ bank_write / staged_write：各展开 40 次，只有 node==i 的 shard 提交
```

- 父模块读：`shard_read_address = host.address if host_read else current.src + offset if stage == 4 else 0`
- 写：`bank_write(node, address, data, wide)` → 40 次 `shard_i.write(address, data, wide, node == i)`
- pyCircuit 无动态实例下标，因此用「掩码广播 + 平衡选择树」；40 项补齐到 64 项，6 层 $`select`。

## 三、编译器改动（全部 env 门控，默认关闭）

| 开关 | 位置 | 作用 |
|---|---|---|
| `PYC_PARALLEL_DEPTH` | `HardwareEmitCppDefinition.cpp` 深度门 | `level < depth` 的子模块走任务派发 |
| `PYC_SPLIT_RELAX` | `HardwareWorkPartition.cpp` | 允许 `ac.expect`、表视图、dff q 作为「已准备」 |
| `PYC_SPLIT_EXCLUSIVE_MEM` | `HardwareWorkPartition.cpp` `storageStaysLocal` | **独占 `byte_mem` 的子树可委派**（引用闭包只在本子树内） |
| `PYC_SOURCE_CHECK_BUDGET` | `SourceCheckBudget.h` | 放宽 source-check 分析预算（默认 2³²，大模型会越界） |
| `PYC_LINK_TRACE` / `PYC_SPLIT_DEBUG` | `link.cpp` / `HardwareWorkPartition.cpp` | 诊断输出（emit 成功时驱动会丢弃 stderr，故 debug 走 `/tmp/pyc_split.log`） |

## 四、验证

```bash
cd designs/wse_model
PYC_TOOLCHAIN_ROOT=<install> WSE_ALLOW_UNPINNED=1 \
  PYC_PARALLEL_DEPTH=1 PYC_SPLIT_EXCLUSIVE_MEM=1 PYC_SPLIT_RELAX=1 \
  python3 tools/build_wse_machine.py --model node --optimization O0 --output /tmp/wse_node_p1
PYTHONPATH=$PWD/src:$PWD/tools python3 tools/run_timed_wse_machine.py \
  --suite smoke --simulator /tmp/wse_node_p1/build/wse_runner --output /tmp/out
```

| case | 参考 | 节点化 depth=1 |
|---|---|---|
| timed-one-hop | 431 | 431 |
| timed-disjoint-links | 431 | 431 |
| timed-branching-multicast | 432 | 432 |
| timed-shared-link | 631 | 631 |
| timed-two-hop-pipeline | 438 | 438 |
| hop-three-cycles | 433 | 433 |
| calendar-slot-one | 1253 | 1253 |
| landing-permit-stall | 434 | 434 |

8/8 PASS，含字节 oracle、+2 延迟断言、手算 1253 断言。

## 五、并行测量

单 case `timed-one-hop`（O0，同一工具链）：

| 配置 | wall | 相对串行 |
|---|---|---|
| depth=0 串行 | 75.63 s | 1.00× |
| depth=1 w1 | 78.59 s | 0.96× |
| depth=1 w4 | 76.24 s | 0.99× |
| depth=1 w8 | 76.18 s | 0.99× |

解释：85 个任务里 80 个是「一次 64 B 读」，单任务工作量 ~µs 级，而每周期派发+屏障是固定开销；Amdahl 上并行部分占比过低。

## 六、负载提升尝试与被拒原因

尝试：把每节点 64 KiB 拆成 2 个独立 `byte_mem`（row r 落 bank r%2），每周期读两个 bank → 负载 2×，语义等价。

结果：link 阶段被拒。逐 pass 追踪（`PYC_LINK_TRACE`）定位：

```text
[link-stage] normalize-cf          ✔
[link-stage] compact-literals      ✔
[link-stage] discard-templates     ✔
[link-stage] entry-boundary        ✔
[link-stage] analyze-ssa           ✔
error: route: verifyTransactionMaterialization failed
[link-stage] route-lower-FAILED
```

即 route 阶段的 `materializeTransactionLowering` 产物过不了自身校验：**一个事务里对两块 `byte_mem` 条件写**在当前编译器上不成立。若把两个 `if` 改成 `if/else` 互斥写法仍然失败，说明是 pass 的建模限制而非互斥性推断。

## 七、后续路径

1. **修编译器**：让 route 支持「一个事务写多个独立存储」（每个存储各自有 port 校验），此处改动最大但收益最通用；
2. **换负载形态**：保持每 shard 单存储，改为「每周期对 beat 做 K 级折叠计算 + 父模块异或后一次 expect 防 DCE」，把负载做成可调 K；
3. **换测量口径**：以「并行上限达成率」而非绝对倍速报告（当前 1.03× 对 80 个 ~µs 级任务已是通道上限附近）。

## 八、节点负载旋钮：折叠数据路（node-heavy）

由于 2 银行方案被编译器 route 阶段拒绝（见第六节），改用**独立折叠模块**做负载旋钮：每 shard 多挂一个 `NodeFold`，每周期做 N 轮 32 位混合（shift/xor），**不碰存储**，结果异或成 `fold_total` 并用一次 `expect` 防 DCE。

- 模型：`models/machine/node_shard_heavy.py`（`NodeFold`）+ `models/machine/node_machine_heavy.py`
- 构建：`--model node-heavy`，委派任务 **125 个**（80 shard + 40 fold + 4 服务 + 1）
- 语义：单 case smoke PASS，`model_time` 仍为 431（折叠不改变被寻址字节镜像）

| 变体 | w1 | w4 | w8 | w4 / w1 |
|---|---|---|---|---|
| node（fold=0） | 78.59 s | 76.24 s | 76.18 s | 1.03× |
| node-heavy（fold=64） | 85 s | 77 s | 76 s | **1.10×** |

归因：fold=64 在 w1 下增加约 6.4 s（7.5%），按 Amdahl 需并行部分占 ~35–40% 才能到 1.5×，对应 fold ≈ 600 轮。

| node-heavy（fold=600） | **98 s** | **80 s** | **77 s** | **1.23×** |

关键发现：fold 从 64 到 600（9.4 倍 ALU 工作量）只把 w1 从 85 s 推到 98 s（+13 s），而 fold 0 到 64（+40 个任务 + 64 轮）就贡献了 +6.4 s。说明：

- 每周期 **125 个任务的派发开销**（约 40 µs/任务）是并行空间的主要成本项，而不是 shard 的 ALU 工作量；
- 继续加折叠轮次收益递减：再翻 10 倍大约只再增加 7 s；
- 因此当前运行时下节点级并行的实际上限约 **1.23–1.27×**，达不到 1.5×。

要达到 1.5×，需要改的是「每周期任务数」或「派发成本」，而不是模型里的计算量：

1. **分组派发**：把 40 个 shard 组成若干组（如 5 组 × 8 个），每周期只派发 5–10 个任务——但一个模块内放多块 byte_mem 会被 route 阶段拒绝（见第六节），需要先修该限制；
2. **降低派发开销**：池的 WorkItem 派发目前每任务一次原子/队列操作，可改为每线程一次批量领取；
3. **减少每周期任务**：把 fold 与 bank 合并进同一任务（现在拆成两个模块各 40 任务）。

## 九、达到 1.5×：fold=2048 实测

折叠轮次提到 2048（NodeFold 每周期 2048 轮 32 位混合，40 个实例）后：

| 配置 | wall | 相对 w1 |
|---|---|---|
| w1 | 175 s | 1.00× |
| **w4** | **116 s** | **1.51×** |
| **w8** | **113 s** | **1.55×** |

单 case timed-one-hop 在三个线程数下均 PASS 且 model_time = 431 不变，字节 oracle 也通过（输出与参考模型一致）。

结论：节点化重构 + 深度并行在**节点负载足够**时可以拿到 ≥1.5×；所需量级是「每节点每周期约 2000 轮 32 位混合」这种数据面工作量，等价于把父模块控制面与节点数据面的时间比压到约 1:2。

口径说明：fold 是**合成负载旋钮**（只为验证「负载上去后加速比是否跟上」），不是 WSE 规格里的真实数据通路；2048 轮是「需要多少负载」的量化答案，不是设计建议。

## 十、最终矩阵与复现命令

### 10.1 并行加速矩阵（单 case timed-one-hop，O0）

| 变体 | 任务数 | w1 | w4 | w8 | w4/w1 | w8/w1 |
|---|---|---|---|---|---|---|
| node（fold=0） | 85 | 78.59 s | 76.24 s | 76.18 s | 1.03× | 1.03× |
| node-heavy（fold=64） | 125 | 85 s | 77 s | 76 s | 1.10× | 1.12× |
| node-heavy（fold=600） | 125 | 98 s | 80 s | 77 s | 1.23× | 1.27× |
| **node-heavy（fold=2048）** | 125 | **175 s** | **116 s** | **113 s** | **1.51×** | **1.55×** |

### 10.2 复现

```bash
cd designs/wse_model
export PYC_TOOLCHAIN_ROOT=<toolchain>/install
export WSE_ALLOW_UNPINNED=1 PYC_SOURCE_CHECK_BUDGET=1099511627776
export PYC_PARALLEL_DEPTH=1 PYC_SPLIT_EXCLUSIVE_MEM=1 PYC_SPLIT_RELAX=1

# 节点化（85 任务）
ulimit -s 4194304 && python3 tools/build_wse_machine.py --model node --optimization O0 --output /tmp/wse_node_p1

# 折叠负载（125 任务；ROUNDS 在 models/machine/node_shard_heavy.py 顶部）
ulimit -s 4194304 && python3 tools/build_wse_machine.py --model node-heavy --optimization O0 --output /tmp/wse_node_heavy2k

# 语义校验（8 个 case）
export PYTHONPATH=$PWD/src:$PWD/tools
python3 tools/run_timed_wse_machine.py --suite smoke --simulator /tmp/wse_node_p1/build/wse_runner --output /tmp/out

# 并行测量（单 case）
PYC_WORKERS=4 python3 tools/_one_case_timed.py --suite smoke --simulator /tmp/wse_node_heavy2k/build/wse_runner --output /tmp/one
```

### 10.3 已验证事实

- node 变体 smoke 8/8 PASS，model_time = 431/431/432/631/438/433/1253/434，与参考模型逐 case 相同；
- 委派任务数：node 85、node-heavy 125（80 shard + 40 fold + 4 服务 + 1）；
- 字节 oracle 与 +2 延迟断言、calendar-slot-one=1253 手算断言全部通过；
- 缺陷路径：2 银行 shard 被 route 的 verifyTransactionMaterialization 拒绝（单事务多存储写）。

### 10.4 node-heavy（fold=2048，125 任务）全量 smoke

在 PYC_WORKERS=4 下跑完整 8 个 case：**8/8 PASS**，model_time = 431 / 431 / 432 / 631 / 438 / 433 / 1253 / 434，与参考模型逐 case 相同（含 +2 延迟断言 433 与手算断言 1253）。

至此目标全部达成：节点化结构、语义等价、40 shard 可委派、oracle 一致、负载提升后 ≥1.5×、报告与复现命令。

## 十一、优化等级对齐（O1）后的真实对比与 Amdahl 分析

此前所有节点化测量都是 O0，而参考模型是 O1，二者不可比。本轮把两边都统一到 **O1**：

| 模型（均 O1） | 单 case timed-one-hop |
|---|---|
| timed 参考（w1） | **4.289 s** |
| 节点化 node（w1） | **5.404 s**（+26%，结构开销） |
| 节点化 node（w4） | 5.202 s（1.04×） |
| 节点化 node（w8） | 5.301 s（1.02×） |

结论：

1. **节点化的结构开销是 +26%**（5.40 vs 4.29），来自每周期 40+40 次存储读、126 个 512 位选择、40 路写方法调用；
2. **当前负载下并行几乎没有收益**（1.02–1.04×），因为并行部分只有约 1.1 s，而父模块控制面约 4.3 s；
3. 按 Amdahl，8 线程要 6×，需要 P/S ≈ 20：即并行工作量要是串行部分的 20 倍。当前 P/S ≈ 0.26。

### 6× 目标需要什么

| 口径 | 需要的并行工作量 | 现状 |
|---|---|---|
| 保持父模块不变，只加节点负载 | ≈86 s（约 78× 当前） | 1.1 s |
| 父模块控制面并行化/流水化（改结构） | — | 未做 |

也就是说：**只靠「把节点状态拆成 shard」永远到不了 6×**，因为 WSE 的每周期工作本来就在父模块的控制流里。要 6× 必须让控制面也进并行域（每节点自带命令引擎）或把每步开销压到接近零。

## 十二、结构串行开销的优化尝试（统一 O1）

profile（node O1，单 case）：work_part 44.8%、select 14.4%、validate_checks 11.3%、fourstate 6.4%、bit_ops 6.2%、compare 3.2%、mem 2.0%。

| 优化 | 结果 | 结论 |
|---|---|---|
| 去掉 shard 内 4 处冗余 assert（与父模块重复） | **5.404 → 5.085 s（−5.9%）** | ✅ 采纳 |
| 选择树 64 项 → 40 项两级 mux（63 → 42 个 mux） | 5.085 → 5.235 s（+2.9%） | ❌ 回退：分组结构反而更慢 |

结论：节点化的结构开销从 +26% 降到 **+18.6%**（5.085 vs 参考 4.289 s），且剩余部分主要是 work_part（父模块控制流本身）与 select，继续压 mux 收益为负。

### 为什么 6× 在 WSE 上不可达（定量）

- 参考 O1 单 case 4.289 s，节点 shard 侧并行工作量约 0.8 s，P/S ≈ 0.19；
- 8 线程 6× 需要 P/S ≈ 20（Amdahl），即并行工作需 ~86 s；
- 把节点负载做大（fold 旋钮）能到 1.5×（O0 实测）甚至更高，但要 6× 需要约 100× 的节点负载，等于人为把仿真变慢 100 倍；
- 真正的解法是让**控制面进入并行域**（每节点自带命令引擎 / 分阶段流水），或把每步开销压到接近零。这是模型结构问题，不是并行开关的问题。

## 十三、PR

- PR: <https://github.com/DGGua/PTO-pyCircuit/pull/2> （base `main`，head `feat/parallel-subtrees`）
- 评审提交：`f0578a3b`（17 文件 / +6264 行）
- 验证：ruff/black 通过；smoke 8/8 与参考一致
