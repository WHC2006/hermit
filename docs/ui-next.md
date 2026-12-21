# Hermit UI Next（OpenUI 壳预览）

独立路由 `/ui-next`：产品名为 **Hermit**。用 [open-intelligent-ui](https://github.com/thesysdev/open-intelligent-ui)
的 **OpenUI `AgentInterface` 壳**接 Hermit 真实 `cst-webui/1` API。  
**不**覆盖经典对话壳 `/`；也**不是** `#20` 那种官方页 iframe。

MIT 归因只写在仓库文档，不进界面大字：`ui-next/NOTICE`、`ui-next/LICENSE-MIT-openui.txt`（本页亦简述来源）。

## 试用

自 1.4.5 起，`hermit --web` 的默认 `/` 就是 UI Next；`/ui-next` 仍可用（同页）。经典中文壳已移除。

`ui-next.js` / `.css` **不编进二进制**（体积太大）；HTML 可嵌入，但 JS/CSS 必须从磁盘提供，否则白屏（DevTools 里 `/ui-next.js` 404）。**1.4.6** 起 `scripts/install_linux.sh` / `hermit-update` 会把它们装到 `<prefix>/bin/web/`（1.4.5 包里已有文件，但快路径安装脚本漏装）。

查找顺序：`--web-dev` / `WEB_ROOT` → 当前目录 `web/` → `<exe>/web/` → `<prefix>/share/hermit/web/`（`hermit` 在 `<prefix>/bin` 时）。

```bash
make hermit
./hermit --web --web-port 8787
# 浏览器 / WebView:
#   http://127.0.0.1:8787/          UI Next（默认）
#   http://127.0.0.1:8787/ui-next   同上
```

也可 `HERMIT_WEB_ROOT=./web` / `CST_WEB_ROOT=./web`。发版 tarball / `hermit-update --release` 会把 `web/ui-next.*` 装到二进制旁；本地临时验证可：

```bash
mkdir -p "$(dirname "$(command -v hermit)")/web"
cp web/ui-next.html web/ui-next.js web/ui-next.css "$(dirname "$(command -v hermit)")/web/"
```

DeepSeek 实机试用（本机已有 key 时）：

```bash
export DEEPSEEK_API_KEY="${DEEPSEEK_API_KEY:-$DEEPSEEK_KEY}"
CST_IDLE_RETRIES=0 ./hermit --web --web-port 8787 --workspace "$PWD" --new \
  --provider deepseek --model deepseek-flash --api-key "$DEEPSEEK_API_KEY" --yolo
# 打开 http://127.0.0.1:8787/ui-next
```

`CST_IDLE_RETRIES=0` 避免空闲再问一轮把回复拼两次。

开发改前端（可选，需 Node）：

```bash
cd ui-next && npm install && npm run build   # 产出 web/ui-next.*
# 或: npm run dev  （代理 /api → :8787）同时另开 hermit --web
```

## 已接 Hermit API

| API | 用途 |
|---|---|
| `GET /api/state` | 顶栏状态（provider/model/mode/busy/plan_mode/api_base/key_set/need_key） |
| `POST /api/config` | Plan / Build、模型、审批、显示思考、API 地址 |
| `POST /api/settings` | 工作模式（coding/general/math）等运行设置 |
| `GET /api/providers` / `POST /api/provider` | 提供商列表、切换、API key、API 地址覆盖 |
| `GET /api/models` | 模型列表与能力（按需 `refresh=1` 拉取） |
| `POST /api/turn` | 发消息（返回 `run_id`，用于过滤本轮 SSE） |
| `GET /api/events` | SSE → 正文走 AG-UI `TEXT_MESSAGE_*`；`think_delta` / `tool` / `tool_result` / `step` → 统一轨迹 store 与对话内过程链 |
| `GET /api/trajectory` | 只读轨迹投影：按轮次/步骤恢复与实时更新轨迹页及对话过程链 |
| `POST /api/cancel` | 中止（AbortSignal） |
| `GET /api/sessions` / `POST …/new` / `…/switch` | 线程列表与切换 |
| `GET /api/session` | 历史消息灌入 OpenUI storage |

## 视觉目标（Harness 布局 · Hermit 灰阶）

**布局/交互**对齐官方 `ui-layout/columns.ts` 与 `ui-conversation` / `ui-chat`（侧栏 280、中栏保底 400、正文 ≤880、composer ≤912）；右栏沿用同序收缩，但 Hermit 默认更窄（约 320px / ≤28% 视口，下限 260），避免官方「45% 视口」挤掉对话列。**配色黑白灰**（官方 brand-primary 近黑/近白，不抄绿）。

- **自有侧栏** `HermitSidebar`（280px：品牌 / 新会话 / 工作区搜索 / 会话列表 / 已连接）；隐藏 OpenUI 窄轨
- 三栏比例 + 对话|轨迹页签；右辅栏按 `computeColumns` 同序收缩（Hermit 偏好宽度见 `layout.ts`）
- Android APK：`/` → UI Next（与桌面一致）
- 交互终端：顶栏 / Ctrl+`` ` `` / 右栏「新建终端」→ `/api/pty*`
- 提供商与 API key：顶栏齿轮 / 模型 chip / 首次缺 key 自动弹出 / Ctrl+, → `SetupSheet`（提供商、API 地址、模型、key、审批、模式、Plan）
- 快捷键：Ctrl+P 命令面板、Ctrl+K/Ctrl+B 侧栏、Ctrl+J 右栏、Shift+Tab 审批、Ctrl+` 终端、F1 / ? 命令面板、Esc 关闭命令面板/设置（终端内 Esc 发给 shell）；Android 外接键盘同样生效（WebView 持有焦点）
- 过程链文案/收展：`已完成，用时`、分析/命令步骤默认收起可点开
- 文件编辑条、开始工具卡、底栏遥测
- Composer 居中浮卡 + 侧向 clearance

源码对照：`internal/dsh-source-palette.md`、`docs/dsh-layout-breakdown.md`。

## 对话内过程轨与轨迹页（P0）

- 先订阅 `/api/events` 并缓冲，再 `POST /api/turn`，按返回的 `run_id` 回放/过滤，首包 `think_delta`/`tool` 不再丢失
- `think_delta` / `tool` / `tool_result` / `step` → **一条**可展开过程链（`已完成，用时 Ns` / 运行中）；流式期间思考块保持展开
- 展开后可见思考与运行命令/工具卡；写文件类另出编辑条；正文只吃 `assistant_delta`
- 实现：`hermit/trace.ts` 统一轨迹响应式 store（rAF 批处理）、`hermit/timeline.ts` 从 store 派生、`hermit/llm.ts` 订阅回放、`HermitAssistantMessage`；OpenUI 原生 `ToolCallTimeline` 关闭
- 自管跟随滚动：`hermit/useStickyScroll.ts` 用 `ResizeObserver`/`MutationObserver` 监听真实滚动容器，距底 64px 内吸底；用户上滚/触摸上滑/按键上滚即暂停，暂停时显示「回到底部」按钮；对话与轨迹共用
- 顶栏「轨迹」页（`TraceView.tsx`）：固定时间概览（四泳道：输入/上下文、助手/思考、工具、独立后台任务轨道；序列模式条宽按耗时比例缩放、无耗时记录显示为窄条虚线；真实耗时模式压缩长空闲并标注刻度与空闲时长；悬停详情、拖选聚焦；鼠标悬停显示贯穿泳道的时间光标，真实耗时模式带时间标签；Ctrl/Cmd+滚轮与触屏双指捏合以光标/中点为锚点缩放比例尺，点击百分比按钮重置）、按轮次/步骤分组的可折叠记录表（搜索、类型筛选、虚拟分页）、侧边检查器（概览/输入/输出/思考/原始 JSON、复制、附件、耗时/TTFT/token/退出码）；刷新与会话切换从 `/api/trajectory` 恢复，实时事件按 `seq` 增量应用；窄屏检查器改为抽屉
- 对话内历史过程链从轨迹快照恢复（消息索引 `a-<i>` 关联）；没有 metrics 的旧会话正常展示记录，计时/用量留空
- 主题：`useThemeModePreference`（默认深色）→ OpenUI `theme.mode`

## 仍缺（预览边界）

- permission / ask_user 完整交互（现有简易审批条）
- `assistant_html` 富文本（现用 Markdown 渲染 delta 文本）
- 子代理嵌套轨迹、live-only 原始工具结果订阅、系统提示词/工具 Schema 变更对照（见计划边界）
- OpenUI Lang / GenUI 组件库（Hermit 编码回复不是 OpenUI Lang）
- 运行设置 / 权限 / 扩展 / 工作区 / 任务面板（目前以 SetupSheet 的模型服务与运行选项为主）

## 源码与产物

| 路径 | 说明 |
|---|---|
| `ui-next/` | React + Vite 源码 |
| `web/ui-next.html` `.js` `.css` | 编进二进制的静态产物 |
| `scripts/build_ui_next.sh` | 一键 npm build |
