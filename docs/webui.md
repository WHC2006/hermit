# 引擎 HTTP + SSE API（`cst-webui/1`）

`hermit --web`（兼容 `cst-agent --web`）在同一进程上暴露 **远程客户端契约**：
任意 HTTP 客户端可订阅 SSE、发起 turn、回答审批。事件与嵌入式
`cst_agent_hooks_t` 一一对应——TUI 与 `--web` 共用引擎，不另开私有通道。

字段级摘要见 [webui-schema.md](webui-schema.md)。设备间 peer 套接字见
[parliament.md](parliament.md)（与本 API 无关）。

默认前端是 **UI Next**（`/` / `/ui-next`，OpenUI 壳）。经典中文 SPA 已移除。
UI Next 的大体积 `ui-next.js`/`.css`（由 `install_linux.sh` / `hermit-update` /
bootstrap 装到 `<prefix>/bin/web/`）从磁盘 `web/`（或安装后的 `<exe>/web`、
`share/hermit/web`）提供；Android 另有 `hermit-native-bridge.js`。
`--web-dev DIR` 用来在读磁盘的静态目录里调试前端。

## 快速开始

```bash
# 默认只监听 127.0.0.1:8787（UI Next + /api/*）
hermit --web

# 指定端口；0 = 让系统分配（启动日志里会打印实际 URL）
hermit --web --web-port 8787

# 让手机/另一台机器访问（必须给 token，否则拒绝启动在非 loopback 上）
hermit --web --web-host 0.0.0.0 --web-token 我自己定的口令

# 开发：读磁盘上的静态目录（改 web/ 后不用重编）
hermit --web --web-dev ./web

# 启动后自动打开浏览器
hermit --web --web-open

# 原生窗口（不是浏览器标签）：Linux WebKitGTK 2，Windows WebView2
hermit --app

# 启动即跑一轮（不点页面也能用）
hermit --web -p "看看这个仓库有什么问题"
```

`--app` 是同一套服务（`cst-webui/1`）套在自己的窗口里，监听 127.0.0.1 的随机
端口，页面看不出区别；关窗即退出。见 [desktop.md](desktop.md)。

`--web` **没有 API key 也会启动**：页面是唯一能输入 key 的地方（Android 壳、
手机浏览器都没有控制台），所以缺 key 只打印一行提示，然后由页面右上角的
「提供商与 API key」弹窗填。此时 `/api/turn` 回 400 `{need_key:true}`，
前端据此打开该弹窗；`--headless` 仍然直接失败退出（没人能回答它）。

启动日志：

```
webui: http://127.0.0.1:8787/
webui: http://127.0.0.1:8787/#token=3f9a…        ← 需要 token 时 URL 自带
webui: token 3f9a…  (the URL above carries it)
```

需要 token 时（`--web-token`，或 `--web-host` 绑了非 loopback 地址自动生成），
启动日志里那条 URL 已经带上 `#token=…`，直接打开即可：`#` 之后不会发给服务器，
页面读到后存进 `localStorage` 再以 `Authorization: Bearer` 发请求。`--app`
窗口用的是同一个 URL，所以窗口里也不会出现「页面能打开、每个 /api 都 401」。
同一台机器的其它浏览器手工访问时，把 `#token=…` 贴到地址栏即可。

环境变量：`CST_WEB_PORT`、`CST_WEB_HOST`、`CST_WEB_TOKEN`、`CST_WEB_ROOT`。

退出：终端里 Ctrl+C，或 `POST /api/quit`。

## 安全模型

| 场景 | 行为 |
|---|---|
| 默认 `127.0.0.1` | 不需要 token；`Host` 必须是 loopback（防 DNS rebinding）；带 `Origin` 的请求必须来自本页面自己（`http://<Host>`），否则 401 —— 防止任意网页跨站 POST 驱动 agent |
| 静态资源 | 页面本身与 `app.js`/`style.css` 不需要 token；`/api/attach/<rel>` 图片仍要（页面会把 token 写进 `SameSite=Strict` cookie） |
| 请求解析 | 鉴权与大小检查在读请求体**之前**完成；`Content-Length` 必须是纯数字且只有一个值；请求头整体 15 s 内收完 |
| `--web-host 0.0.0.0` | 没给 `--web-token` 时自动生成随机 token 并打印；所有 `/api/*` 都要 token |
| token 传递 | `Authorization: Bearer <t>`、`Cookie: cst_token=<t>` 或 `?token=<t>`（`EventSource` 不能设 header，所以查询参数是必需的一条路） |
| 资源 | 只有白名单路由；路径里的 `..`/编码 NUL 一律 400；静态资源来自二进制内嵌（或 `--web-dev DIR`） |
| 输出渲染 | 模型与工具输出都当不可信内容：Markdown 由服务端渲染，并经过标签/属性白名单（`javascript:` 链接、站外图片、`<script>` 全部丢弃） |
| 请求体 | 默认 1 MiB，图片上传 32 MiB；超限 413 |

**不要**把 WebUI 直接暴露到公网：没有 TLS，token 会以明文出现在网络里。需要远程访问时
放在反向代理（https）后面，并确认 `X-Accel-Buffering: no` 之类的缓冲设置不会掐断 SSE。

## 引擎 API（协议 `cst-webui/1`）

所有响应都是 JSON（`Content-Type: application/json`）。`GET /api/state` 的
`protocol` 字段给出版本号；`capabilities` 数组列出本进程会发出的 SSE `type`。
客户端应当先看它们再决定支持哪些端点/事件。

### 事件流

```
GET /api/events?since=<seq>      →  text/event-stream (chunked)
```

* 每条事件都有 `id: <seq>`（单调递增）与 `data: {"type":…,"seq":…, …}`。
* 一轮运行期间的事件（`turn_begin`/`think_delta`/`assistant_delta`/`tool`/`tool_result`/`step`/`turn_end`/`error`）还带轨迹锚点 `run_id`（本进程接受的主轮次序号，`POST /api/turn` 与 `POST /api/retry` 的响应也返回同一个值）、`turn`、`step` 与 `ts`（毫秒时间戳）；客户端据此把实时事件归入对应轮次/步骤，并过滤上一轮的残留事件。
* 断线重连带上 `since=<最后收到的 seq>`（浏览器用 `Last-Event-ID` 也行）。服务端保留
  最近 2000 条；比当前 seq 还大（服务端重启过）就当作新连接。
