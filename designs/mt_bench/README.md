# mt_bench — 42 叶子多线程调度基准

> **两级层次**：`top → 3 group → 42 leaf`。两个装配只差委派深度：`hier`
> （`PYC_PARALLEL_DEPTH=1`）由 top 派发 3 个 group 任务；`hier-nested`
> （`PYC_PARALLEL_DEPTH=2`）让每个 group 在 worker 上再嵌套派发 10/12/20 个叶子任务。
> 700 周期、两变体、w=1/2/4/8 四档输出 SHA256 全同 `4b81c098…`，且与独立 Python
> 预言机逐字节一致；w=8 加速比 hier 2.19×、hier-nested 2.50×（共享机器实测，见
> [REPORT.md](REPORT.md)）。

用 pyCircuit 从零实现的两级基准设计：**top → 3 个 group → 42 个叶子**。
每个叶子独立扫描并改写自己的私有表，单次 Work 落在 **5–18 µs**，叶子之间没有任何
兄弟依赖，因此可以被 `PYC_PARALLEL_DEPTH` 委派成并行任务。

        MTBenchTop(seed: u32) -> u32             top：每步写 seed、消费结果、滚动哈希
          ├── GroupA(seed ^ 61)                 10 leaves，表长 640..497
          │     ├── Leaf00 .. Leaf09
          ├── GroupB(seed ^ 4093)               12 leaves，表长 483..355
          │     ├── Leaf10 .. Leaf21
          └── GroupC(seed ^ 65521)              20 leaves，表长 345..202
                ├── Leaf22 .. Leaf41

每个 step（一个时钟周期，两次 host Step）：

1. top 把 seed（按组加盐）写给 group；
2. group 把加盐后的 seed 写给自己的叶子；
3. 每个叶子 Work：`idx = pos % N` → 读 `tbl[idx]` → 旋转/异或混合 → 写回 →
   更新 32 位累加器 `acc`；
4. group 用异或树汇总自己叶子的输出，并持有组内计数器；
5. top 把三个组的结果按 3/5/7 加权异或混进 32 位滚动哈希，作为端口 `result` 输出。

## 为什么生成代码只有几十条语句

叶子用 `ac.table[N, ac.u8](init=...)` 保存私有表，规则里只写一条**动态下标**的
读-改-写。发射器把表轴当作 lane 平面：一个表操作按元素展开成
`for (pyc_lane = 0; pyc_lane < N; ++pyc_lane)`，于是

* 生成代码量与 N 无关（每个叶子固定几十条语句）；
* 运行时间随 N 线性增长。

