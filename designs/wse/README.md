# WSE 通信模型

本目录收录三套独立的 pyCircuit WSE 实现，保留各自的模型边界和编译器依赖。

| WSE 实现 | 内容 | 入口 |
| --- | --- | --- |
| 基于 PR #443 编译器的实现 | 3×3 NoC；任务提交、报到对齐、定时发送、实际载荷接收和轮次退出；不实现处理核 | [wse_pr443](wse_pr443/README.md) |
| 来自 PR #393 的实现 | PR #393 的 40 节点载体、32 成员控制/路由/接收模型，含独立参考、System 场景与历史编译复现工具 | [wse_pr393](wse_pr393/README.md) |
| 40 节点逐节点实例化实现 | 40 节点定时机器模型：每个节点的存储为独立子模块（40 个 `NodeBank` + 40 个 `NodeStaging`），生成代码含 85 个可委派任务；含定时模型、smoke 用例与构建工具 | [wse_node40](wse_node40/README.md) |

`wse_pr443` 来自 `/home/lc/tmp/wse-task-engine`。`wse_pr393` 来自
[PR #393](https://github.com/PTO-ISA/pyCircuit/pull/393) 的提交
`e4abd8baa054191a20ff4494605875faf482dec1`，原目录为 `designs/wse_model`。
`wse_node40` 来自分支 `feat/parallel-subtrees` 的 `designs/wse_model`（基点
`6fbdc0bbcc0a610c9b2dbc2721638dac0be15c26`），该版本在 PR #393 模型之上把每节点
存储拆成独立子模块实例。
原始输入的 SHA256 见 [source-origin.json](source-origin.json)。
`wse_pr393` 的许可证、设计原文和历史验证记录保留；其 `VALIDATION.md` 中
“本次发布候选”指 PR #393，不是本分支。当前导入检查见 [VALIDATION.md](VALIDATION.md)。

本分支从主线 `74a0078d7de18106f928319a2b30d28084af8d8d` 建立，仅导入示例。
三套示例依赖不同的历史编译器版本，不能据源码导入认定它们已经在该主线上
完成编译和仿真。编译器补丁仅作为复现输入存放于示例目录。

三者都是 WSE 实现，不是需要组合使用的子模块。`wse_pr443` 中的编号
表示编译器依赖，不表示该实现原本包含在 PR #443 中。

## 设计依据

- [WSE 系统白皮书](wse_pr393/docs/design/wse-system-architecture-whitepaper.md)
- [Calendar 方案与 align 流程](wse_pr393/docs/design/wse-calendar-scheme.md)

各项目独立运行，不注册到编译器示例 smoke 门禁。
