# Hermit Desktop

原生桌面 GUI **不在本仓交付物中**。本仓交付 CLI / TUI、HTTP-SSE 引擎，以及一个
自带的浏览器前端（`web/`，`hermit --web` 直接打开）：

| 形态 | 入口 | 说明 |
|---|---|---|
| 终端 | `hermit` | TUI，全功能 |
| 浏览器 | `hermit --web` | 内建 SPA，miuix 设计令牌，无构建步骤 |
| 原生外壳 | 外部实现 | 按 `cst-webui/1` 或进程内 `libcstcore` + `cst_agent_hooks_t` |

远程客户端按 [webui.md](webui.md) / [webui-schema.md](webui-schema.md) 的
`cst-webui/1` 契约实现（`hermit --web`）；需要在进程内嵌入引擎时，用
`libcstcore` + `cst_agent_hooks_t`（见 `include/cst_agent.h`）。

## 产品环境变量

`HERMIT_*` 优先，`CST_*` 仍接受（见 `hermit_getenv`）。配置目录 `~/.config/hermit`。
