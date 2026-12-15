# OpenAI 兼容 API 环境变量

Hermit 使用 **OpenAI Chat Completions** 协议（`POST {base}/chat/completions`，SSE 流式），
可对接官方 OpenAI、DeepSeek、MiniMax，以及其它兼容网关。

## Provider 预设

`--provider NAME`（或 `CST_PROVIDER`，或 TUI 里的 `/provider`）一次性给出 base 和默认模型。
不传时沿用上次使用的 provider（记在配置目录的 `settings.json`）。

| provider | API Base | 默认模型 | Key 变量 |
|---|---|---|---|
| `minimax`（默认） | `https://api.minimax.cn/v1` | `MiniMax-M2.7` | `MINIMAX_API_KEY` |
| `deepseek` | `https://api.deepseek.com/v1` | `deepseek-flash`（另有 `deepseek-v4-pro`） | `DEEPSEEK_API_KEY` |
| `kimi` | `https://api.moonshot.ai/v1` | `kimi-k3`（另有 `kimi-k2.6`、`kimi-k2.7-code`） | `MOONSHOT_API_KEY` |
| `kimi-code` | `https://api.kimi.ai/coding/v1` | `k3`（另有 `k3-256k`、`kimi-for-coding`、`kimi-for-coding-highspeed`） | `KIMI_API_KEY` |
| `openai` | `https://api.openai.com/v1` | `gpt-4.1-mini` | `OPENAI_API_KEY` |
| `gemini`（别名 `google` / `google-ai` / `谷歌`） | `https://generativelanguage.googleapis.com`（**Gemini native** `streamGenerateContent`） | `gemini-3.6-flash`（另有 `gemini-flash-lite-latest`、`gemini-3.8-flash`、`gemini-3.1-pro-preview`） | `GEMINI_API_KEY`（亦认 `GOOGLE_API_KEY`，见下） |
| `gemini-openai` | `https://generativelanguage.googleapis.com/v1beta/openai`（Google **OpenAI 兼容**端点） | 同上 | 同上 |
| `teamorouter` | `https://api.teamorouter.com/v1` | 登录后自动取 `/models` 第一个（`/model` 可换） | `TEAMOROUTER_API_KEY` |
| `tokenhub`（别名 `tencent` / `tencentcloud`） | `https://tokenhub.tencentmaas.com/v1`（广州；新加坡可 `--api-base https://tokenhub-intl.tencentmaas.com/v1`） | `hy3`（保存 key / 切换 provider 时自动 `GET /v1/models`，只激活 `online`/`pre-offline` 对话模型；当前模型不在列表则回落到可用默认） | `TOKENHUB_API_KEY`（亦认 `HERMIT_TOKENHUB_API_KEY`） |

显式给出的 `--api-base` / `--model` / 下表中的环境变量优先于预设。

### Gemini

默认 `--provider gemini` 走 **Generative Language native**（`api_style = gemini-native`）：

```bash
export GEMINI_API_KEY=...            # AI Studio 的 key
hermit --provider gemini             # → gemini-3.6-flash（native）
hermit --provider google --model gemini-flash-lite-latest
# 仍要 OpenAI 兼容端点时：
hermit --provider gemini-openai
```

Native 请求发往
`POST {api_base}/v1beta/models/{model}:streamGenerateContent?alt=sse`
（`x-goog-api-key`），历史里的 OpenAI 形 `tool_calls_json` 在出口转成
`functionCall` / `functionResponse`，流式事件转回同一套 `on_delta` /
`on_native_tool` 回调；agent_loop 不用改。`thoughtSignature` 会经
`extra_content.google.thought_signature` 回放。

几处与 Gemini 相关的行为（两条线共用 key / effort 夹具）：

- **模型列表**（openai-compat）：`GET /v1beta/openai/models` 里的 id 自带 `models/` 前缀，读入时统一去掉；
  TTS、转写、`lyria`、`*-image`、`nano-banana`、`computer-use` 这些非对话模型会被过滤。
- **推理强度**：`--effort` 的 `none` / `low` / `medium` / `high` / `xhigh`；
  `max` 在 openai-compat 上会夹到 `high`；native 映射为
  `generationConfig.thinkingConfig.thinkingLevel`（`LOW`/`MEDIUM`/`HIGH`）。
  openai-compat 上较老模型拒 `xhigh` 时，agent 会降到 `high` 并记住上限。
