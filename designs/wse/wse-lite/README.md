# WSE-Lite 双节点

[Pair](node.py) 用两条单向 FIFO 连接两个自主取指的 Node。运行时只需要一份 JSON 文件，
每个核的程序都写在里面。修改数据、地址或等待顺序后，直接用同一个仿真器再跑一次。

## 跑双节点 Copy

按[安装说明](../../../docs/getting-started/installation.md)从当前仓库构建 pyCircuit SDK。
构建需要 Python 3.11+、CMake 3.25+、Ninja 和 C++20。SDK 默认在仓库的
`.pycircuit_out/install`，也可用 `PYC_TOOLCHAIN_ROOT` 指定绝对路径。

从仓库根目录进入示例，先构建一次硬件和主机驱动。

```bash
cd designs/wse/wse-lite
bash driver/build.sh
```

运行时执行以下命令。每次启动都会复位，运行阶段只需要 Python 标准库和已构建的
`.pycircuit_out/driver/wse-pair`。

```bash
python3 driver/run.py examples/copy.json
```

打开 [examples/copy.json](examples/copy.json) 就能看到完整的两段程序。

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

驱动输出 JSON。此例的 `load_cycles` 为 12，`execution_cycles` 为 29（含首次观察到双核 HALT 的一拍，复位另计）。
两核 `pc` 分别为 4、11，`halted` 均为 true。核 1 的 `counts` 为 `[0, 2, 0, 0]`。
`regs` 给出 8 个寄存器的无符号整数值，读取时应保留 128 位精度。
用 `python3 verification/programs.py` 自动核对全部 8 个字、反向发送、计算循环和等待超时。

## 给 AI 的程序生成示例

把本页和 [copy.json](examples/copy.json) 一起提供给 AI，试用下面的请求。

> 参考 copy.json，只输出可直接运行的 JSON。改为核 1 向核 0 发送相同的两个 Tile，
> 目的地址和数据顺序保持不变。把通知计数器改成 C2，核 0 用 SPR1 订阅阈值 2，
> 用 WAIT_ANY 等待这个槽，再把 8 个字读到 R0 至 R7。两个核都要显式 HALT。

将输出保存为 `reverse.json`，运行 `python3 driver/run.py reverse.json`。
核 0 的 `counts` 应为 `[0, 0, 2, 0]`，R0 到 R7 应与上表一致。

### 输入格式

顶层只包含 `cores` 对象。键 `"0"` 和 `"1"` 各对应一个指令数组，数组下标就是 PC。
每核 1 到 32 条指令，最后一条必须是 `{"op": "HALT"}`，空闲核也要写这一条。
每条指令都有 `op`，其余字段按下表填写。字段名与操作名区分大小写。

| op | 必填字段 | 行为 |
| --- | --- | --- |
| MOV | reg, imm | R[reg] 写入立即数 |
| ADD、MUL | reg, imm | 对 R[reg] 做立即数加法、乘法，保留低 128 位。可选 latency 为 1 到 255 拍，默认 1 |
| LOAD、STORE | reg, addr | 本地 32 位同步读占两拍，写低 32 位占一拍 |
| WRITE_NOTIFY | reg, addr, length, counter | 把寄存器低 length 字节发送给对端，目的端完整写回后递增 counter |
| SUBSCRIBE | counter, reg, spr | 用寄存器低 32 位作累计阈值，订阅本地计数器 |
| WAIT | spr | 等到指定槽就绪并消费该订阅，计数保留 |
| WAIT_ANY | mask, reg | 消费掩码中最低编号的就绪槽，把编号写入寄存器 |
| BNE | reg, imm, target | 寄存器值与立即数不等时跳转到本核 target |
| JMP | target | 无条件跳转到本核 target |
| HALT | 无 | 停止本核取指 |

- `reg` 为 0 到 7。`imm` 为 128 位无符号整数，推荐大数用十六进制字符串，避免精度损失。
- `addr` 是 512 KiB SRAM 内按 4 字节对齐的字节偏移。`length` 为 1 到 16 字节，写入不得越界。两核互为唯一对端。
- `counter` 和 `spr` 各为 0 到 3。`mask` 为 1 到 15，第 i 位选择 SPR i。每个槽同时只保存一个订阅，同一计数器最多有一个尚未达标的订阅。
- 两核同时停机即结束采样。需要保证对端数据已可见时，在接收程序中写出订阅和等待。驱动不会补指令或等待在途数据排空。
- 执行上限默认 10000 拍，可用 `--max-cycles 100` 修改。超时会报告两个 PC 并以非零状态退出。

## 装载与固定回归

[运行时驱动](driver/run.py) 读取 JSON，逐条校验指令字段，通过标准输入传给
[SDK 主机驱动](driver/host.cpp)。后者每拍通过 Pair 的两个 `ProgramWord` 端口各写一条指令，
短程序用 HALT 补齐。装载完毕后，两核从 PC 0 自主执行，驱动从 `NodeState` 采样结果。

- `execute` 用本地 PC 取指。等待或发送队列无空位时保持 PC。
- `transmit` 把 TX 队列中的完整 Tile 送到对端。
- `writeback` 从接收 FIFO 取 Tile，按字写入本地 SRAM，最后一个字提交时递增本地计数。

[闭合 @ac.system](verification/bench.py) 通过相同端口装载 [kernel.py](kernel.py) 的固定回归程序。
在本目录运行 `bash test.sh`，从 GFIR 生成行为级 C++，装载 32 拍后执行 80 拍。
成功时 `WSE-Lite complete` 记录 4 次数据通知、2 次结果通知和最终值 204。
构建目录默认为仓库下的 `.pycircuit_out/wse-lite-behavioral`，可用 `WSE_BUILD_DIR` 指定其他绝对路径。

详见[双节点规格](spec/README.md)和[通信设计](spec/wse-lite-notification.md)。
[旧版备份](../wse-lite-backup/README.md)保留 5×8 Mesh 和原有工作负载。
