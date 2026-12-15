# Hermit 文档索引

规范仓库：[WHC/Hermit](https://github.com/WHC2006/hermit)。从旧名迁移见根目录 [MIGRATION.md](../MIGRATION.md)。

二进制：`hermit`（兼容软链 `cst-agent`）。配置目录：`~/.config/hermit`（若无则回退 `~/.config/cst-agent`）。

| 文档 | 内容 |
|---|---|
| [env_openai.md](env_openai.md) | Provider、模型、API Key、环境变量（`HERMIT_*` / `CST_*`） |
| [parliament.md](parliament.md) | 多设备议会 |
| [workers.md](workers.md) | 后台任务、worker、job 完成报告 |
| [webui.md](webui.md) | 引擎 HTTP + SSE API（`cst-webui/1`） |
| [ui-next.md](ui-next.md) | OpenUI×Hermit 新壳预览（`/ui-next`） |
| [webui-schema.md](webui-schema.md) | SSE / state 字段摘要 |
| [plugins.md](plugins.md) | Skills、插件、MCP（可替换扩展；非 core 工具） |
| [forge.md](forge.md) | 端侧微应用锻造：spec → 真实签名 APK |
| [desktop.md](desktop.md) | 桌面端：`--app` 原生窗口、构建探测、安装到应用菜单 |
| [packaging.md](packaging.md) | 四个端各自的打包产线（AppImage / zip / tar.gz / APK） |
| [compat.md](compat.md) | 平台兼容与发版前检查清单 |
| [README-windows.md](README-windows.md) | Windows |
| [android.md](android.md) | Android / APK（归档 Qt 路径） |
| [archive/](archive/) | 历史设计笔记（非产品文档） |
