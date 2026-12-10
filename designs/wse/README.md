# WSE 通信模型

本目录收录两套独立的 pyCircuit WSE 示例，保留各自的模型边界和编译器依赖。

| 示例 | 内容 | 入口 |
| --- | --- | --- |
| 任务引擎 | 3×3 NoC；任务提交、报到对齐、定时发送、实际载荷接收和轮次退出；不实现处理核 | [task_engine](task_engine/README.md) |
| Calendar | PR #393 的 40 节点载体、32 成员控制/路由/接收模型，含独立参考、System 场景与历史编译复现工具 | [calendar](calendar/README.md) |

任务引擎来自 `/home/lc/tmp/wse-task-engine`。Calendar 来自
[PR #393](https://github.com/PTO-ISA/pyCircuit/pull/393) 的提交
`e4abd8baa054191a20ff4494605875faf482dec1`，原目录为 `designs/wse_model`。
原始输入的 SHA256 见 [source-origin.json](source-origin.json)。
Calendar 的许可证、设计原文和历史验证记录保留；其 `VALIDATION.md` 中
“本次发布候选”指 PR #393，不是本分支。当前导入检查见 [VALIDATION.md](VALIDATION.md)。

本分支从主线 `74a0078d7de18106f928319a2b30d28084af8d8d` 建立，仅导入示例。
两套示例依赖不同的历史编译器版本，不能据源码导入认定它们已经在该主线上
完成编译和仿真。编译器补丁仅作为复现输入存放于示例目录。

## 设计依据

- [WSE 系统白皮书](calendar/docs/design/wse-system-architecture-whitepaper.md)
- [Calendar 方案与 align 流程](calendar/docs/design/wse-calendar-scheme.md)

各项目独立运行，不注册到编译器示例 smoke 门禁。
