# Hermit UI Next（OpenUI 壳预览）

独立路由 `/ui-next`：产品名为 **Hermit**。用 [open-intelligent-ui](https://github.com/thesysdev/open-intelligent-ui)
的 **OpenUI `AgentInterface` 壳**接 Hermit 真实 `cst-webui/1` API。  
**不**覆盖经典对话壳 `/`；也**不是** `#20` 那种官方页 iframe。

MIT 归因只写在仓库文档，不进界面大字：`ui-next/NOTICE`、`ui-next/LICENSE-MIT-openui.txt`（本页亦简述来源）。

## 试用

在**仓库根目录**启动（`ui-next.js` / `.css` 从磁盘的 `web/` 读取，不编进二进制）：

```bash
make hermit
./hermit --web --web-port 8787
# 浏览器 / WebView:
#   http://127.0.0.1:8787/ui-next
# 对照:
#   http://127.0.0.1:8787/          经典壳
#   http://127.0.0.1:8787/oui       iframe 挂载（若已合入 #20）
```

也可 `HERMIT_WEB_ROOT=./web` / `CST_WEB_ROOT=./web`，或把 `web/ui-next.*` 放在二进制旁的 `web/` 下。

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
| `GET /api/state` | 顶栏状态（provider/model/mode/busy/plan_mode） |
| `POST /api/config` `{plan_mode}` | Plan / Build 切换 |
| `POST /api/turn` | 发消息 |
| `GET /api/events` | SSE → AG-UI `TEXT_MESSAGE_*` 流 |
| `POST /api/cancel` | 中止（AbortSignal） |
| `GET /api/sessions` / `POST …/new` / `…/switch` | 线程列表与切换 |
| `GET /api/session` | 历史消息灌入 OpenUI storage |

## 仍缺（预览边界）

- 工具调用时间线、permission / ask_user 完整交互
- `assistant_html` 富文本（现用纯文本 delta）
- OpenUI Lang / GenUI 组件库（Hermit 编码回复不是 OpenUI Lang）
- 提供商/API key 弹窗（缺 key 时提示去经典壳 `/`）
- 与 Android `Engine` 桥的 native 路径

## 源码与产物

| 路径 | 说明 |
|---|---|
| `ui-next/` | React + Vite 源码 |
| `web/ui-next.html` `.js` `.css` | 编进二进制的静态产物 |
| `scripts/build_ui_next.sh` | 一键 npm build |
