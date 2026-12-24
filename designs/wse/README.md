# WSE 通信模型

[WSE-Lite](wse-lite/README.md) 用九个自主取指的节点验证 `Subscribe`、`WriteNotify`、`Wait` 和 `WaitAny`。
[3×3 Mesh](wse-lite/model/mesh_3x3.py) 按 XY 路由转发，接收端在完整 Tile 写入 SRAM 后更新本地计数。见[接口设计](wse-lite/docs/notifications.md)和[负载验证](wse-lite/scripts/verify.py)。

[旧版备份](wse-lite-backup/README.md) 保留 5×8 Mesh、Calendar、PGAS、PTO 回放与原有工作负载。
两套模型独立运行。按[安装说明](../../docs/getting-started/installation.md)构建并安装本仓库的 CompilerDev 和 Runtime 后，从仓库根目录选择对应命令。

```bash
# 新版 3×3 Mesh 行为级 C++ 仿真
bash designs/wse/wse-lite/scripts/test.sh

# 旧版单核和整网
bash designs/wse/wse-lite-backup/test.sh --target core
bash designs/wse/wse-lite-backup/test.sh
```