- **工具调用**：两条线都会把签名留在 `tool_calls[].extra_content` 里回放。
- **图片**：native 用 `inlineData`；openai-compat 走 `image_url` data URL。
- **缓存**：native 读 `usageMetadata.cachedContentTokenCount`；openai-compat 读
  `usage.prompt_tokens_details.cached_tokens`。
- Key 变量按 §解析顺序 兜底：`HERMIT_GEMINI_API_KEY` → `GEMINI_API_KEY` →
  `CST_GEMINI_API_KEY`；都没设时还会读 `GOOGLE_API_KEY`（Google Cloud shell 常见），
  最后才是 `HERMIT_API_KEY` / `CST_API_KEY`。

## 解析顺序

| 项 | 优先级（高 → 低） |
|---|---|
| Key | `--api-key`（**只用于本次进程，不写盘**）→ 该 provider 已保存的 key → provider 的 Key 变量 → `CST_API_KEY` → TUI 弹出遮罩输入框（输入后保存） |
| Base（含 `/v1`，不带 `/chat/completions`） | `--api-base` → `CST_API_BASE` → `OPENAI_BASE_URL` → `OPENAI_API_BASE` → 预设 |
| Model | `--model` → `CST_MODEL` → `OPENAI_MODEL` → 该 provider 上次使用的模型 → 预设 |
| 推理强度 | `--effort` → `CST_EFFORT` → 上次使用 → `medium`（none / low / medium / high / max） |
| 线协议 | `CST_API_STYLE=chat|responses` → provider 的 `api` → 模型规则 `api` → `chat` |

## Chat Completions 与 Responses 两条线

默认走 `POST {base}/chat/completions`。较新的 OpenAI 推理模型（如 `gpt-6-*`）在该端点上
拒绝「function tools + reasoning_effort」：

```
http 400: Function tools with reasoning_effort are not supported for
gpt-6-luna in /v1/chat/completions. To use function tools, use /v1/responses
or set reasoning_effort to 'none'.
```

遇到这个 400 时 agent 会自动改发 `POST {base}/responses`（保留工具与推理强度），
并在本次会话里记住这个模型要走新协议；也可以直接指定：

```bash
hermit --provider openai --model gpt-6-luna          # 内置规则已标 api=responses
CST_API_STYLE=responses hermit --api-base https://your-gateway/v1
```

覆盖/追加提供商与模型规则时，优先写 `<config>/providers.toml`（内置表见
`src/providers.toml`，构建时嵌入二进制）：

```toml
[providers.local]
api_base = "http://127.0.0.1:8000/v1"
key_env = "LOCAL_KEY"
default_model = "qwen3-32b"
models = ["qwen3-32b"]
api_style = "openai-compat"   # openai-compat | anthropic-messages | gemini-native
                              # 三条线均可对话

[[models]]
match = "gpt-6"
api = "responses"             # OpenAI 线协议（chat|responses），与上面的 api_style 不同
```

内置 Anthropic Messages 预设（`api_style = anthropic-messages`）：

```bash
export ANTHROPIC_API_KEY=...
hermit --provider anthropic --model claude-sonnet-4
```

请求发往 `POST {api_base}/v1/messages`（`x-api-key` + `anthropic-version`），
历史里的 OpenAI 形 `tool_calls_json` 在出口转成 `tool_use` / `tool_result`，
流式事件转回同一套 `on_delta` / `on_native_tool` 回调；agent_loop 不用改。

内置 Gemini native 预设见上文「Gemini」；openai-compat 并列预设为 `gemini-openai`。

路径：Linux/macOS/Termux 为 `$XDG_CONFIG_HOME/hermit/providers.toml`（默认
`~/.config/hermit/providers.toml`），Windows 为 `%APPDATA%\hermit\providers.toml`。
同名字段覆盖内置；新 name 追加。旧的 `<config>/models.json` 仍会读入，但优先级低于
`providers.toml`。JSON 里同样可写 provider 级 `"api": "responses"`，或模型规则
`{"match": "gpt-6", "api": "responses"}`。

OpenAI chat 与 Responses 两条线的差异由运行时自动转换，提示词/工具定义不需要改：

- 消息 → `input[]` 条目（`message` / `function_call` / `function_call_output`），
  系统提示放入 `instructions`；工具结果用 `call_id` 回应。
- `tools[]` 拍平一层（`{"type":"function","name":...}`），`max_tokens` 变
  `max_output_tokens`，`reasoning_effort` 变 `reasoning.effort`。
