---
doc_id: WSE-DOC-NODE
status: draft
authority: normative
owner: wse-lite
---

<!-- markdownlint-disable MD022 -->

# WSE-Lite 双节点规格

## 目标 {#WSE-INTENT-001}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

每个 Node 自主执行自己的程序。核等待期间，发送、接收和写回必须 (MUST) 能独立推进。

## 可见性 {#WSE-REQ-001}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-001 -->

每次 WriteNotify 必须 (MUST) 在整个 Tile 对消费者可见时恰好计数一次。
Subscribe 以累积计数为准。Wait 和 WaitAny 只能消费已满足的订阅，等待完成后计数不清零。

## SHA 与 SRAM {#WSE-SPEC-001}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

两项接收 FIFO 必须 (MUST) 按序接收对端发来的 Tile。512 KiB 同步 SRAM 按 32 位字读写，每拍最多写一个字。
地址为四字节对齐的字节偏移。每个 Tile 长 1 至 16 字节，低字节先写。
末字用字节掩码保留范围外的数据。最后一次写回与指定计数器加一原子提交。
本地 STORE 优先使用写端口，SHA 保留进度。同步读在下一拍返回请求时的已提交值，同址同拍读写返回旧值。

## SSA 与 SPR {#WSE-SPEC-002}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

四个计数器的初值必须 (MUST) 为零，32 位无符号计数禁止回绕。四个 SPR 各保存一个订阅。
同一个 C 最多有一个尚未达标的订阅。有效订阅在已提交计数大于等于阈值时就绪，
包括先写回后订阅、订阅与写回同拍的情况。已就绪的事件保留到消费。
Wait 只消费指定 SPR。WaitAny 只消费掩码内编号最小的就绪 SPR，返回其编号。
没有匹配项时，调用者的整条 Rule 暂停。

## 自主执行与发送 {#WSE-SPEC-003}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

每个核必须 (MUST) 从 PC 0 开始顺序取指。加乘指令在指定周期数结束时写回，同步读在下一拍写回。
Wait、WaitAny 未就绪或发送队列无空间时，当前指令及 PC 保持。
WriteNotify 将完整 Tile 快照放入两项发送队列后即可继续。独立发送 Rule 将 Tile 移交给对端的接收 FIFO。
每级 FIFO 最早下一拍可读，满时反压。HALT 只停止本核取指。

## 验收 {#WSE-VER-001}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-001,WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003 -->

[双节点场景](../verification/bench.py) 在行为级 C++ 仿真中先装载 32 周期，再执行 80 周期。
两轮分别等待 C1 达到 2 和 4，检查最后一字提交时机、部分字覆盖、完整数据和反向回复。
核以回复作为复用缓冲区的许可。检查本地读回值 204、迟到订阅、WaitAny 掩码及低编号优先级，
两个核都必须 (MUST) 到达 HALT。

## 每核程序输入 {#WSE-INTENT-002}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

使用者必须 (MUST) 能用一个文件完整指定两核行为，更换程序时复用同一份仿真器。

## 程序与硬件分离 {#WSE-REQ-002}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-002 -->

发送、订阅、等待、访存和控制流必须 (MUST) 由各核指令显式给出。驱动不得推断对端指令、重排或代替硬件执行。

## 指令输入 {#WSE-SPEC-004}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[驱动](../driver/run.py)必须 (MUST) 按 JSON 的 `cores` 键 0、1 选择两个程序，数组下标对应本核 PC。
每核 1 至 32 条指令，以显式 HALT 结束。指令字段见[输入格式](../README.md#输入格式)。
未知指令、越界操作数和超出程序的跳转目标必须在装载前拒绝，不能截断。

## 结果采样 {#WSE-SPEC-005}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[主机驱动](../driver/host.cpp)必须 (MUST) 从两核 NodeState 采样停机状态、PC、四个计数和八个完整的 128 位寄存器。
首次观测到双核均停机即结束，不能假定在途 Tile 已到达。程序须自行等待需要的数据。
超过执行拍数上限不得报告成功。

## 运行时装载 {#WSE-SPEC-006}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[Pair](../node.py) 的两个程序端口必须 (MUST) 同步装载，每拍每核一条指令，短程序用 HALT 补齐。
装载期间 PC 保持为零，不能提前执行访存或通信。释放装载信号后两个核自主取指。
装载拍数包含最后的 HALT，执行拍数从释放装载到首次观测到双核停机，复位单独处理。

## 双节点拷贝验收 {#WSE-VER-002}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-004,WSE-SPEC-005 -->

[双节点 Copy](../examples/copy.json) 中核 0 发送两个 16 字节 Tile，核 1 用 SPR3 等待 C1 达到 2。
[运行时测试](../verification/programs.py)必须 (MUST) 核对地址 64 至 92 的 8 个读回字与独立 FP32 位模式一致，
源端计数全零，目的端只有 C1 计数为 2。仅将等待阈值升至 3 时必须超时。

## 运行时装载验收 {#WSE-VER-003}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-006 -->

[固定回归](../verification/bench.py)必须 (MUST) 核对装载期间的 PC 和执行后的停机状态。
[运行时测试](../verification/programs.py)使用同一可执行文件运行双向各一次拷贝和含分支的计算程序。
改变加法延迟应相应改变执行拍数，计算结果不变。