* **落后到环外**（`since` 比可用的最老一条还旧）：服务端不静默跳过头，而是先发一条
  `resync` 事件，再从最老一条继续。客户端收到它应当重新拉一次 `/api/session`——丢掉的
  那几百条事件无法逐条补，只有快照能把转录补齐。
* 新连接（不带 `since`）只收之后的事件；但若有尚未回答的 `permission`/`ask_user`，
  会从那条事件开始补发，刷新页面不会丢掉正在等的问题（快照里的 `pending` 也带着它，
  见 `/api/session`）。
* 页面自己是这样接的：**先订阅、再取快照**。取快照期间送到的事件先缓冲，快照落地后只
  回放 `seq` 大于快照 `seq` 的那几条——所以"半路刷新"看到的是完整的一轮（问题 + 已经
  流出来的回答），而不是从回答中间开始。
* 心跳是 SSE 注释 `: ping`（每秒一次，客户端忽略）。
* `state` 事件在状态变化时整份重发，客户端可以直接替换本地状态。

事件类型：

| type | 字段 | 说明 |
|---|---|---|
| `state` | 见下表 | 会话/模型/审批/todo/用量快照 |
| `status` | `message` | 引擎自己的一句话状态（"calling model (step 2)…"） |
| `assistant_html` | `text` | **已渲染且已消毒的 HTML 片段**，按顺序追加 |
| `assistant_delta` | `text` | 原始文本增量（逐字节真相，做复制/导出时用） |
| `think_delta` | `text` | 推理过程增量（Thought） |
| `tool` | `id`,`name`,`args`,`phase`,`detail` | `phase` = `open`/`ready`/`run`/`progress`/`done`；`progress` 是子代理的最近几步（`detail` 形如 `explore · grep foo · read_file x`），可以出现多次 |
| `tool_result` | `id`,`name`,`out`,`exit`,`bytes`,`truncated`,`duration_ms` | 完整输出被截到 32 KiB，`truncated=true`；`duration_ms` 在未知时为 `null` |
| `step` | `started_at`,`ended_at`,`duration_ms`,`ttft_ms`,`model`,`protocol`,`ok`,`finish_reason`,`usage{prompt,completion,cached,cache_miss,reasoning,cost?}`,`error?` | 每次模型请求结束时发出；`ttft_ms` 未知时为 `null`，不伪造耗时 |
| `todo` | `text` | `todo_write` 替换后的清单（一行一项） |
| `permission` | `id`,`tool`,`detail`,`preview`,`sandbox`,`timeout` | 需要回答（见下）；`timeout` 秒后按拒绝处理 |
| `permission_done` | `id`,`answer` | 问题已结束（超时/取消也会发） |
| `ask_user` | `id`,`question`,`options[]` | 需要回答 |
| `session` | `id` | 切换/新建了会话，客户端应重新拉 `/api/session` |
| `resync` | `reason` | `lag`：客户端的游标落到了事件环外，必须重新拉 `/api/session`；没有 `seq`/`id` |
| `turn_begin` | `text` | 一轮开始（用户提示原文）；对应 `on_turn_begin` |
| `turn_end` | `rc`,`error` | 本轮结束（`rc=0` 正常，非 0 见 `error`）；对应 `on_turn_end` |
| `error` | `kind`,`message` | 结构化错误（`turn` / `cancel` / …）；对应 `on_error`，常在 `turn_end` 之前 |
| `pty_out` | `id`,`data` | 交互终端输出：`data` 是 **base64**（VT 字节，含 ANSI） |
| `pty_exit` | `id`,`exit_code` | PTY 子进程已退出；客户端应停写该 `id` |
| `pty_attach` | `id`,`offset` | 交互终端重连/回放后的新偏移（字节） |
| `job_queued` / `job_started` / `job_output` / `job_finished` | `job_id`,… | 后台任务生命周期与增量输出（`job_output` 带 `offset`,`data` base64） |

`state` 字段：`protocol` `capabilities[]` `workspace` `session` `provider` `model` `effort` `approval`
(`ask|auto|yolo`) `plan_mode` `protocol_tools` `status_busy` `todo`
`context_tokens` `undo_available` `pending_images[]` `usage{requests,prompt_tokens,
completion_tokens,cached_tokens,cache_miss_tokens,cost,priced,currency}`
`turn_usage{…}`（上一轮，字段同 `usage`）`api_base` `key_set` `need_key` `key_from`
（`saved` / 环境变量名 / `session` / 空，**从不含 key 本身**）
`model_info{label,context,vision,reasoning,source,price?}` `effort_applies`
`sees_images`（1 / 0 / -1 未知）`max_steps` `tool_profile` `perm_timeout`
`show_thinking`（思考过程默认展开，存在 `settings.json`，和 TUI 的 `/thinking` 是同一个开关）。
`cached_tokens` / `cache_miss_tokens` 来自上游的 prompt cache 统计，前端用它算命中率。

另外两个字段给"关于"面板用：`version` 是**编译进引擎的** `CST_VERSION`
（`include/cst_version.h`，不是前端写死的），`platform` 是
`linux` / `win` / `macos` / `android` / `termux` 之一。前端拿它们显示版本，
也拿 `version` 和 `/api/update` 的 `current` 对账。

`think_delta` / `assistant_delta` 的 `text` 总是完整的 UTF-8：上游在多字节字符中间
断开时，残缺的尾巴留到下一块再发。