- 流式事件解析 `response.output_text.delta`、`response.reasoning_summary_text.delta`、
  `response.function_call_arguments.*`、`response.completed`（含
  `input_tokens_details.cached_tokens` 与 `output_tokens_details.reasoning_tokens`）。
- 推理强度在两条线上是同一套枚举（`none|low|medium|high|xhigh|max`），`none` 原样发出；
  `gpt-6-*` 会明确拒绝旧的 `minimal`（"Unsupported value: 'minimal' ... Supported
  values are: 'none', 'low', 'medium', 'high', 'xhigh', and 'max'"）。

### 厂商签名的回传（Gemini 的 `thought_signature`）

Gemini 给每个 function call 签名，签名放在 `tool_calls[i].extra_content.google.thought_signature`。
回放历史时如果丢了它，下一轮直接 400：

```
Function call is missing a thought_signature in functionCall parts.
This is required for tools to work correctly.
```

这个blob 是厂商私有的，与协议无关：chat 线上它就是 `tool_calls[i].extra_content`，
responses 线上跟着 item 走。Hermit 在两条线上都按**原样 JSON 对象**保留并回传，
不做解析、不重组（`slot_t.extra` → `pcall_t.extra` → `tool_calls[i].extra_content`）。
这样 Gemini 的多轮工具调用才成立；没有签名时该字段不出现在请求里，其它厂商不受影响。

Kimi 的 K3 请求使用 `reasoning_effort`；K2.6/K2.7 使用 `thinking`，并在后续请求中回传 `reasoning_content`。默认发送 Kimi 1 小时隐式 prompt cache 提示，可用 `CST_KIMI_CACHE_TTL=5m|1h` 调整，或用 `CST_NO_CACHE_HINTS=1` 关闭。

**切换 provider 时 base 怎么变**（`cst_ps_apply_provider`）：

| 当前 base 怎么来的 | 切到 https 预设 | 切到 http 预设（本地服务） |
|---|---|---|
| 没显式给（用预设） | 用新预设的 base | 用新预设的 base |
| 显式 `--api-base https://…` | 保留你给的 URL | 保留你给的 URL |
| 显式 `--api-base http://…` | 保留 `http://`，换成新预设的 host/path | 用新预设的 base |

第三行是浏览器 demo 的形态：显式 http base 表示「经本地代理出网、由代理终结 TLS」，所以换
provider 只跟着换 host/path，scheme 留在 http。而切换到本身就在 http 上的服务（本地模型、
测试用的假 API）必须整条 base 都换过去——否则请求会继续打在上一个服务器上。

当 provider 为 Kimi 或 DeepSeek 时，`web_search` 和 `web_fetch` 使用对应的官方联网 Search/Fetch API；其它 provider 使用通用 URL 抓取。

### Exa 搜索（`/exa`）

配置了 Exa key 后，`web_search` **优先走 Exa**，与当前对话 provider 无关：Exa 返回的是页面正文
（默认给每页 3 句 highlights，`include_content=true` 时给最多 2400 字符正文），比 provider 的
搜索片段更适合引用。没有 Exa key 时行为不变，回落到 Kimi/DeepSeek 官方搜索；其它 provider 下
`web_search` 会明确报错并指出 `/exa` 与 `kimi` 两条修复路径。

```bash
/exa            # 状态：是否已配置（只报长度与来源，从不回显 key）
/exa set        # 交互式粘贴（不回显），先真打一次 API 验证，成功才写盘
/exa test       # 用已保存的 key 试搜索一次
/exa clear      # 删除 exa.api_key 行，其它 provider key 不受影响
```

key 与 provider key 同文件：`<config>/hermit/credentials` 里的 `exa.api_key=...`（0600）。
它不是 provider，所以切换 `/provider` 不会影响它。环境变量 `EXA_API_KEY`、
`HERMIT_EXA_API_KEY`、`CST_EXA_API_KEY` 可作为回落（优先级依次降低，saved key 最高）。

`kimi-code` 使用 Kimi Code 的 OpenAI-compatible API。它和按量计费的 `kimi` 开放平台使用不同的 Base URL 与 API Key，不能混用。

key 按 provider 保存在 credentials 文件（权限 0600），每行 `<provider>.api_key=...`；
TUI 里 `/key` 更换，命令行 `--ask-key` 输入（不回显）：
- Linux/macOS/Termux：`$XDG_CONFIG_HOME/hermit/credentials`（默认 `~/.config/hermit/`）
- Windows：`%APPDATA%\hermit\credentials`

