# WSE 通信模型

WSE-Lite 提供两个独立版本，均在 5×8 Mesh 上运行行为级 C++ 仿真。
根据负载的描述方式选择版本。

| 版本 | 运行时输入 | 典型用例 |
| --- | --- | --- |
| [wse-lite-pgas](wse-lite-pgas/README.md) | PyPTO DMA 记录或每个 PE 的静态 PTO 和通信指令流 | 单 Core 回放、跨核 GET / PUT、TP40 矩阵乘和树形 AllReduce |
| [wse-lite-calendar](wse-lite-calendar/README.md) | 每个用例的 `workload.tsv` 和 `calreg.tsv` | FFN AllGather、分块 AllReduce、Broadcast |

两个版本分别维护模型、Driver、负载和测试，使用本仓库编译器，构建产物和泳道图保存在各自的 `build/` 下。
按项目说明构建一次编译器和 Runtime 后，在仓库根目录运行对应的脚本即可构建并测试。

```bash
bash designs/wse/wse-lite-pgas/test.sh
bash designs/wse/wse-lite-calendar/test.sh
```

原 `designs/wse/wse-lite/` 已移至 `designs/wse/wse-lite-calendar/`。原有 TSV 输入可继续使用。
