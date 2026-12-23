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

每个 Node 自主执行自己的程序。核等待期间，发送、接收和写回必须能独立推进。

## 可见性 {#WSE-REQ-001}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-001 -->

每次 WriteNotify 应在整个 Tile 对消费者可见时恰好计数一次。
Subscribe 以累积计数为准。Wait 和 WaitAny 只能消费已满足的订阅，等待完成后计数不清零。

## SHA 与 SRAM {#WSE-SPEC-001}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

两项接收 FIFO 按序接收对端发来的 Tile。512 KiB 同步 SRAM 按 32 位字读写，每拍最多写一个字。
地址为四字节对齐的字节偏移。每个 Tile 长 1 至 16 字节，低字节先写。
末字用字节掩码保留范围外的数据。最后一次写回与指定计数器加一原子提交。
本地 STORE 优先使用写端口，SHA 保留进度。同步读在下一拍返回请求时的已提交值，同址同拍读写返回旧值。

## SSA 与 SPR {#WSE-SPEC-002}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

四个计数器初值为零，32 位无符号计数禁止回绕。四个 SPR 各保存一个订阅。
同一个 C 最多有一个尚未达标的订阅。有效订阅在已提交计数大于等于阈值时就绪，
包括先写回后订阅、订阅与写回同拍的情况。已就绪的事件保留到消费。
Wait 只消费指定 SPR。WaitAny 只消费掩码内编号最小的就绪 SPR，返回其编号。
没有匹配项时，调用者的整条 Rule 暂停。

## 自主执行与发送 {#WSE-SPEC-003}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

每个核从 PC 0 开始顺序取指。加乘指令在指定周期数结束时写回，同步读在下一拍写回。
Wait、WaitAny 未就绪或发送队列无空间时，当前指令及 PC 保持。
WriteNotify 将完整 Tile 快照放入两项发送队列后即可继续。独立发送 Rule 将 Tile 移交给对端的接收 FIFO。
每级 FIFO 最早下一拍可读，满时反压。HALT 只停止本核取指。

## 验收 {#WSE-VER-001}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-001,WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003 -->

[双节点场景](../verification/bench.py) 在行为级 C++ 仿真中运行 80 周期。
两轮分别等待 C1 达到 2 和 4，检查最后一字提交时机、部分字覆盖、完整数据和反向回复。
核以回复作为复用缓冲区的许可。检查本地读回值 204、迟到订阅、WaitAny 掩码及低编号优先级，
两个核均须到达 HALT。
