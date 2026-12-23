---
doc_id: WSE-DOC-NODE
status: draft
authority: normative
owner: wse-lite
---

<!-- markdownlint-disable MD022 -->

# WSE-Lite 3×3 Mesh 规格

## 目标 {#WSE-INTENT-001}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

每个 Node 自主执行自己的程序。核等待期间，发送、接收和写回必须 (MUST) 能独立推进。

## 可见性 {#WSE-REQ-001}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-001 -->

每次 WriteNotify 必须 (MUST) 在整个 Tile 对消费者可见时恰好计数一次。
Subscribe 以累积计数为准。Wait 和 WaitAny 只能消费已满足的订阅，等待完成后计数不清零。

## SHA 与 SRAM {#WSE-SPEC-001}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

两项接收 FIFO 必须 (MUST) 按序接收本地 Router 投递的 Tile。每核 100 MiB 同步 SRAM 共 102400 行，每行 1024 B，读写端口每拍各能访问一行。
地址采用 27 位字节偏移，高 17 位为行号，低 10 位为行内偏移。起始地址按 4 字节对齐。
超出物理容量的行沿用同步内存语义，读返回零，写入忽略。
每个 Tile 长 1 至 1024 字节，低字节在低地址。
SHA 用字节掩码保留范围外的数据，单行写回占一拍，跨行时先写低地址行，再写下一行。最后一次写回与指定计数器加一原子提交。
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
WriteNotify 从 128 位寄存器或本地 SRAM 取数，将携带目的坐标的完整 Tile 快照放入两项本地注入 FIFO 后即可继续。
SRAM 源逐行同步读取，跨行时连续两拍发出读请求。保存读回值后再尝试入队，受阻时保留快照。
每级 FIFO 最早下一拍可读，满时反压。HALT 只停止本核取指。

## 3×3 Mesh {#WSE-SPEC-007}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-001 -->

节点编号为 `3*y+x`，坐标各占两位，取值为 0 到 2。每个 [Router](../model/router.py) 必须 (MUST) 先沿 X 转发，再沿 Y 转发，
两个坐标均匹配才投递本地接收 FIFO。边界缺少邻居的端口接空闲 Link。过路 Tile 不改变本地 SRAM 和计数。
每条单向 Link 独立传输，带宽为 64 B/cycle，只计算有效载荷。每跳占用 `ceil(length / 64)` 拍，发送当拍计入。
若第 t 拍接收一个占用 L 拍的 Tile，则第 t+L 拍才可将它转发，同时可接收下一块。
Link 的两项 FIFO 包含在途 Tile，发送时预留一项。传输期间可以取走此前已完成的 Tile。
本地 TX 和 RX 是普通两项 FIFO，不收取链路传输时间。
每个 Router 从执行首拍起按本地、北、南、东、西固定轮转，每拍最多转发一个完整 Tile。
输入出队和输出入队原子提交，输入尚不可读、输出忙或已满时只推进轮转。核等待和停机均不阻止转发。

## 验收 {#WSE-VER-001}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-001,WSE-SPEC-001,WSE-SPEC-002,WSE-SPEC-003 -->

[对角线双向传输](../scripts/bench.py) 在行为级 C++ 仿真中先装载 32 周期，再执行 160 周期。
两轮分别等待 C1 达到 2 和 4，检查最后一行提交时机、部分字覆盖、完整数据和反向回复。
核 8 把回复写到核 0 的最后一个字（地址 104857596），核 0 读回结果后复用缓冲区。检查本地读回值 204、迟到订阅、WaitAny 掩码及低编号优先级，
核 0 和核 8 必须 (MUST) 到达 HALT，核 1 至核 7 保持停机且所有计数为零。

## 每核程序输入 {#WSE-INTENT-002}
<!-- ndf: kind=requirement modality=must refinement=L0 domain=behavior status=draft -->

使用者必须 (MUST) 能用一个文件完整指定九核行为，更换程序时复用同一份仿真器。

## 程序与硬件分离 {#WSE-REQ-002}
<!-- ndf: kind=requirement modality=must refinement=L1 domain=behavior status=draft refines=WSE-INTENT-002 -->