实测每个表项约 **32.7 ns** Work（一次索引读 + 一次索引写两个 lane 循环），
单 Work 时长 ≈ `0.030 µs × N - 0.69 µs`。42 个表长按目标时长几何级数选取
（202..640，相邻约 2.6–3.1%），空载标定实测单 Work 时长 **5.25–17.90 µs**，
中位 10.21 µs，42 个值两两不同；本次在共享机器上复测为 6.3–25.2 µs，
绝对值随 CPU 状态浮动（见 [REPORT.md §5](REPORT.md#5-42-个叶子的单次-work-实测)）。

## 目录

    plan.py                  叶子表大小、分组、盐值/权重的唯一真源
    tools/gen_design.py      由 plan.py 生成 src/mt_bench/*.py（生成物已提交）
    tools/build_mt_bench.py  编译 -> link -> emit -> CMake/C++ 构建，写 build.json
    tools/run_bench.py       PYC_WORKERS 扫描、sha256、逐叶子 Work、预言机对拍
    tools/reference_model.py 独立 Python 预言机（hier 语义逐字节对拍）
    driver/bench_driver.cpp  周期驱动 + 输出文件
    driver/microbench.cpp    直接构造单个叶子，测每次 Work 的中位/最小时长
    src/mt_bench/...         生成的设计源码（leaves / groups_hier / top_hier）

## 两种装配（同一份 hier 源码，两种委派深度）

pyCircuit 当前的 emit 只把**模块的直接子实例**当作可委派任务；非委派的子模块会被
内联进父模块 Work。两种装配共用同一份 `leaves.py` / `groups_hier.py` / `top_hier.py`：

| 变体 | 委派深度 | 委派结果 | 任务数组 |
|---|---|---|---|
| `hier` | `PYC_PARALLEL_DEPTH=1` | top 派发 3 个 group 任务，叶子的 Work 在 group 任务里串行内联 | top 3（+3 xfer） |
| `hier-nested` | `PYC_PARALLEL_DEPTH=2` | top 派发 3 个 group，每个 group Work 在 worker 上再嵌套派发 10/12/20 个叶子 | top 3 + group 10/12/20（+3 + 42 xfer） |

`hier` 的并行度上限就是 3；`hier-nested` 用来压满全部 worker，同时检验驻留任务池的
嵌套批次路径。历史死锁、修复过程与全部测量见 [REPORT.md](REPORT.md)。

## 构建

    cd designs/mt_bench
    export PYC_TOOLCHAIN_ROOT=<repo>/.pycircuit_out/toolchain/install
    python3 tools/build_mt_bench.py --variant hier --output /tmp/mt_bench/hier
    python3 tools/build_mt_bench.py --variant hier-nested --output /tmp/mt_bench/hier-nested
    python3 tools/build_mt_bench.py --variant hier-nested --backend behavioral --depth 1 \
        --output /tmp/mt_bench/hier-nested-behavioral

`--backend final`（默认）链接 Final IR 并发射；`--backend behavioral` 链接 GFIR 并发射结构化 C++
后端，它的并行批是顶层函数体里的子模块 prepare 调用，目前只有顶层成批（`PYC_PARALLEL_DEPTH`
取 1 和 2 的生成代码相同）。`--depth N` 覆盖变体自带的深度，`--depth 0` 关闭委派。

产物（全部在 /tmp，不污染仓库）：

    /tmp/mt_bench/<variant>/final.ac          link 后的最终设计
    /tmp/mt_bench/<variant>/cpp/              emit 出的 C++ 包
    /tmp/mt_bench/<variant>/build/mt_runner   基准可执行文件
    /tmp/mt_bench/<variant>/build/mt_micro    逐叶子 Work 测量
    /tmp/mt_bench/<variant>/build.json        各阶段耗时、pyc_tasks 统计、源码 SHA256

共享机器实测构建耗时：hier 68.8 s、hier-nested 68.1 s（C++ 编译约 67 s，link/emit
已是亚秒级；更早 74a0078d 基线的 177 s 见 REPORT §9.3）。

## 运行

    # 单次：<cycles> <output.bin>，环境变量 PYC_WORKERS 控制线程数
    PYC_WORKERS=8 PYC_SOURCE_CHECKS=0 /tmp/mt_bench/hier/build/mt_runner 700 /tmp/out.bin

    # 完整测量：w=1/2/4/8 各 3 次、sha256、逐叶子时长、预言机对拍
    python3 tools/run_bench.py --build /tmp/mt_bench/hier \
        --out /tmp/mt_bench/hier-results --cycles 700 --reps 3

测量结果在 `/tmp/mt_bench/<variant>-results/results.json`。

## 测量摘要（700 周期，3 次取中位；共享 32 核机器，load average ≈ 20）

| 变体 | 委派任务 | w=1 | w=2 | w=4 | w=8 |
|---|---|---|---|---|---|
| hier | 3 | 1.2600 s | 1.61× | 2.34× | **2.19×** |
| hier-nested | 3 + 42 | 1.5050 s | 1.51× | 2.65× | **2.50×** |

`hier` 只有 3 个任务，w=4 已到并发上限，w=8 的额外线程只增加争用，所以 w=8 低于
w=4。`hier-nested` 用嵌套批次把 42 个叶子摊到 worker 上，w=8 拿到 2.50×。

## 正确性

驱动把**每个周期**的 top `result`（u32）连续写入输出文件。`run_bench.py` 校验：

* w=1/2/4/8 的输出文件 SHA256 完全相同，两变体同为
  `4b81c098f8a56fd8e86f826de3b011b08c354fa29f0b7e02f1fc9d82db3878f4`；
* 输出与独立 Python 预言机（`tools/reference_model.py`，按 hier 语义重算：叶子
  读-改-写 → group 异或树 → top 3/5/7 加权混合）逐字节相同（`reference.matches = true`）。

700 周期大于最大表长 640，因此表会绕回并读到之前写过的表项，真正覆盖读-改-写语义。
