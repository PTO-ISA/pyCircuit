# WSE-Lite 单节点

[Node](node.py) 在一个 pyCircuit Module 中实现写入、订阅和等待。
生产者直接把 Tile 交给本节点，消费者从同一块 SRAM 读回数据。
本阶段只有一个生产者和一个消费者，没有路由器、链路或远端节点。

## 运行

按[安装说明](../../../docs/getting-started/installation.md)从当前仓库构建 CompilerDev 和 Runtime。
需要 Python 3.11+、CMake 3.25+、Ninja、C++20 和 Icarus Verilog（含 vvp）。
在仓库根目录执行以下命令。

```bash
bash designs/wse/wse-lite/test.sh
```

脚本默认使用仓库的 `.pycircuit_out/install`，产物位于 `.pycircuit_out/wse-lite`。
可用 `PYC_TOOLCHAIN_ROOT` 和 `WSE_BUILD_DIR` 指定其他绝对路径，构建目录应放在项目源目录外。
[验证场景](verification/bench.py) 独立编译后与 Node 链接，生成 C++ 和 Verilog。
查看 `system-verification/serial.stdout` 中的事件，或查看 `system-verification/verification.json` 中的验证记录。

## 操作接口

每个调用者在自己的 Rule 中调用同一个 `node = Node()` 实例的方法。生产者和消费者各有独立的指令序列。

| 方法 | 作用 |
| --- | --- |
| `node.WriteNotify(dst, y, length, notify)` | 将写请求放入两项 FIFO。地址是 512 KiB 本地 SRAM 中的四字节对齐偏移，取 128 位 y 的低 length 字节，长度为 1 至 16。notify 是目标 C 编号。 |
| `node.Subscribe(C, expval, notify)` | 将计数器 C 和绝对阈值绑定到 notify 指定的 SPR。C 和 SPR 各自编号 0 至 3。 |
| `node.Wait(spr)` | 等待并消费指定 SPR。 |
| `node.WaitAny(mask)` | 等待四位掩码选中的任一 SPR。返回并消费最低编号的就绪项。位 0 对应 SPR 0。 |
| `node.ReadRequest(addr)` / `node.ReadResult()` | 发起对齐的 32 位同步读，下一拍取得数据。 |

写入入队后，SHA 每拍写一个 32 位字。最后一个字与计数更新一起提交。
SSA 按 SPR 保存订阅。计数单调递增，因此用有效订阅和已提交计数直接计算就绪位，
即使订阅登记晚于写入，也不会错过事件。同一 C 最多有一个待达标的订阅，SPR 消费后才能复用。
等待会暂停调用者所在的 Rule，独立的写回 Rule 仍能工作。

[两轮示例](verification/bench.py) 用 C1 累计四次写入，先等待阈值 2，再等待阈值 4。
消费者可以在 Wait 成功的同一条 Rule 中请求读取数据。多字写入的中间结果可能提前可见，
需要完整 Tile 的消费者应先等待对应事件。生产者负责避免覆盖尚未读完的数据。

详见[单节点规格](spec/README.md)和[通信设计](spec/wse-lite-notification.md)。
原有 5×8 Mesh、Calendar、PGAS 和工作负载保留在[旧版备份](../wse-lite-backup/README.md)。