### 请求

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/state` | 上面那份快照 |
| GET | `/api/trajectory?session=<id>` | 只读纯投影：`{version,session,seq,busy,requests[],turns[{turn,started_at?,ended_at?,duration_ms?,ok?,records[]}],jobs[]}`。不带 `session` 或为当前会话时投影实时会话（`seq` 与 `/api/events` 对齐，`busy` 反映运行状态，可据此只应用快照之后的事件）；历史会话从存储文件与 `.agent/metrics/<id>.jsonl` 重建。记录类型为 `user`/`assistant`/`reasoning`/`tool`/`context`/`compacted`/`error`/`note`，`tool` 按 `tool_call_id` 配对参数、输出、`exit` 与计时；缺少 metrics 时耗时/用量/token 字段为 `null`。`jobs[]` 合并 `history` 与仍在运行的槽位，带 `id,kind,status,resource?,summary?,started_at?,ended_at?,duration_ms?,running_ms?,output_bytes?,background?,cancel_source?,exit_code?`；未知会话 404 |
| GET | `/api/tools` | 所有内置与动态注册工具：权限类、来源/owner、active/availability 与完整 JSON Schema 参数；轨迹检查器的 Schema 页使用 |
| GET | `/api/jobs/output?job_id=…&offset=0&limit=65536` | 分页读取持久化的后台输出切片：`{job_id,offset,bytes,total,data(base64),encoding,next_offset,done}`；运行中与历史作业都可用，未知作业 404 |
| GET | `/api/session?from=N` | 一份可续接的快照：`{session,seq,busy,live?,pending?,messages:[…]}`。`messages` 与转录 `.agent/sessions/<id>/session.jsonl` 的行同形（另加的字段见下）；`session` 是这份快照属于哪个会话，`seq` 是它对应的事件号（客户端从 `seq+1` 接着收事件，就不会缺也不会重复），`busy` 表示有一轮在跑 |
| GET | `/api/sessions` | `{current, sessions:[{id,title,messages,mtime}]}` |
| POST | `/api/sessions/new` | `{}` → `{id}` |
| POST | `/api/sessions/switch` | `{"id":"…"}` |
| POST | `/api/sessions/rename` | `{"id":"…"?,"title":"…"}`（不带 `id` = 当前会话）；标题按字符截到 120 字节，空串 = 恢复默认（第一句提问）；没这个会话 → 404 |
| POST | `/api/sessions/delete` | `{"id":"…"}` → `{ok,current}`；删的是当前会话时先开一个新会话（并发 `session` 事件）；没这个会话 → 404 |
| POST | `/api/retry` | `{}` = 重新生成最后一轮；`{"text":"…"}` = 把最后一句提问换成新文字再跑（编辑重发）。先把最后一轮从会话里退掉，再开新一轮 → 202 `{ok,text}`；没有可重来的轮次 / 轮次在跑 → 409；空串或非字符串 → 400 |
| GET | `/api/export` | 当前会话的 Markdown（`text/markdown`，与 TUI `/export` 同一格式） |
| GET | `/api/diff[?path=p]` | 工作区的真实 diff：`{git,path,files:[{status,path}],diff,truncated}`。`files` 来自 `git status --short`（含未跟踪），`diff` 是 `git diff`（未暂存部分，限 512 KiB）；不是 git 仓库 / 没装 git → `git:false`；10 s 超时 |
| GET | `/api/settings` | 运行设置：`protocol`,`protocols[]`,`max_steps`,`tool_profile`,`profiles[]`,`confirm{shell,write,net}`,`approval`,`tools[{name,perm,on,desc,…}]`,`sandbox{kind,active,labels?}` |
| POST | `/api/settings` | `{protocol?,max_steps?,tool_profile?,tools?:{名字:bool},confirm?:{shell?,write?,net?}}`；整体校验后才生效（任何一项不对 → 400，什么都不改），成功后发 `state` |
| GET | `/api/permissions` | 已保存的"总是允许"规则：`{text,tools[],shell_prefixes[]}`（来自 `<workspace>/.agent/permissions.json`） |
| DELETE | `/api/permissions` | 清空这些规则 |
| POST | `/api/init` | `{}` → 202 `{ok,text}`：开一轮，让 agent 分析仓库写 `AGENTS.md`（与 TUI `/init` 同一段提示词） |
| POST | `/api/skill` | `{"name":"…","task":"…"?}` → 202 `{ok,text}`：把 skill 正文内联进这条消息再开一轮（同 TUI `/skill`）；没有这个 skill → 404；缺 `name` / 超过 63 字节 / `task` 不是字符串 → 400 |
| GET | `/api/extensions` | `{enabled,trusted,report,task_tool,mcp:[{name,source,command,state,tools,error}],plugins:[{name,version,source,desc,tools,hooks,mcp,skills,errors:[],hook_error}],skills:[{name,source,desc}],roles:[{name,source,desc,model,read_only}],runs:[{file,role,desc,status,steps,tools,ms}]}`；`state` = `starting/ready/failed/exited/off`，`runs` 是当前会话的子代理运行 |
| POST | `/api/extensions/reload` | 停掉 MCP 服务器和插件，重新读取它们和 skills → `{ok,trusted,report}` |
| POST | `/api/extensions/trust` | `{"on":true\|false}`：信任（或取消）当前工作区——决定它的 `.agent/plugins`、`.agent/mcp.json` 是否加载；写进 `settings.json` 后重新加载，回复同上 |
| POST | `/api/workspace` | `{"path":"/abs/dir"}` —— 换工作目录（权限规则/埋点/AGENTS.md 跟着换，扩展按新目录重新加载），并**在新目录里开一个新会话**（会话是按目录存的）；返回 `{id}`，坏路径 → 400 |
| GET | `/api/task` | 运行快照（与 `task_state` 工具同一份 JSON）：`{revision,sequence,goal,status,cancel_source,summary,read_only,delegation,paused,evidence_count,failed_tools,jobs:[{job_id,kind,status,resource,output,summary,duration_ms}],completions[],events[]}` |
| POST | `/api/task` | 运行控制：`{read_only?,paused?,delegation?}` 立即生效并作废过期动作；带 `message` 时忙 = 插话（`cst_agent_steer`）、闲 = 开一轮；全无 → 400 |
| POST | `/api/jobs/cancel` | `{"job_id":"…","force"?}` → 202；`force` 缺省为 0，受保护的外部作业只会被标成 `running_protected`；没有这个作业 → 404。后台作业不再占用工作区锁，运行期间仍可继续对话和调度其他作业 |
| GET | `/api/pty` | `{count,sessions:[{id,shell,cols,rows,alive,total_bytes,…}]}`：当前打开的交互 PTY（jobs 面板不是终端） |
| POST | `/api/pty/open` | `{"cols"?, "rows"?, "cwd"?}` → `{id,shell,interpreter,embedded,cols,rows,cwd}`。Hermit 管 PTY master（Linux/`posix_openpt`、Android `/dev/ptmx`、Windows **ConPTY**）；slave 上 **spawn** `lazybox sh`（嵌入构建直接起进程内 lazybox，或 `CST_PTY_SHELL` / 回退 `os_resolve_shell`），保留 VT 输出环供重连回放。默认 `cwd` = 当前工作区 |
| POST | `/api/pty/input` | `{"id":"…","data":"…"}` 或 `{"id":"…","b64":"…"}` → 写入 master |
| POST | `/api/pty/resize` | `{"id":"…","cols":N,"rows":M}` |
| POST | `/api/pty/close` | `{"id":"…"}` → 结束会话（HUP/杀子进程） |
| POST | `/api/pty/attach` | `{"id":"…","offset"?}` → 回放缓冲与元数据：`{id,shell,interpreter,embedded,cwd,cols,rows,alive,exited,exit_code,replay(base64),replay_offset,offset,reset,total_bytes}`；`offset` 是客户端已收到的字节数，落后过多时 `reset=true` 并给全量快照；没有这个 PTY → 404 |
| POST | `/api/worktree` | `{"worktree":"…","integrate"?:true}`：隔离编辑 worker 的增量——不带 `integrate` 是预览（diff 文本），带上是三方合并进工作区（不动用户的 git index）；只读模式 / 有作业在跑 / 不属于本工作区 → 409 |
| GET | `/api/workers/config` | `<workspace>/.agent/workers.json` 的内容（没有则给默认值）：`{orchestrate,max_steps,max_tasks,max_requests,profiles,roles}` |
| POST | `/api/workers/config` | 整份 JSON 写回；校验失败 → 400 带原因（预算必须是 1..10000 的整数、profile 必须指向已注册的 provider 等），成功后立刻对下次委派生效 |
| POST | `/api/workers/cancel` | `{"worker_id":"sub-3"}` → 202 请求取消；这个运行不存在 → 404 |
| POST | `/api/turn` | `{"text":"…"}` → 202 `{ok:true}`；已有轮次在跑时 **409**；缺 key / 模型时 **400** `{error,need_key\|need_model}` |
| POST | `/api/cancel` | `{}` —— 取消当前轮（不会杀进程）；挂起的权限问题按拒绝、提问按忽略处理 |
| POST | `/api/permission` | `{"id":N,"answer":0\|1\|2\|3}` → deny / once / always-tool / always-prefix |
| POST | `/api/ask_user` | `{"id":N,"text":"…"}` 或 `{"id":N,"dismiss":true}` |
| POST | `/api/config` | `{model?,effort?,approval?,plan_mode?,show_thinking?,api_base?}`；先整体校验再生效，model/effort/approval（`yolo` 除外）写进 `settings.json`；`api_base` 写进 `settings.json` 的 `api_bases[provider]`（空字符串清除覆盖，回到预设地址；必须 `http(s)://` 且有 host）；有写入在进行时回 409；当前模型不吃 effort 时回 `warning`；带 `provider` → 400（改用 `/api/provider`） |
| GET | `/api/providers` | `{current, providers:[{name,api_base,default_api_base,api_base_custom,model,has_key,key_from,key_env,source,current}]}`；`api_base` 是生效地址（保存的覆盖优先），`default_api_base` 是预设地址 |
| GET | `/api/models[?refresh=1]` | 当前提供商的模型：`{provider,current,api_base,key_set,api_count,models:[{id,api,label,context,vision,reasoning,source,price?}]}`；先用缓存，过期/缺失/`refresh=1` 时向 `/v1/models` 拉；key 被拒 → 401（仍带内置模型和 `auth:true`），其它失败放在 `api_error` |
| POST | `/api/provider` | `{"name":"…","key":"…"?,"api_base":"…"?}`：切换提供商。给了 `api_base` 就先写进 `api_bases[name]` 并按其校验 key（切换失败会回滚，不留半生效的地址）；缺 key → 400 `{need_key:true}`；key 被拒 → 401；没这个提供商 → 404；成功 → `{ok,provider,model,api_base,warning?}`，key 验证后存进 `credentials`（0600） |
| POST | `/api/key` | `{"key":"…"}`：换当前提供商的 key，验证与回复同上 |
| POST | `/api/undo` | 回滚最近一轮的文件改动，回 200 + 报告文本 |
| POST | `/api/compact` | 手动压缩上下文 |
| POST | `/api/attach?name=x.png` | 请求体是图片原始字节（≤32 MiB），进入"待发送"列表 |
| DELETE | `/api/attach` | 清空待发送图片 |
| GET | `/api/attach/<rel>` | 读回已存进会话的图片（`rel` 由消息的 `attach[].rel` 给出） |
| POST | `/api/quit` | 关闭进程 |
| GET | `/api/forge` | 锻造面板的列表：`{shell,ready,root,apps:[{sha256,id,label,versionCode,bytes}]}`。`shell` 是外壳模板路径，`ready:false` 时页面提示先构建模板 |
| POST | `/api/forge` | 请求体就是 spec 本身（与 `hermit --forge --spec` 读的同一份 JSON，不套 wrapper）→ `{ok,apk,package,label,versionCode,bytes,sha256,cached}` |
| GET | `/api/forge/apk?sha256=<64hex>[&install=1]` | 不给 `install` 就是 APK 字节本身；给了则安装：`{ok,installer:"system"\|"adb",error?}`。`system` 表示只把文件交给了系统安装器、还等用户确认，`adb` 表示已经装完 |
| DELETE | `/api/forge?sha256=<64hex>` | 从 store 删掉一个锻造产物（`out/<sha>` 与其 drv 记录）。被 gc root 钉住 → 404 `{error:"this app is pinned by a gc root"}`；hex 不合法 → 400；不存在 → 404 |
| GET | `/api/update[?refresh=1]` | 有没有更新的发布：`{current,latest,page,url,newer,cached,platform,error?}`。`current` 是编译进引擎的版本，`latest` 是发布 API 的 `tag_name`（`v1.2.1` 这种），`newer` 是两者的点分整数比较结果。**不下载、不替换二进制**——见下。结果缓存 1 分钟（`cached:true`），`refresh=1` 强制重查；检查失败时 `error` 有原因且 `latest` 为空，**不会**报成"已是最新" |

