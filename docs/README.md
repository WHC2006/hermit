# Hermit 文档索引

规范仓库：[WHC/Hermit](https://git.whcself.xyz/WHC/Hermit)。从旧名迁移见根目录 [MIGRATION.md](../MIGRATION.md)。

二进制：`hermit`（兼容软链 `cst-agent`）。配置目录：`~/.config/hermit`（若无则回退 `~/.config/cst-agent`）。

| 文档 | 内容 |
|---|---|
| [env_openai.md](env_openai.md) | Provider、模型、API Key、环境变量（`HERMIT_*` / `CST_*`） |
| [parliament.md](parliament.md) | 多设备议会 |
| [workers.md](workers.md) | 后台任务、worker、job 完成报告 |
| [webui.md](webui.md) | 引擎 HTTP + SSE API（`cst-webui/1`） |
| [webui-schema.md](webui-schema.md) | SSE / state 字段摘要 |
| [plugins.md](plugins.md) | Skills、插件、MCP（可替换扩展；非 core 工具） |
| [desktop.md](desktop.md) | 归档桌面 GUI 指针 |
| [compat.md](compat.md) | 平台兼容 |
| [README-windows.md](README-windows.md) | Windows |
| [android.md](android.md) | Android / APK（归档 Qt 路径） |
| [archive/](archive/) | 历史设计笔记（非产品文档） |
| [../archive/](../archive/) | 冻结客户端（qt-app / desktop-tauri / web-spa） |
