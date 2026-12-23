# WSE-Lite 负载与仿真

以下命令均在 `designs/wse/wse-lite` 目录中运行。首次运行前按[构建说明](../README.md#快速运行)构建仿真器。

## 运行九核示例

运行 JSON 负载时，每次启动都会复位。运行阶段只需要 Python 标准库和已构建的
`.pycircuit_out/mesh/wse-mesh`。

```bash
python3 scripts/run.py workloads/mesh.json
```

[mesh.json](../workloads/mesh.json) 中，核 0、3、6 向核 8 的不同地址发送五个 Tile，共用计数器 C1。
核 8 用 SPR3 等待 C1 达到 5，随后读回八个字。其余五个核执行 HALT，各自的 Router 继续转发。

| 路径 | Tile 长度 | 核 8 的目的地址 | 读回检查 |
| --- | --- | --- | --- |
| 0 → 1 → 2 → 5 → 8 | 1024 B、65 B | 0、2044 | 第一块首尾为 42、33，第二块前两个字为 42、22 |
| 3 → 4 → 5 → 8 | 1024 B、1024 B | 3072、4096 | 核 3 复用同一源地址，两块首字分别为 7、8 |
| 6 → 7 → 8 | 4 B | 1024 | 寄存器发送的值为 99 |

核 0 从本地地址 1020 跨行读取，第二次发送后覆盖源地址。核 3 的第二块从第 64 拍起占用链路
`5 → 8` 共 16 拍，核 0 的第一块在核 5 等到第 81 拍才转发。拍号从释放装载的第 0 拍算起。

最后到达的 65 B 跨越地址 2048，核 8 在第 107、108 拍写回，第 109 拍完成 WAIT。
地址 2108 只改最低字节，R0 读回 `0xaabbcc44`。程序装载 14 拍，执行 127 拍。
将这块的目的地址移到 2048 并同步调整读写地址后，只需写一行，执行时间缩短为 126 拍。

## 运行原双核 Copy

```bash
python3 scripts/run.py workloads/copy.json
```

打开 [workloads/copy.json](../workloads/copy.json) 就能看到完整的两段程序。

| 步骤 | 核 0 | 核 1 |
| --- | --- | --- |
| 准备 | MOV 把第一个 16 字节 Tile 放入 R0 | MOV 把累计阈值 2 放入 R0，SUBSCRIBE 用 SPR3 订阅 C1 |
| 发送 | WRITE_NOTIFY 写对端地址 64，再用 MOV 和 WRITE_NOTIFY 写地址 80 | WAIT 等待 SPR3。写回每完成一个完整 Tile，C1 加一 |
| 读取 | HALT 停止取指，发送队列继续推进 | C1 达到 2 后，8 条 LOAD 读取本地地址 64 到 92，分别写入 R0 到 R7，最后 HALT |

立即数给出源数据的位模式。每个 128 位数从最低字节开始写，源端不含 SRAM 读取。
核 1 在订阅时已经保存阈值，等待结束后可以复用 R0。以下是按 FP32 解读接收寄存器的期望结果。

| 目的地址 | 寄存器 | FP32 值 |
| --- | --- | --- |
| 64、68、72、76 | R0、R1、R2、R3 | 1、−2.5、3.25、4 |
| 80、84、88、92 | R4、R5、R6、R7 | 5、6、7、−8 |

驱动输出 JSON。此例的 `load_cycles` 为 12，`execution_cycles` 为 34（含首次观察到全部核 HALT 的一拍，复位另计）。
两核 `pc` 分别为 4、11，`halted` 均为 true。核 1 的 `counts` 为 `[0, 2, 0, 0]`。
`regs` 给出 8 个寄存器的无符号整数值，读取时应保留 128 位精度。
用 `python3 scripts/verify.py` 自动核对全部 8 个字、反向发送、计算循环、等待超时、多跳转发、中心节点四向竞争和共享链路上的连续写入。

## 给 AI 的程序生成示例

把本页和 [copy.json](../workloads/copy.json) 一起提供给 AI，试用下面的请求。

> 参考 copy.json，只输出可直接运行的 JSON。改为核 1 向核 0 发送相同的两个 Tile，
> 目的地址和数据顺序保持不变。把通知计数器改成 C2，核 0 用 SPR1 订阅阈值 2，
> 用 WAIT_ANY 等待这个槽，再把 8 个字读到 R0 至 R7。两个核都要显式 HALT。

将输出保存为 `reverse.json`，运行 `python3 scripts/run.py reverse.json`。
核 0 的 `counts` 应为 `[0, 0, 2, 0]`，R0 到 R7 应与上表一致。

## 输入格式

顶层只包含 `cores` 对象。键 `"0"` 到 `"8"` 各对应一个指令数组，数组下标就是 PC。
九核程序的每条 WRITE_NOTIFY 都要指定目的坐标 `x` 和 `y`，取值均为 0 到 2。
原四核格式保留左上角 2×2 的坐标，程序 0、1、2、3 依次装载到节点 0、1、3、4。输出沿用原程序编号。
兼容原双核格式时只给出键 `"0"` 和 `"1"` 并省略坐标。两核互发，其余节点装载 HALT，输出只列出核 0、1。
每核 1 到 32 条指令，最后一条必须是 `{"op": "HALT"}`，空闲核也要写这一条。
每条指令都有 `op`，其余字段按下表填写。字段名与操作名区分大小写。

| op | 必填字段 | 行为 |
| --- | --- | --- |
| MOV | reg, imm | R[reg] 写入立即数 |
| ADD、MUL | reg, imm | 对 R[reg] 做立即数加法、乘法，保留低 128 位。可选 latency 为 1 到 255 拍，默认 1 |
| LOAD、STORE | reg, addr | 本地 32 位同步读占两拍，写低 32 位占一拍 |
| WRITE_NOTIFY | reg 或 src, x, y, addr, length, counter | 从寄存器低字节或本地 SRAM 地址 src 读取 length 字节，目的端完整写回后递增 counter |
| SUBSCRIBE | counter, reg, spr | 用寄存器低 32 位作累计阈值，订阅本地计数器 |
| WAIT | spr | 等到指定槽就绪并消费该订阅，计数保留 |
| WAIT_ANY | mask, reg | 消费掩码中最低编号的就绪槽，把编号写入寄存器 |
| BNE | reg, imm, target | 寄存器值与立即数不等时跳转到本核 target |
| JMP | target | 无条件跳转到本核 target |
| HALT | 无 | 停止本核取指 |

- `reg` 为 0 到 7。`imm` 为 128 位无符号整数，推荐大数用十六进制字符串，避免精度损失。
- `addr` 和 `src` 是 27 位字节偏移，按 4 字节对齐。每核 100 MiB SRAM 的最后一个字从 `104857596` 开始。
  超出容量的行读回零，写入忽略。WriteNotify 仍按 Tile 计数。
- `WRITE_NOTIFY` 使用 `reg` 时长度为 1 到 16 字节，使用 `src` 时为 1 到 1024 字节。两者只填一个。
  发送队列有空间时，寄存器发送占一拍，SRAM 发送占三拍，源跨行时占四拍。程序应保持源数据稳定直至读取完成。
- `counter` 和 `spr` 各为 0 到 3。`mask` 为 1 到 15，第 i 位选择 SPR i。每个槽同时只保存一个订阅，同一计数器最多有一个尚未达标的订阅。
- 全部核停机即结束采样。需要保证对端数据已可见时，在接收程序中写出订阅和等待。驱动不会等待在途数据排空。
- 执行上限默认 10000 拍，可用 `--max-cycles 100` 修改。超时会报告九个 PC 并以非零状态退出。

## 装载与固定回归

[运行时驱动](../scripts/run.py) 读取 JSON，逐条校验指令字段，通过标准输入传给
[SDK 主机驱动](../scripts/host.cpp)。后者每拍通过 Mesh 的九个 `ProgramWord` 端口各写一条指令，
短程序用 HALT 补齐。装载完毕后，九核从 PC 0 自主执行，驱动从 `NodeState` 采样结果。

- `execute` 用本地 PC 取指。等待或发送队列无空位时保持 PC。
- `WriteNotify` 直接把完整 Tile 写入本地注入 FIFO。
- 每个 Router 的 `rotate` 按本地、北、南、东、西的顺序每拍切换输入。`transfer` 先匹配 X，再匹配 Y，两者都相符才送给本地 SHA。
  输入未到达、输出忙或已满时，本拍不转发，下一拍照常轮转。单个输入每五拍有一次机会。
- 每条单向 Link 在发送时为 Tile 预留一个 FIFO 槽，按 `ceil(length / 64)` 拍独占链路。已完成的前一块仍可取走。
- `writeback` 从接收 FIFO 取 Tile，每拍最多写一行 1024 B，最后一行提交时递增本地计数。

[闭合 @ac.system](../scripts/bench.py) 通过相同端口装载 [workloads/persistent.py](../workloads/persistent.py) 的固定回归程序。
运行 `bash scripts/test.sh`，从 GFIR 生成行为级 C++，装载 32 拍后执行 160 拍。
核 0 和核 8 跨对角线运行两轮，其他核停机，沿途 Router 继续转发。成功时 `WSE-Lite complete` 记录 4 次数据通知、2 次结果通知和最终值 204。
构建目录默认为仓库下的 `.pycircuit_out/wse-lite-behavioral`，可用 `WSE_BUILD_DIR` 指定其他绝对路径。
