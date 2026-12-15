# Open Intelligent UI 挂载（`/oui`）

把上游 [thesysdev/open-intelligent-ui](https://github.com/thesysdev/open-intelligent-ui)
**原样**挂进 Hermit WebUI，不替换默认对话壳（`/` 仍是 Hermit SPA）。

官方 live demo：<https://www.openui.com/demo/intelligent-ui>

## 试用路径

### A. 一眼看到原仓库 UI（默认，无需 Node）

```bash
make hermit
./hermit --web --web-port 8787
```

浏览器或 WebView 打开：

| URL | 内容 |
|---|---|
| <http://127.0.0.1:8787/oui> | 顶栏 + iframe 官方 live demo（原样） |
| <http://127.0.0.1:8787/demo/open-intelligent-ui> | 同上别名 |
| <http://127.0.0.1:8787/> | Hermit 自己的对话壳（未改） |

`--app` 原生窗口里地址栏不可见时，在壳内手动导航到 `/oui`，或先用浏览器打开。

### B. 本地上游原样侧车（含无 key 的 `/gallery`）

```bash
# 另开终端；会 clone 到 .cache/open-intelligent-ui 并 npm run dev
sh scripts/run_oui_demo.sh
```

然后：

| URL | 内容 |
|---|---|
| <http://127.0.0.1:3000/> | 上游聊天页（需 `THESYS_API_KEY` 或 `LLM_*`） |
| <http://127.0.0.1:3000/gallery> | 手写 OpenUI 程序，**不需要 API key** |
| <http://127.0.0.1:8787/oui?src=local> | Hermit 挂载页 iframe 本地侧车 |
| <http://127.0.0.1:8787/oui?src=gallery> | iframe 本地 `/gallery` |

可选环境变量：`OUI_DIR`、`OUI_REF`、`OUI_PORT`、`OUI_REPO_URL`。

## 与 Hermit API 的接线

**本板不接线。** `/oui` 只提供静态挂载页；iframe 里是上游 Next 应用（官方部署或本地侧车），
走上游自己的 `/api/chat` 等，**不**调用 Hermit 的 `cst-webui/1`（`/api/turn`、SSE 等）。

以后若要把 OpenUI 流接到 Hermit 引擎，另开任务，不要在本挂载页里混。

## 实现说明

- 资源：`web/oui.html`（编进二进制，与其它 `web/` 资源相同）
- 路由：`GET /oui`、`GET /demo/open-intelligent-ui`（及尾斜杠）→ `oui.html`，无需 token
- 侧车目录默认 `.cache/open-intelligent-ui`（已在 `.gitignore`），不污染主树