`/api/update` 只回答"有没有新版"，不负责安装。换掉正在运行的二进制是唯一
能把一次安装搞坏的操作，"引擎说 1.3.0 出来了、给你发布页"和"谁来换文件"必须
分开：桌面上是 `hermit-update`（或包管理器），手机上是新的 APK 安装包。这也是
`src/update.c` 里没有下载代码的原因——写了一半、验证了一半的下载比直接告诉
用户去哪儿拿更糟。

发布 API 默认是 `https://api.github.com/repos/WHC2006/hermit/releases/latest`。
自建镜像不用改源码：`HERMIT_REPO` 换 `owner/name`；指到 Gitea/Forgejo 时再设
`HERMIT_GITEA`，路径自动变成 `/api/v1/repos/...`（`CST_` 前缀同样认）。

未命中路由 → `404 {"error":"not found"}`；需要 token 而没给 → `401`。
轮次运行中（或另一个修改正在进行）时，`sessions/new`、`sessions/switch`、`sessions/delete`、
`workspace`、`undo`、`compact`、`attach`（上传/清空）、`provider`、`key`、`retry`、`diff`、
`POST /api/settings`、`DELETE /api/permissions`、`init`、`skill`、`extensions/reload`、
`extensions/trust`、`workers/config`、`worktree` 以及改 `model/effort` 的 `config` 一律 **409**；
`approval`/`plan_mode`/`show_thinking` 可以中途改，`sessions/rename`、`export`、
`GET /api/extensions`、`GET /api/task`、`POST /api/task`（插话 / 三只开关）与
`POST /api/workers/cancel` 在轮次进行中也能用。