旧版只有一行 `api_key=` 的文件仍可读：按其中的 `api_base` 归到对应 provider（没有 `api_base` 时视为 MiniMax）。

## 示例

### DeepSeek

```bash
hermit --provider deepseek                            # 首次会询问 key；默认 deepseek-flash
hermit --provider deepseek --model deepseek-v4-pro -e high   # 推理内容显示为 Thought
```

### Kimi

```bash
hermit --provider kimi                         # 默认 kimi-k3
hermit --provider kimi --model kimi-k2.6       # K2 thinking 模式
```

### Kimi Code

```bash
hermit --provider kimi-code                   # 默认 k3
hermit --provider kimi-code --model k3-256k
```

### OpenAI 官方

```bash
hermit --provider openai
```

### MiniMax（默认）

```bash
hermit --provider minimax
```

### 腾讯云 TokenHub

```bash
export TOKENHUB_API_KEY='...'          # 或 HERMIT_TOKENHUB_API_KEY
hermit --provider tokenhub             # 别名: tencent / tencentcloud
# 切换或 /key 保存后会自动 GET /v1/models，只激活 online 对话模型，
# 并把当前模型校正到可用列表（默认偏好 hy3）
hermit --provider tokenhub --model hy4-preview
# 新加坡站点：
hermit --provider tokenhub \
  --api-base https://tokenhub-intl.tencentmaas.com/v1
```

### 任意兼容网关

```bash
export OPENAI_API_KEY='...'
export OPENAI_BASE_URL='https://your-gateway.example/v1'
export OPENAI_MODEL='your-model'
./hermit --headless --prompt 'ping' --workspace .
```

网关不支持 `stream_options.include_usage` 时设 `CST_NO_STREAM_USAGE=1`。

## 其它环境变量

| 变量 | 说明 |
|---|---|
| `CST_PROTOCOL` | 工具调用协议：`native-eos`（默认）/ `native-inc` / `ctl` / `ctl-heredoc` / `xml` |
| `CST_MAX_STEPS` | 每个用户回合最多调用模型几次（默认 100） |
| `CST_TOOL_OUT_CAP` | 单个工具输出发给模型的字节上限（默认 16384） |
| `CST_CTX_WINDOW` | 发给模型的最近非 system 消息条数（默认 80） |
| `CST_SHELL_TIMEOUT` | `run_shell` 超时秒数（默认不限，Ctrl+C / 停止按钮仍可随时中断） |
| `CST_METRICS=0` / `CST_METRICS_PATH` | 关闭 / 指定计时埋点 JSONL |
| `CST_RECORD_SSE` / `CST_REPLAY_SSE` | 录制 / 回放原始 SSE 流目录；`CST_REPLAY_CHUNK` 控制回放分块字节数 |
| `CST_MODELS` | `/model` 可选列表，`:` 或 `,` 分隔 |
| `CST_AUTO_APPROVE=1` | 自动允许 shell/写文件（= `--approval yolo`；headless 默认开启） |
| `CST_APPROVAL` | 审批模式 `ask` / `auto`（默认）/ `yolo` |
| `CST_SANDBOX=off` | 关闭 run_shell 沙箱（Landlock / seccomp / macOS sandbox），`auto` 回落到只读白名单；`landlock` / `seccomp` 只允许该种 |
| `CST_SHELL` | shell 解释器路径（覆盖 lazybox/`sh`） |
| `CST_EXE_DIR` | 可执行文件目录（Termux 旁路 lazybox/busybox 时有用） |
| `CST_CONFIG_DIR` | 配置目录（默认 `~/.config/hermit` / `%APPDATA%\hermit`）；放 U 盘随身用或测试隔离时指定 |

网络：连接超时 30 秒；300 秒内无数据视为超时；429 / 5xx / 连接错误在尚未收到任何内容时自动重试 3 次（1s、2s、4s 退避）。

## CLI 对照

```text
--provider NAME  ← CST_PROVIDER
--api-base URL   ← CST_API_BASE / OPENAI_BASE_URL
--api-key KEY    ← 已保存的 key / <provider key 变量> / CST_API_KEY
--model NAME     ← CST_MODEL / OPENAI_MODEL
--effort LEVEL   ← CST_EFFORT
--protocol P     ← CST_PROTOCOL
--max-steps N    ← CST_MAX_STEPS
```
