---
doc_id: WSE-DOC-NODE
status: draft
authority: normative
owner: wse-lite
---

<!-- markdownlint-disable MD022 -->

# WSE-Lite 2×2 Mesh 规格

## 目标 {#WSE-INTENT-001}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

每个 Node 自主执行自己的程序。核等待期间，发送、接收和写回必须 (MUST) 能独立推进。

## 可见性 {#WSE-REQ-001}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-001 -->

每次 WriteNotify 必须 (MUST) 在整个 Tile 对消费者可见时恰好计数一次。
Subscribe 以累积计数为准。Wait 和 WaitAny 只能消费已满足的订阅，等待完成后计数不清零。

## SHA 与 SRAM {#WSE-SPEC-001}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

两项接收 FIFO 必须 (MUST) 按序接收本地 Router 投递的 Tile。512 KiB 同步 SRAM 按 32 位字读写，每拍最多写一个字。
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
WriteNotify 将携带目的坐标的完整 Tile 快照放入两项本地注入 FIFO 后即可继续。
每级 FIFO 最早下一拍可读，满时反压。HALT 只停止本核取指。

## 2×2 Mesh {#WSE-SPEC-007}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

节点编号为 `2*y+x`，坐标各占一位。每个 [Router](../router.py) 必须 (MUST) 先沿 X 转发，再沿 Y 转发，
两个坐标均匹配才投递本地接收 FIFO。每条单向 Link 深度为 2。过路 Tile 不改变本地 SRAM 和计数。
每个 Router 从执行首拍起按本地、水平、垂直固定轮转，每拍最多转发一个完整 Tile。
输入出队和输出入队原子提交，输入为空或输出已满时只推进轮转。核等待和停机均不阻止转发。

## 验收 {#WSE-VER-001}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-001,WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003 -->

[对角线双向传输](../verification/bench.py) 在行为级 C++ 仿真中先装载 32 周期，再执行 96 周期。
两轮分别等待 C1 达到 2 和 4，检查最后一字提交时机、部分字覆盖、完整数据和反向回复。
核以回复作为复用缓冲区的许可。检查本地读回值 204、迟到订阅、WaitAny 掩码及低编号优先级，
核 0 和核 3 必须 (MUST) 到达 HALT，核 1 和核 2 保持停机且所有计数为零。

## 每核程序输入 {#WSE-INTENT-002}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

使用者必须 (MUST) 能用一个文件完整指定四核行为，更换程序时复用同一份仿真器。

## 程序与硬件分离 {#WSE-REQ-002}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-002 -->

发送、订阅、等待、访存和控制流必须 (MUST) 由各核指令显式给出。驱动不得推断对端指令、重排或代替硬件执行。

## 指令输入 {#WSE-SPEC-004}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[驱动](../driver/run.py)必须 (MUST) 按 JSON 的 `cores` 键 0 到 3 选择四个程序，数组下标对应本核 PC。
WRITE_NOTIFY 必须指定目的坐标 x、y。兼容旧的双核输入时，仅使用键 0、1 并省略坐标，
两核互为目的地，核 2 和核 3 装载 HALT，仅输出前两个核的状态。
每核 1 至 32 条指令，以显式 HALT 结束。指令字段见[输入格式](../README.md#输入格式)。
未知指令、越界操作数和超出程序的跳转目标必须在装载前拒绝，不能截断。

## 结果采样 {#WSE-SPEC-005}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[主机驱动](../driver/host.cpp)必须 (MUST) 从四核 NodeState 采样停机状态、PC、四个计数和八个完整的 128 位寄存器。
首次观测到四核均停机即结束，不能假定在途 Tile 已到达。程序须自行等待需要的数据。
超过执行拍数上限不得报告成功。

## 运行时装载 {#WSE-SPEC-006}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[Mesh](../mesh.py) 的四个程序端口必须 (MUST) 同步装载，每拍每核一条指令，短程序用 HALT 补齐。
装载期间 PC 保持为零，不能提前执行访存或通信。释放装载信号后四个核自主取指。
装载拍数包含最后的 HALT，执行拍数从释放装载到首次观测到四核停机，复位单独处理。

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

## 多跳与竞争验收 {#WSE-VER-004}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-SPEC-007,WSE-SPEC-001,WSE-SPEC-003 -->

[四核程序](../examples/mesh.json) 中核 0 经停机的核 1 向核 3 写入 42，核 2 向核 3 写入 99。
[运行时测试](../verification/programs.py) 必须 (MUST) 检查两个值及核 3 的 C1 为 2，其余计数均为零。
核 0 和核 1 共用链路向核 3 连续发送共八个 Tile 时，逐块读回数据和最终计数必须正确。