`/api/session` 的每条消息在会话文件的字段之外还带：
| 字段 | 出现在 | 说明 |
|---|---|---|
| `html` | assistant | 已消毒的 Markdown 渲染结果（文本协议时只渲染说明文字，不含调用帧） |
| `text` | 文本协议的 assistant | 去掉调用帧后的说明文字（`content` 仍是原文） |
| `calls` | 带工具调用的 assistant | `[{id,name,args}]`：原生协议来自 `tool_calls`，文本协议从 `content` 解析 |
| `tool_result` | 工具结果 | `true`；原生协议 role 是 `tool`，文本协议 role 是 `user`（凭 `tool_call_id` 区分） |
| `out`,`exit`,`truncated` | 工具结果 | 去掉 `[tool …]` / `result … end` 外框后的输出（截到 32 KiB，按字符边界）与退出码 |
| `note` | 引擎插入的提示 | `true`；如中途切换计划模式时的 `[cst] …` 说明，不是用户说的话 |

快照本身还有两个"半路"字段：

* `live` 只在有一轮在跑时出现：`{"prompt":"…","html":"…"}`。`prompt` 是本轮的提问原文
  （引擎先宣布一轮开始、随后才把消息写进会话，快照可能正好卡在中间），`html` 是这一段
  **还没落盘**的回答——会话只在一轮结束时才收下整条消息，所以半路刷新时它只能从这里来。
  文字一旦写进会话，`live.html` 就为空（否则历史里一份、尾巴里又一份）。
* `pending` 只在有未回答的 `permission`/`ask_user` 时出现，内容与那条事件相同（带
  `type`/`seq`，可以直接喂给事件处理函数）：新打开的页面从事件环的头部开始，看不到
  已经发出去的那条问题，靠它把弹层补上。

客户端据此在刷新后重建"本轮工具调用"列表：`calls` 建行，`tool_call_id` 相同的结果填进去。

key 只出现在请求体里：回复、事件、日志都不会带它。`/api/provider` 与 `/api/key`
跟其它 `/api/*` 一样受 loopback 同源检查或 token 保护。

### 客户端接入示例（10 行）

```python
import json, urllib.request
base = "http://127.0.0.1:8787"
def api(path, body=None, token=None):
    req = urllib.request.Request(base + path, method="POST" if body is not None else "GET")
    if token: req.add_header("Authorization", "Bearer " + token)
    data = json.dumps(body).encode() if body is not None else None
    return urllib.request.urlopen(req, data).read()
api("/api/turn", {"text": "hello"})           # 之后读 /api/events 收流
```

### 空 body 的 POST

`POST /api/cancel`、`/api/undo`、`/api/compact`、`/api/quit` 不需要 body。
没有 `Content-Length` 头的 POST 按 RFC 9112 §6.3 视为**空 body**（`curl -X POST`
正是这样发的），但该连接不再复用（服务端随后关闭它）：后面是否跟着未声明的
字节无法判断。

## 前端实现（web/）

没有构建步骤：`web/` 下是纯 ES module，编译时被 `scripts/embed_web.sh` 塞进二进制
（`.gen/web_assets.inc`，跟内置模型数据同一招），所以 Windows 发布包依旧是单个 exe。
`--web-dev DIR` 可以绕过内嵌版本直接读目录。

