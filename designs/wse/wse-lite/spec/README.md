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

## PTO 程序输入 {#WSE-INTENT-002}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

编译器生成的 PTOAS Linx 程序必须 (MUST) 能与物理部署分开提供，用同一份 IR 验证不同 PE 的指令流。

## 导入与部署 {#WSE-REQ-002}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-002 -->

输入必须 (MUST) 通过 PTOAS 的 Linx 校验。部署给出核、PE、调用顺序和视图地址。
导入必须保留函数内的读写依赖、形状和布局。仅凭调用顺序不得推断跨核通信或同步。
更换支持的拷贝 IR 或调度时，必须复用同一份双节点可执行文件。

## PE 指令流 {#WSE-SPEC-004}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[导入器](../pto/import.cpp)读取静态 FP32 视图和局部 Tile。
[驱动](../pto/driver.py)必须 (MUST) 在指定 PE 的调用位置按 IR 顺序展开操作。每次调用分配独立的逻辑 Tile 编号，
每次写产生新版本，每次读引用此前最后一次写。地址和行距以字节为单位。无效输入不得产生新程序。

## 双节点拷贝 {#WSE-SPEC-005}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

部署显式提供源数据及目的计数器和 SPR 时，[拷贝示例](../pto/copy.json)由节点 0 发送、
节点 1 按累积阈值等待后从本地 SRAM 读回。每次传输 1 至 4 个连续 FP32 元素，目的区间互不重叠。
源数据按位装入立即数。程序必须 (MUST) 容纳于各自的 5 位 PC 地址空间，超限或需要计算的程序不得截断或跳过指令。

## PTO 输入验收 {#WSE-VER-002}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-004,WSE-SPEC-005 -->

[独立验收](../verification/pto.py)检查矩阵乘布局、地址和读写关系、Softmax 操作顺序以及错误形状的拒绝。
向量加法在 40 个核的 PE 0 上各展开为两次加载、一次加法和一次存储。旧版 Mesh 兼容性测试逐条核对发射记录。
双节点示例中的两个核必须 (MUST) 在 80 周期内停止，源端无通知、目的端 C1 为 2，地址 64 至 92 的 8 个字与独立 FP32 位模式一致。

## 运行时装载 {#WSE-SPEC-006}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[运行时驱动](../pto/replay.py)必须 (MUST) 从 `workload.json` 生成两份指令序列，
通过 [C++ driver](../pto/host.cpp) 和 [Pair](../node.py) 的两个程序端口同时装载。
每拍每核写一条指令，短程序用 HALT 补齐。装载期间 PC 保持为零，不能提前执行访存或通信。
释放装载信号后两个核自主取指，运行期不得由主机替代 PC 推进。两个核均取到 HALT 时结束。
装载拍数包含最后的 HALT，执行拍数从释放装载到首次观测到双核停机，复位单独处理。

## 运行时装载验收 {#WSE-VER-003}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-006 -->

[固定回归](../verification/bench.py)必须 (MUST) 核对装载期间的 PC 和执行后的停机状态。
[运行时测试](../verification/pto.py)依次输入原始拷贝、重排后的部署和不同 IR，
逐次核对接收顺序、地址、位模式和双方计数。三次执行前后的仿真器 SHA-256 和修改时间必须一致。
