# 本分支导入验证

基点为主线 `74a0078d7de18106f928319a2b30d28084af8d8d`。
本次仅整理两套示例，未修改编译器或硬件算法。

目录现已由 `task_engine`、`calendar` 分别更名为 `wse_pr443`、`wse_pr393`。
下面保留导入时执行的原始命令和结果；此次更名未重新运行检查。

## 验证范围

检查使用 Python 3.11，实际命令、输出和输入摘要保存在工作区
`docs/gates/logs/wse-model-import/`。以下检查退出码均为 0：

| 检查 | 结果 |
| --- | --- |
| `python -m pytest -c designs/wse/calendar/pyproject.toml designs/wse/calendar/tests/unit -q` | 67 passed |
| Calendar 来源核对 | 69 个 Python 文件 AST 与 PR #393 一致；其余只修改 README/REPRODUCE 的目录路径 |
| 任务引擎来源核对 | `align.py`、`mesh.py`、两个 C++ 检查入口、`fixtures.hpp` 和两份任务输入与原目录逐字节一致 |
| 脚本检查 | 所有 Shell 脚本通过 `bash -n`；环境脚本正确定位新工作区；迁移后的两个复现 CLI 的 `--help` 通过 |
| 依赖补丁检查 | 两份任务引擎补丁对固定版本的临时 Git index 执行 `git apply --cached --check` 通过，未修改编译器工作区 |
| `SKIP=pyc-api-hygiene pre-commit run --files <changed files>` | 全部选中 hook 通过；Ruff 0.11.8、Black 24.10.0 及 Markdownlint 使用仓库锁定版本；跳过项与 CI 该步骤一致 |
| `mkdocs build --strict` | 通过 |
| `git diff --cached --check` | 通过 |

首次格式检查产生了排版修改，并发现两个辅助脚本缺少 `zip(strict=...)`。
修改后重新执行格式门禁和 67 项测试通过；未将首次检查记为通过。

## 未运行

- 两套模型在当前主线上的前端编译、链接、C++ 生成及仿真。
- 完整模型的 Verilog 仿真和全仓 API/example gate/nightly。
- 两套历史编译器的重新构建与历史补丁复现。

原因：本次范围是源码整理发布。两套模型各自的历史编译器依赖随项目保留，
历史结果单独标注；没有复用旧二进制作为本候选的执行证据。

## 追加导入：`wse_node40`

`wse_node40` 由分支 `feat/parallel-subtrees`（基点 `6fbdc0bbcc0a610c9b2dbc2721638dac0be15c26`）
的 `designs/wse_model` 逐字节复制，未修改任何源码。该版本把每个节点的存储拆成独立子模块实例，
生成代码含 85 个可委派任务（40 `NodeBank` + 40 `NodeStaging` + 5）。

本次导入执行的检查（Python 3.11，退出码均为 0）：

| 检查 | 结果 |
| --- | --- |
| `python3 tools/build_wse_machine.py --output <out> --model node --optimization O1` | 退出码 0；`link` 144.64 s、`emit-cpp` 187.69 s、C++ `build` 1176.74 s |
| `python3 tools/run_timed_wse_machine.py --simulator <runner> --output <out> --suite smoke` | 8/8 PASS（431 / 431 / 432 / 631 / 438 / 433 / 1253 / 434 NoC cycles） |
| 输出比对 | 8 个用例的 `output.bin` 与 `events.jsonl` 与既有基线快照逐字节一致 |

未运行项见 [wse_node40/VALIDATION.md](wse_node40/VALIDATION.md)：allgather 套件、Verilog 后端、
仓库 API/example gate 与 nightly，以及 40 节点上的多线程加速比测量。