| 文件 | 职责 |
|---|---|
| `index.html` | 外壳：三栏骨架、composer、审批 sheet、图片灯箱 |
| `style.css` | 布局与响应式断点（全部视觉值来自 `miuix-tokens.css`） |
| `miuix-tokens.css` | 设计令牌，值逐字节抄自 [compose-miuix-ui/miuix](https://github.com/compose-miuix-ui/miuix)（Apache-2.0）：`Colors.kt` 的浅/暗两套色板、`TextStyles.kt` 的字号、16dp 圆角、`superellipse(1.5)` 曲率 |
| `api.js` | `cst-webui/1` 客户端：`fetch` + 手写 SSE 解析（不走 `EventSource`，因为它拿不到 HTTP 状态码、也设不了 `Authorization`） |
| `model.js` | 转录模型。历史重建（`/api/session`）和实时事件流写同一份结构，所以刷新前后一致 |
| `render.js` | DOM 渲染。**整个客户端唯一的 `innerHTML`** 在 `bot` 分支，输入是引擎已消毒的 HTML |
| `commands.js` | `/` 命令表。纯数据（名字、参数、帮助、`run`），`/` 菜单、命令面板和提交时的解析读同一份，所以命令不会只存在于一处 |
| `app.js` | 装配：状态、事件分发、composer、审批、抽屉、主题、提供商/API key、运行设置/权限/扩展/工作区四个面板、命令执行、附件、消息操作、会话行菜单 |

转录的实时更新走两条路，都不重排整段：回答的 HTML 按块追加（`streamHtml()` 只把已闭合的
顶层节点 `insertAdjacentHTML` 进去，末尾那个还没写完的元素按自身起点重绘，纯文本直接追加到
当前打开的标签里），过程块按块替换。所以一次回答不会每来一个 chunk 就把整段重新解析一遍
（那是 O(n²)），也不会把读者选中的文字清掉；`paint()` 只在历史重建和状态变化时跑，并且
不强制滚到底——只有加载快照、新开一轮才把视图拉到最下面。

提供商与 API key 弹窗（右上角齿轮，或首次启动自动弹出）是页面里唯一能配置
凭据的地方：列出所有提供商与是否已有 key（`GET /api/providers`，**从不含 key 本身**），
保存时走 `POST /api/provider`（校验并写进 `credentials`，0600）与 `POST /api/config`
（模型）。Android 上就是这么首次配置的——引擎以无 key 状态启动，页面负责询问。

图片：composer 左下的回形针（手机）、粘贴或拖放（桌面）都走 `POST /api/attach`。
原生桥上这条路是 base64（`web/api.js` 把 Blob 转成 `{b64}`，C 侧解码），浏览器上是
原始字节——同一个 `api.attach()`，两个宿主。待发图片的缩略图从 `/api/state` 的
`pending_images` 重建（每项 `{label, rel}`），所以刷新页面不会丢掉刚加的图片。
`pending_images` 仍兼容纯字符串（旧引擎/TUI 只打印描述行）。

最后一条回答的末尾是「⧉ 复制 · ↻ 重新生成 · ✎ 编辑提问」——它是回答的一部分，
排在正文下方，不会盖住文字；三个按钮各带图标和文字，不用猜。编辑把最后一问放回
composer，重新生成走 `POST /api/retry`（都作用于最后一轮，不是鼠标悬停的那条）。

引擎写的 note（`[cst] Background jobs finished: …`、每轮开头的 task-controls JSON）
在对话里压成一行浅灰小字（「后台任务完成」等），点开才看原文；task-controls 是
纯簿记，默认整条不显示，`/details on` 才出现。

`scripts/embed_web.sh` 扫描目录而不是维护白名单，新增模块自动进二进制；
图片（`*.png` 等）跳过，避免把 `app/design/` 的截图塞进去。

响应式四个断点，都可被 URL 覆盖并记进 `localStorage`：

| 宽度 | 布局 | 收/开 | 覆盖参数 |
|---|---|---|---|
| ≥ 1181px | 三栏（会话 · 对话 · 面板） | 会话栏的 `‹`、顶栏面板图标（或 `Ctrl+B` / `Ctrl+J`）把它们折进网格 | `?side=0` `?panel=0` |
| 901–1180px | 会话栏变抽屉，面板常驻 | ☰ 开抽屉、`‹` 关；面板照用顶栏图标 | `?side=0` |
| 641–900px | 两栏都变浮层 | ☰ 与面板图标各自开合，点遮罩关闭 | `?panel=0` |
| ≤ 640px | 单栏 + 40px 触控目标 + 16px 输入字号（防 iOS 缩放） | 同上 | — |

两侧的收/开状态都写进 `localStorage`（`hermit-rail` / `hermit-panel`），刷新后保持；
按钮带 `aria-expanded`，tooltip 写的是"这次点下去会发生什么"。

主题：`?theme=dark\|light`，否则跟随 `prefers-color-scheme`，切换按钮写回 `localStorage`。

Markdown 在**服务端**渲染（复用 TUI 用的 sashidown 流式 API），客户端只贴 HTML；
因此不需要引入任何 JS 依赖，也顺带保证了"只发送已确认的 HTML"。

公式也是服务端出的：`$…$` / `$$…$$` 里的内容交给内嵌的数学内核解析，由它打印
**MathML**（`cst_math_to_mathml()`），浏览器原生排版。选 MathML 而不是 KaTeX 是
因为三条约束：不需要 `<script>`（"只发送已确认的 HTML"和"没有 JS 依赖"这两条
都还成立）、不需要下载字体（离线可开）、每个公式几百字节而不是 783 KiB。
内核读不懂的公式体（比如 LaTeX 的 `\frac{1}{2}` —— 那不是它的语法）原样显示源码，
不会给作者没写过的意思配一张图；`$5 and $6` 这类两个裸词之间的金额也判定为散文，
不排成数学。

界面本身：左栏可收（顶栏按钮 / `?side=0`），右栏可收（`?panel=0`），主题 `?theme=dark|light`；
三个开关都会记进 `localStorage`，带查询参数时以参数为准。空状态只留一句提示，第一轮
对话开始后自动隐去；右栏只给三件事——任务清单、本轮文件改动行数（`+N −M`）、上下文
占用与 prompt cache 命中率。布局类在页面脚本之前就写进 `<body>`，避免首帧闪一下再收起。

对话列：正文、过程块、提示行和输入框共用同一条左边线，正文宽度上限 720px（`--content`）；
左右两栏随屏宽在 `clamp()` 范围内变宽，超宽屏下中间列不会无限拉开。

过程时间线：一段**连续**的思考和工具调用合成一个过程块，折叠时只有一行
（"思考 4 次 · 工具 6 次"；运行中显示当前动作，比如"执行 run_shell…"），展开后是一条
细竖线串起的时间线，每次思考、每个工具调用各占一行，思考只露第一行，点开看全文。
出现可见的正文（或引擎提示、下一句提问）时过程块就此结束，后面的思考/工具另起一块——
历史重建（`/api/session`）和实时事件流用的是同一条规则，所以刷新前后看到的一样。
`/thinking on|off`（`show_thinking`）决定过程块和其中的思考默认展开还是收起，流式输出时也照此执行；
`/details` 只管工具行是否展开。

图片：提问附带的图片显示在气泡**上方**、靠右，一张保持原比例（最长 260px），多张是
152px 的圆角方块；点开是大图预览（Esc 关闭，←/→ 切换）。从本页上传/粘贴/拖入的图片在
输入框上方显示缩略图，发送后立刻出现在新提问上（本地预览，本轮结束后换成 `/api/attach/<rel>`）；
从别的客户端加的待发图片仍然显示为文字条。

### 命令与快捷键

输入框以 `/` 开头时是命令，在页面里执行，不发给模型：打 `/` 弹出列表（↑↓ 选，Tab 补全，
Enter 执行），`/model`、`/effort`、`/approval`、`/provider`、`/skill`、`/thinking`、`/details`
还会补全参数。`/usr/bin 是什么` 这种第一个词里带 `/` 的照常发送；未知命令留在输入框里并提示，
开头加个空格即可当普通消息发出。

| 命令 | 作用 |
|---|---|
| `/new` `/sessions` `/rename [标题]` | 新建 / 会话列表 / 重命名 |
| `/retry` `/edit` `/stop` `/undo` `/compact` | 重新生成 / 编辑重发 / 停止 / 撤销写入 / 压缩上下文 |
| `/export` `/copy` `/diff [文件]` | 导出 Markdown / 复制最后一条回答 / 工作区 diff |
| `/model [id]` `/effort [级别]` `/provider [名字]` `/key` | 模型、推理强度、提供商、API key |
| `/mode [coding\|general\|math]` | 工作模式（改 intro/workflow）；**任务中途乱切会搅乱工具与原则**，换形态优先新会话 |
| `/approval [ask\|auto\|yolo]` `/plan` `/build` | 审批权限、计划/构建模式 |
| `/settings` `/permissions` `/extensions` `/workspace` `/task` `/init` | 运行设置 / 权限规则 / 扩展 / 换工作区 / 后台任务 / 写 AGENTS.md |
| `/thinking [on\|off]` `/details [on\|off]` | 思考过程默认展开（存 `settings.json`）、工具输出全部展开（存浏览器） |
| `/theme` `/palette` `/help` | 主题、命令面板、帮助 |

后四类各自对应一个弹窗（也叫 sheet），入口有三条，都指向同一组函数：

| 入口 | 位置 |
|---|---|
| 顶栏 `⋯` 菜单 | 运行设置 · 权限规则 · 扩展 · 工作区 · 提供商 · 主题 · 写 AGENTS.md · 命令面板 |
| `/` 命令 | 同名命令，见上表 |
| 跨面板的按钮 | 运行设置里「权限规则…」直接进权限页；权限页「返回设置」回去 |

`⋯` 菜单是页面里唯一一处**固定 HTML**（`web/index.html`）而不是现建的弹窗：它的条目
不会随数据变化。会话行的 `⋯` 相反，是按行生成的（`openRowMenu()`），并且会按需要向上
或向下展开，不会掉出屏幕。

### 五个运行面板

| 面板 | 读 | 写 |
|---|---|---|
| 运行设置 | `GET /api/settings` | `POST /api/settings`：工具协议、工作模式、工具集、单轮步数上限、`confirm{shell,write,net}`、逐个工具的开关 |
| 权限规则 | `GET /api/permissions` | `DELETE /api/permissions`（清空） |
| 扩展 | `GET /api/extensions` | `POST /api/extensions/reload`、`POST /api/extensions/trust`、`GET/POST /api/workers/config`、`POST /api/workers/cancel` |
| 工作区 | `/api/state` 的 `workspace` | `POST /api/workspace`：换目录、重载该目录的扩展、在那里开新会话 |
| 任务 | `GET /api/task` | `POST /api/task`（`read_only` / `paused` / `delegation`，或 `message` 插话）、`POST /api/jobs/cancel`、`POST /api/worktree`（隔离 worker 的预览 / 集成） |

运行设置的每一项都是**选中即生效**（不等「保存」），成功后用状态行回一句；工具集变了会
重新读一遍，因为可用工具列表跟着变。沙箱探针（`cst_sandbox_probe()`）的结果显示在标题
旁边，所以「为什么命令被拒」在点按钮之前就能看到。

扩展面板除了 MCP 服务器、插件、技能，还列出了**子代理角色**（`.agent/roles/*.md`）和
**本次会话跑过的子代理**（步数、工具次数、耗时）；信任状态写在第一行——没信任时
`.agent/plugins` 与 `.agent/mcp.json` 根本不加载，只给一个「信任本工作区」按钮而不说这件事
会让人以为扩展配错了。空工作区也会说明扩展该放在哪里，而不是一片空白。

技能行点一下就**带着技能提问**：`runSkill()` 把选择放进 composer 上方的一条 chip（可 × 取消），
下一条消息提交时走 `POST /api/skill`（引擎把技能正文内联进提问）而不是 `POST /api/turn`。
技能正文通常上千字，所以用户气泡超过 700 字会折叠成四行＋「展开全文」，刷新前后一致
（`render.js` 的 `LONG_PROMPT`，历史重建和实时流走同一个分支）。

工作区面板保存的是绝对路径；切过去之后页面会重拉 state / 会话列表 / 历史 / 右栏文件改动，
因为会话是按目录存的，旧会话在新目录里不存在。

任务面板是 TUI `/task` 的页面版：运行状态与证据计数、三只开关（**只读** = 不写文件不跑命令、
**暂停** = 排队中的动作不再开始、**允许委派** = 能否派给子代理），以及每个后台任务一行
（kind、状态、job id、输出尾巴）和一个「停止」按钮（走 `POST /api/jobs/cancel`，不是
`force`，所以不可中断的命令会先被标记成 `running_protected` 而不是被杀掉）。三只开关都
走 `cst_runtime_controls()`，它会顺带作废已经过期的动作——所以「它要干我不想让它干的事」时
先勾只读，比按停止更轻。

任务卡上若是**隔离编辑 worker**（输出里带 `[isolated worktree=…]`），卡片多两个按钮：
「预览改动」和「集成到工作区」，分别走 `POST /api/worktree` 的预览与三方合并。合并用的是
私有 index，用户的 `git status` / 暂存区不会被改动；冲突时原文件与 index 不动，worktree
和 patch 都留着，页面把引擎那句 `integration conflict; …` 原样显示在同一张卡的输出框里。

扩展面板的「本次运行的子代理」每行是 `角色 状态 / 模型 · 请求 3/20 · 步数 · 工具次数 · 缓存命中 · 耗时`，
运行中的那行有「停止」（`POST /api/workers/cancel {"worker_id":"sub-N"}`）；再往下是本轮共享
预算（委派 3/4、请求 12/40、输入/输出/命中 token、费用），最后是 `.agent/workers.json` 的
JSON 编辑器——和 TUI `/agents config <JSON>` 写同一份文件，保存时由引擎校验，400 的原因
（比如 `budgets must be integers from 1 to 10000`）直接显示在状态行，不会把坏配置存下去。
缓存命中率在引擎没报 `cached_tokens` 时显示「命中未知」而不是 0——未知不等于零命中。

**轮次进行中也能输入**：页面里的 `send()` 先试命令（`/stop`、`/approval` 这些正是运行中
才会用到的），再判断 `state.busy`——忙的时候新消息走 `POST /api/task {"message"}`，
交给 `cst_agent_steer()`，引擎停掉冲突的排队动作并按新指令继续（TUI 的行为完全一样）。

快捷键：Ctrl+P 命令面板，Ctrl+K 会话列表，Shift+Tab 循环审批（每次询问 → 自动 → 完全放行），
F1 或 `?` 帮助，Esc 关闭弹窗 / 取消编辑 / 停止当前一轮，Ctrl+B / Ctrl+J 收起左栏 / 右栏。
Esc 的关闭顺序是「行菜单 → `⋯` 菜单 → 命令面板 → 图片灯箱 → `/` 菜单 → 弹窗 → 抽屉 → 取消本轮」，
越靠上越先走，所以按一次只会关掉最上面那一层。

实现位置（`web/app.js` 的 keydown 处理）：Ctrl+P 和 F1 都打开命令面板；
Ctrl+K 在窄屏（≤1180px，左右栏已是抽屉）打开会话抽屉，否则切换左栏；
Ctrl+B / Ctrl+J 切换左右栏并写进 `localStorage`（`hermit-rail` / `hermit-panel`），
刷新后保持。Shift+Tab 和输入框里的审批 chip 走同一个 `setApproval()`，
所以标签、`POST /api/config` 和提示语不会各说各话。

**审批 chip 在输入框里，不在顶栏。** 它决定的是"从这一行发出去的话，模型要
动磁盘时会发生什么"，问题总是在这条消息之后到达，所以控件就放在这里：编辑器
最后一行的右边、发送键旁边（`align-self:flex-end`，输入框换成三行也不上移）。
点一下循环 `ask → auto → yolo`，`Shift+Tab` 从任何地方做同一件事。宽度按最长的
`auto` 固定（`min-width:5.2em` + `tabular-nums`），切换时不会把发送键推来推去。

`/` 菜单：打 `/` 立刻弹出全部命令（不只是已知前缀），↑↓ 选择、Tab 补全、Enter 执行、
Esc 收起。`/usr/bin 是什么` 这种第一个词不是纯字母的照常当消息发送；单个 `/` 加
Enter 打开命令面板而不是发出去。

引擎的英文状态、错误和会话里的 `[cst]` 提示在页面上换成中文；一轮失败时（`turn_end.rc≠0`）
显示可读的原因（比如"API key 无效或已过期（HTTP 401）"、"用满了 100 步上限"），不再是 `rc=-1`。

TUI 里打 `/web` 会另起一个 WebUI 进程（`--web --workspace <当前目录> --new`），
日志在 `<workspace>/.agent/webui.log`：TUI 不能被 `cst_webui_run()` 的阻塞循环占住，
而且两个进程同时写一个会话文件会把它写坏，所以子进程总是开新会话。

自动压缩的门槛是模型上下文窗口的 **75%**（`CST_CTX_BUDGET` 可覆盖）；到点后下一轮
开始前先总结历史，而不是等到塞满。

## 测试

```bash
make check                        # 含 tests/test_webui（HTTP/SSE/鉴权/消毒）、tests/test_trajectory（轨迹投影/工具配对/无 metrics 降级）
sh scripts/e2e_webui.sh          # 用录制流跑完整轮次 + 权限往返，不需要 API key
                                  # （含 e2e_webui_settings.py：假 /v1/models、换提供商/key、中文思考流；
                                  #  e2e_webui_sessions.py：重新生成/编辑重发/导出/重命名/删除/历史字段；
                                  #  e2e_webui_workspace.py：diff、运行设置、权限规则、worktree 预览/集成；
                                  #  e2e_webui_ext.py：/init、/skill、扩展、信任、思考开关、worker 配置）
sh scripts/e2e_webui.sh tests/fixtures/sse/deepseek-ctl-heredoc ctl-heredoc
                                  # （deepseek-ctl 录的是一次契约错误连发的失败运行，不能拿来跑这个）
```

手工验收清单（浏览器）：

1. 打开首页 → 顶部显示 workspace/模型/审批模式，右下状态"就绪"。
2. 输入一句话 → 助手气泡逐字出现；工具卡片自动展开、结束后带 `exit=` 标记。
3. 切到 `ask` 审批 → 写文件时弹窗；点"允许一次"后继续，点"拒绝"则该工具返回失败但对话继续。
4. `会话` 按钮：新建/切换后历史正确重建（刷新页面也一样）：连续的思考和工具调用折叠成一行
   过程块，展开是时间线，工具行点开能看到参数和输出；搜索、重命名、删除可用。
   `/thinking off` 时流式输出的思考也保持收起。
4a. 最后一个回答下方有「复制 / 重新生成 / 编辑提问」；note 只占一行，点开是原文；右栏文件行点开是真实 diff。
5. 拖入一张图片 → 输入框上方出现缩略图，发送后图片立刻出现在提问气泡上方，点开是大图预览。
6. 关掉标签页再打开 → 事件流自动续传，不丢已完成的消息。
7. 顶栏 `⋯` → 运行设置：协议 / 工作模式 / 工具集 / 步数上限各改一次都立刻生效（状态行回一句），
   工具集换成 minimal 后工具列表变短、扩展面板顶部提示扩展未加载；沙箱名字显示在标题旁。
8. `⋯` → 权限规则：已有的总是允许规则逐条列出，「全部清除」先弹页面内的确认（不是原生对话框）。
9. `⋯` → 扩展：信任本工作区后第一行的提示消失，`.agent/skills` 里的技能出现在列表里，
   点一个技能 → composer 上方出现 chip，可 × 取消；「本次运行的子代理」运行中那行有「停止」；
   最下面的 workers.json 编辑框存一个 `max_steps: 0` 会在状态行报引擎的原因，文件不被改坏。
10. `⋯` → 工作区：填一个别的目录 → 顶部路径变化，会话列表与右栏文件改动都换掉。
11. `⋯` → 任务：三只开关勾上立刻回一句；后台任务卡显示 kind/状态/输出，运行中有「停止」；
    隔离编辑 worker 的卡片有「预览改动」「集成到工作区」，冲突时在同一张卡的输出框里显示原因。
12. 一轮还在跑时在输入框里再发一句 → 走插话（引擎按新指令继续），页面不报错、输入框清空。
13. 一轮跑到一半时刷新页面 → 提问气泡和已经流出来的回答都在（不是从回答中间开始），
    后面继续追加的 chunk 接得上；刷新时若有个权限/问题弹窗等着回答，它照样弹出来并能回答。
14. 往上翻着看历史时回答继续流 → 视图不被拽回底部，选中的文字也不消失；
    这一轮结束（`turn_end` 重绘）也不会跳回底部。

## 限制与已知问题

* 同一会话同时只能有一轮（`POST /api/turn` 返回 409）；TUI 与 WebUI 目前是
  **二选一**（`--web` 时不启动 TUI），同进程并存留待后续的 hooks 分发层。
* 一个会话文件只能由一个进程写：不要同时用 TUI 打开 WebUI 正在用的那个 workspace。
* 没有 WebSocket；服务端→客户端用 SSE，客户端→服务端用 POST。够用且穿透代理更容易。
* 事件环只有 2000 条：断线太久（超过这个窗口）的客户端会收到一条 `resync` 事件，
  这时应当重新拉一次 `/api/session`（页面自己就是这么做的；不处理的客户端会从可用的
  最老一条接着收，中间的几千条就永远看不到了）。