发送、订阅、等待、访存和控制流必须 (MUST) 由各核指令显式给出。驱动不得推断对端指令、重排或代替硬件执行。

## 指令输入 {#WSE-SPEC-004}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[驱动](../scripts/run.py)必须 (MUST) 按 JSON 的 `cores` 键 0 到 8 选择九个程序，数组下标对应本核 PC。
WRITE_NOTIFY 必须指定目的坐标 x、y。数据源 `reg` 和 `src` 二选一，前者长度最多 16 B，后者最多 1024 B。
旧的四核程序按左上角 2×2 的原坐标映射到核 0、1、3、4。
双核输入仅使用键 0、1 并省略坐标，两核互为目的地。未指定的节点装载 HALT，输出沿用输入程序编号。
每核 1 至 32 条指令，以显式 HALT 结束。指令字段见[输入格式](usage.md#输入格式)。
未知指令、超出字段位宽的操作数和超出程序的跳转目标必须在装载前拒绝，不能截断。

## 结果采样 {#WSE-SPEC-005}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[主机驱动](../scripts/host.cpp)必须 (MUST) 从九核 NodeState 采样停机状态、PC、四个计数和八个完整的 128 位寄存器。
首次观测到九核均停机即结束，不能假定在途 Tile 已到达。程序须自行等待需要的数据。
超过执行拍数上限不得报告成功。

## 运行时装载 {#WSE-SPEC-006}
<!-- ndf: kind=requirement modality=must refinement=L2 domain=behavior status=draft refines=WSE-REQ-002 -->

[Mesh](../model/mesh.py) 的九个程序端口必须 (MUST) 同步装载，每拍每核一条指令，短程序用 HALT 补齐。
装载期间 PC 保持为零，不能提前执行访存或通信。释放装载信号后九个核自主取指。
装载拍数包含最后的 HALT，执行拍数从释放装载到首次观测到九核停机，复位单独处理。

## 双节点拷贝验收 {#WSE-VER-002}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-004,WSE-SPEC-005 -->

[双节点 Copy](../workloads/copy.json) 中核 0 发送两个 16 字节 Tile，核 1 用 SPR3 等待 C1 达到 2。
[运行时测试](../scripts/verify.py)必须 (MUST) 核对地址 64 至 92 的 8 个读回字与独立 FP32 位模式一致，
源端计数全零，目的端只有 C1 计数为 2。仅将等待阈值升至 3 时必须超时。

## 运行时装载验收 {#WSE-VER-003}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-REQ-002,WSE-SPEC-006 -->

[固定回归](../scripts/bench.py)必须 (MUST) 核对装载期间的 PC 和执行后的停机状态。
[运行时测试](../scripts/verify.py)使用同一可执行文件运行双向各一次拷贝和含分支的计算程序。
改变加法延迟应相应改变执行拍数，计算结果不变。

## 多跳与竞争验收 {#WSE-VER-004}
<!-- ndf: kind=verification modality=must refinement=L3 domain=verification status=draft verifies=WSE-SPEC-007,WSE-SPEC-001,WSE-SPEC-003 -->

[九核程序](../workloads/mesh.json) 中核 0、3、6 分别向核 8 发送两块、两块和一块 Tile，核 0 与核 3 共用链路 `5 → 8`。
[运行时测试](../scripts/verify.py) 必须 (MUST) 检查核 8 的 C1 为 5，其余计数均为零，八个读回字与源数据及字节掩码一致。
核 0 从本地 SRAM 跨行读取 1024 B 和 65 B。最后一块跨行写回时，程序应比单行写回多用一拍。
中心核 4 的四个邻居同时向它发送 Tile 时，等待 C0 达到 4 后须能读回全部四个值。
核 0 和核 1 共用链路向核 4 连续发送共八个 Tile 时，逐块读回数据和最终计数必须正确。
[独立链路检查](../scripts/bench.py) 连续发送 64、65、1024、64 B，必须在第 0、1、3、19 拍分别接受。
