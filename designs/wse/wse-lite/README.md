# WSE-Lite 双节点

[Pair](node.py) 用两条单向 FIFO 连接两个自主取指的 Node。
[运行时 driver](pto/README.md) 从 `workload.json` 装载双节点拷贝程序，换 IR 或调度时直接复用同一份仿真器。
[闭合 System](verification/bench.py) 通过相同端口装载[固定回归程序](kernel.py)，观察结果并检查断言。

装载时 `load_program` 每拍写入一条指令。执行时有三条独立推进的 Rule。

- `execute` 用本地 PC 取指，执行计算、访存、分支和通信指令。
- `transmit` 把 TX 队列中的完整 Tile 送到对端。
- `writeback` 从接收 FIFO 取 Tile，按字写入本地 SRAM，最后一个字提交时递增本地计数。

`Wait` 和 `WaitAny` 只暂停当前核的指令流。即使两边的核都在等待，通信仍能推进。

## 行为级 C++ 仿真

按[安装说明](../../../docs/getting-started/installation.md)从当前仓库构建 CompilerDev 和 Runtime。
需要 Python 3.11+、CMake 3.25+、Ninja 和 C++20。在仓库根目录执行以下命令。

```bash
bash designs/wse/wse-lite/test.sh
```

脚本从已验证的 GFIR 直接生成行为级 C++，先装载 32 拍，再执行原有的 80 拍回归。
SDK 和构建目录默认为 `.pycircuit_out/install` 和 `.pycircuit_out/wse-lite-behavioral`，
可用 `PYC_TOOLCHAIN_ROOT` 和 `WSE_BUILD_DIR` 指定其他绝对路径。
成功时 `WSE-Lite complete` 记录 4 次数据通知、2 次结果通知和最终值 204。

## 程序与接口

每个核有 5 位 PC、32 项指令表和 8 个 128 位寄存器。`ProgramWord` 提供装载标志、地址和指令。
两个核装载完毕后从 PC 0 开始执行。`NodeState` 返回 PC、停机状态、寄存器和通知计数器。
目的节点由 TX 链路确定，地址均为节点内的字节偏移。

| 指令 | 行为 |
| --- | --- |
| MOV、ADD、MUL | 写入立即数，或对寄存器做立即数加法、乘法。加乘指令经过指定的 latency 周期后写回低 128 位。 |
| LOAD、STORE | 读写本地 SRAM 的对齐 32 位字。同步读占两拍，写占一拍。 |
| BNE、JMP、HALT | 寄存器与立即数不等时跳转、无条件跳转、停止取指。 |
| Subscribe | 绑定本地计数器 C、寄存器低 32 位给出的累计阈值和 SPR。 |
| Wait、WaitAny | 消费指定 SPR，或消费掩码内编号最小的就绪 SPR 并将编号写回寄存器。 |
| WriteNotify | 把寄存器低 1 至 16 字节、远端地址和远端 C 放入 TX 队列。队列满时停在本条指令。 |

示例中，节点 0 每轮发送 6 字节和 16 字节两个 Tile。节点 1 依次等待阈值 2 和 4，
读取本轮数据并加 100，回传 101 和 102。节点 0 收到回复后才复用对端缓冲区，
最终将第二轮结果乘 2，存入本地 SRAM 并读回。

详见[双节点规格](spec/README.md)和[通信设计](spec/wse-lite-notification.md)。
[旧版备份](../wse-lite-backup/README.md)保留 5×8 Mesh 和原有工作负载。

## PTO IR 输入

[输入说明和验证命令](pto/README.md)介绍如何导入 PTOAS Linx IR、用 JSON 指定 PE 和地址，
以及如何用上面的双节点运行拷贝示例。原有双节点测试无需安装 PTOAS。
