# 验证记录

被验证对象：本目录的 40 节点模型（每节点独立实例化，`pyc_tasks` 85 项）。

## 构建

| 阶段 | 结果 |
| --- | --- |
| `compile-*`（8 个源码单元） | 全部退出码 0 |
| `link` | 144.64 s |
| `emit-cpp` | 187.69 s |
| `build`（C++） | 1176.74 s |
| 产物 | `wse_runner`，16.8 MB |
| 总退出码 | 0 |

## smoke 套件

```bash
python3 tools/run_timed_wse_machine.py --simulator <build>/wse_runner --output <out> --suite smoke
```

结果 **8/8 PASS**，退出码 0：

| 用例 | 结果 |
| --- | --- |
| timed-one-hop | PASS, 431 NoC cycles |
| timed-disjoint-links | PASS, 431 NoC cycles |
| timed-branching-multicast | PASS, 432 NoC cycles |
| timed-shared-link | PASS, 631 NoC cycles |
| timed-two-hop-pipeline | PASS, 438 NoC cycles |
| hop-three-cycles | PASS, 433 NoC cycles |
| calendar-slot-one | PASS, 1253 NoC cycles |
| landing-permit-stall | PASS, 434 NoC cycles |

## 逐字节一致性

同一批用例的 `output.bin` 与 `events.jsonl` 与既有基线快照逐一比对，**8/8 一致**。
这说明并行相关改动没有改变模型语义。

## 与源目录的差异

本目录除本文件与 [REPRODUCE.md](REPRODUCE.md) 之外与 `designs/wse_model` 逐字节一致。唯一例外是
`docs/parallel/wse-node-parallel.md`：该文件按仓库 markdownlint 规则修正了 5 处格式
（两处代码块补语言标记、标题前补空行、裸 URL 加尖括号），正文内容未改。

## 未运行

- `--suite allgather`。
- Verilog 后端与 RTL 仿真。
- 仓库 API gate、example gate 与 nightly。
- 多线程加速比测量（`PYC_WORKERS=1/2/4/8`）：本目录只确立功能一致，未给出 40 节点上的并行扩展数据。

## 结论

在保持每节点独立实例化的前提下，40 节点模型的构建与 smoke 套件全部通过，
输出与既有基线逐字节一致。
