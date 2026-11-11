# Hermit Desktop

桌面 GUI **不在本仓交付物中**。本仓只有 CLI / TUI 与 HTTP-SSE 引擎。

远程客户端按 [webui.md](webui.md) / [webui-schema.md](webui-schema.md) 的
`cst-webui/1` 契约实现（`hermit --web`）；需要在进程内嵌入引擎时，用
`libcstcore` + `cst_agent_hooks_t`（见 `include/cst_agent.h`）。

## 产品环境变量

`HERMIT_*` 优先，`CST_*` 仍接受（见 `hermit_getenv`）。配置目录 `~/.config/hermit`。
