# 设计取向与取舍

README 只讲"是什么 / 做了什么 / 怎么用"；这一篇保留设计上的论证，每一条都能在代码里指到位置。

## 1. 设计取向

多数 agent CLI 是"Python/Node 外壳 + 一堆 JSON 配置 + 第三方沙箱包"。Hermit 的取舍相反，
下面每一条都能在代码里指到位置，而不是宣传语。

### 1.1 单二进制，零运行时

`hermit` 是一个静态可链接的 ELF，启动即用：不需要先装 node、bun、pip、venv，
也没有 `npm install` 之后的 200 MB `node_modules`。同一份源码用 gcc `-Werror`、
clang 和 TinyCC 都能编过（CI 里 TinyCC 跑完整 `make check`，见
`.gitea/workflows/ci.yml:16-49`）。这带来两个直接后果：

- **启动延迟在毫秒级**，适合被脚本、hook、CI 当普通命令调用；
- **分发是一个文件**，Windows 版连 shell 都自带（lazybox，MIT），不需要 WSL 或 Git-Bash。

### 1.2 内核级沙箱，而不是"提示模型别乱来"

默认 `auto` 审批模式下，`run_shell` 在操作系统沙箱里跑。策略在父进程构建，
fork 出的子进程只做几个 async-signal-safe 系统调用就 `exec`，**agent 自身永远不被关进笼子**：

| 平台 | 机制 | 位置 |
|---|---|---|
| Linux 5.13+ | Landlock 原始系统调用（不引库，只用 `__NR_landlock_*`） | `src/sandbox_exec.c:61-163` |
| Linux 5.5+ 无 Landlock（Android/WSL/旧发行版，x86_64/aarch64） | seccomp user-notify + 手写 BPF 过滤器 | `src/sandbox_exec.c:206+` |
| macOS | `sandbox_init` Seatbelt profile | `src/sandbox_exec.c:165+` |
| Windows 10 1903+ | Low integrity token + Job Object | `src/sandbox_exec.c`（lowil） |

可写范围只有工作区、临时目录、`/dev/null`、`/dev/tty`；可读可执行不受限。seccomp 路径会
把 `open` 的写标志以及 create/remove/rename/link/chmod/chown/utimes/xattr 全部拦下，
由 supervisor 线程从子进程内存里读出路径、解析 `cwd`/`dirfd`/`..`/符号链接后再答复。

**关键设计**：能力探测失败就如实报告 `auto · rules`，绝不在状态栏假装有沙箱。
Android 分支显式放弃 Landlock 并写明原因（`src/sandbox_exec.c:28-32`）——
"宣称一个不成立的安全边界"比"没有边界"更危险，这条同样写进了 `docs/compat.md`。

### 1.3 工具是编译期静态表 + 原子动态槽

`src/tools/registry.c:57-345` 是一张 `static const cst_tool_def_t TOOLS[]`，
启动零解析、零分配；运行期注册（子 agent、后台作业、skills、MCP）追加到一个
固定容量数组，用原子计数发布，读者永远看不到半成品条目（`registry.c:372-389`）。

每个工具声明三样东西：参数 schema、**权限类别**（`READ/WRITE/SHELL/NET/ASK/META`）、
可选的**预览函数**（diff 在确认前生成）。权限类别驱动确认、`/undo` 快照和重复读去重——
同一个 `CST_TP_WRITE` 标记同时决定"要不要问"、"要不要存快照"、"能不能并行"，不是三套独立配置。

工具描述本身当产品界面写：`read_file` 的说明直接教模型不要复制 `N|` 行号前缀
（`registry.c:58-66`），`download` 和 `web_fetch` 的差别写在描述里而不是文档里。

### 1.4 数学内核：会把"做不到"当答案返回

`calc` 不是把字符串丢给 Python `eval`，而是 `src/math_kernel.c`（4,025 行）里一棵
真正的表达式树：128 位精确有理数系数、符号求导、展开与同类项合并、精确等价判定、
求积分后**反向求导自验**、一到二次方程精确求根、能因式分解的三次方程。

它最重要的设计是**拒绝**：

```
$ ./tools/calc_cli diff 'abs(x)'
d/dx = x/abs(x)
  domain: x != 0

$ ./tools/calc_cli solve 'x^3-8'
x = 2 (exact, cubic: the remaining quadratic, b^2-4ac = -12 < 0, contributes no further real root).
```

`refused: <reason>` 是一等输出，和精确值同级。内核不会给出"看着对"的近似答案：
128 位溢出时拒绝而不是四舍五入，积分做不出来时说明用不了哪种方法。`make test-math-eval`
用 **260 题**（`tests/math_eval/cases.txt`）验内核而不是验模型。

同一棵表达式树有三个打印机：终端纯文本、LaTeX（`op=latex`）、MathML（`op=mathml`）。
`md_to_html` 与 WebUI 用 MathML 排公式——浏览器原生支持，不需要 `<script>`、不需要下载字体，
产出的 HTML 离线可开。

### 1.5 上下文：压缩是一等机制，不是兜底

提示词预算按模型窗口算：`min(75% × context_window, 256K)`
（`src/agent_loop.c:3288-3301`）。超预算时用模型自己压缩成摘要并重写会话，
压缩失败会**显式告知**"下一个请求可能超窗，考虑 /new 或换小任务"
（`agent_loop.c:3303-3334`）——而不是沉默地继续发一个必然 400 的 prompt。

窗口裁剪与压缩前的预处理保证配对完整：`agent_window_start` 只在可作为新起点的消息
边界推进 `win_start`（绝不把 assistant 的 `tool_calls` 与随后的 `tool` 结果切散），
`agent_build_request_msgs` 对裁剪后的窗口做 tool 配对清洗——丢弃孤立的 `tool` 消息、
为无应答的 `tool_calls` 合成显式的缺失结果，并在窗口不以 user 消息开头时插入省略说明，
避免 provider 以 tool 配对 400 拒绝请求。auto-compact 除使用服务端返回的 token usage 外，
还用本地估算（system prompt + `tools[]` schema + 消息字节，`cst_agent_auto_compact_needed`）
兜底，避免 usage 滞后导致迟迟不压缩。

发往线上的字符串同样保证编码安全：`cst_utf8_cap_middle`（`src/util.c`）按 UTF-8 边界做
头尾保留式截断并清洗非法字节序列；Anthropic 合并后的 `user` content 数组中所有
`tool_result` 块排在所有 `text` 块之前，system 文本也先清洗；Gemini 的 `functionResponse`
只有在未截断时才尝试解析为 JSON 对象，截断内容始终以字符串发送以匹配声明的 `output` 类型。

工具输出按 `tool_out_cap`（核心默认 12 KiB、CLI 默认 16 KiB；另有 48 KiB 的 `TOOL_OUT_CAP` wire 硬上限）做内联限流，重复读同一文件直接跳过并
标记 `skipped duplicate`，长文件用 offset/limit 分段读。超限输出以「前 4096 字节 +
`[truncated bytes=... evidence=...]` 提示 + 真实末尾 2048 字节」呈现给模型，**完整未截断的
原始字节**先按 `output_len` 落盘到 evidence 文件（见 §2 工具调用路径）。
`math` 模式更进一步：推导写进工作区根目录的 `derivation.md`，**故意不放在会话里**，
因为会话会被压缩，文件不会（`agent_loop.c:240-254`）。

编码侧的对等约定是 **`.hermit/debug-notes.md`**：长调试把复现命令、假设、最小实验与
结果追加进该文件（builtin skill `debug-loop` 会提示）。会话压缩后仍能从工作区接上，
而不依赖 transcript 摘要是否还记得那条失败命令。

### 1.6 子 agent 在 Git worktree 里编辑，主进程回滚

`worker_start(kind=edit)` 在独立 Git worktree 里干活，作为**后台作业**启动并返回 `job_id`；
`worker_diff` 预览这个 worktree 的增量而不碰用户的 index，`worker_integrate` 才落盘。
声明了 `worker_scope` 的 worker 有严格边界：scope 列表允许尾斜杠；写工具目标必须落在
scope 内（插件改写参数后也会重新校验）；`run_shell` **必须**在 OS sandbox 内运行
（沙箱关闭或不可用时直接拒绝，绝不退回无沙箱执行），且永不弹出逃逸沙箱升级确认。
scope 外的 tracked 改动在预览里给出 warning 并排除出 patch、在集成时硬拒绝。集成成功
会自动删除 worktree 和 sidecar 文件（`git_mu` 先解锁再删，避免死锁），首次创建 worktree
时写入 `.agent/.gitignore`（内容为 `*`）避免污染用户仓库状态；冲突保留 worktree 和 `.patch`。

异步作业的语义也写死了：`job_read` 不消耗结果、`job_wait` 最多 30 秒、
`evidence_read` 按字节区间从磁盘取回完整输出（`evidence_id` 或 `job_id` 别名，`limit`
上限 8192 字节，返回 `[cst offset=... bytes=... total=... next_offset=...]` 头，EOF 或证据
不存在都有明确说明而不是空成功）、`task_finish` 需要工具证据才能报完成。切换 `/task pause`
只暂停排队中的作业，**不杀正在运行的作业、不改写已完成作业状态**；主 agent 前台 `run_shell`
阻塞到命令结束（或超时杀进程组 exit 124），按 Esc 取消会强杀进程组并返回 130（不计入失败）。
`worker_start` 的工具完成通知环为 128 槽并一次排空，溢出丢弃时显式提示丢弃条数。
`task`/`worker_start` 在 Plan 或 `read_only` 下的行为统一由 `call_mutating` 与执行门控约束
（见 §1.11 与 §2）。

### 1.7 多机协作是内建的（议会 / Realm）

`parliament` + `peer_auth` + `realm` + `discover`：密码派生密钥（磁盘只存 salt 和公钥，
**不存私钥**），`--login` 夺主席 / `--join` 加入席位，后台服务用 sealed channel 按 revision
同步共享上下文，跨网段用 `peers.json` 直连。Monocypher 就在树内，没有引入 libsodium。
`systemd --user` 单元由 `make install-service` 生成。

### 1.8 Web API 与 TUI 共用同一个引擎

`hermit --web` 的 SSE 事件与内嵌 `cst_agent_hooks_t` 一一对应（`docs/webui.md`），
没有第二套私有协议。`libcstcore.a` 把同一个核心编成静态库，供外部 GUI 嵌入；
TUI 和 `main.c` 被排除在库外（`Makefile:146-151`），所以客户端不必拖进 ncurses。

### 1.9 平台适配是"边界转换"，不是 `#ifdef` 堆

Windows 版在 UTF-8 ↔ UTF-16 边界做转换（`src/os_win.c`），带 manifest 设代码页，
shell 用 lazybox；Unix 侧 `os_compat.c` 吸收 POSIX 差异（`os_realpath`、`os_run_shell_c`、
`os_path_norm_slashes`……）。业务代码里几乎没有平台分支。

### 1.10 语言服务器：改完文件就自动诊断

`lsp` 工具（`src/lsp.c`）直接在 stdio 上说 LSP 的 JSON-RPC：`Content-Length`
分帧、`initialize` → `initialized` → `textDocument/didOpen` → 等
`publishDiagnostics`，然后 `shutdown`/`exit`。服务器按扩展名和 `PATH` 探测
（clangd / gopls / pylsp / rust-analyzer / typescript-language-server /
lua-language-server / bash-language-server / cmake-language-server），没装就是
一句"X 未安装"，不是静默跳过。

**每一次调用起一个子进程，用完就收**——不常驻、不共享状态，因为树里任何地方都
可能改文件，常驻进程的 `didChange` 同步比重新打开贵得多。`write_file`/`edit_file`
成功后追加的几行诊断就是这个机制的全部收益：模型不必再花一轮去"跑个编译器看看"。
诊断摘要行在最前（`3 diagnostics`），后面才是可 grep 的 `path:line:col: severity:
message [source code]`，LSP 的 0 基行列在输出时改成 1 基。

超时是硬的：每次读都有 deadline（默认 8 秒，`HERMIT_LSP_TIMEOUT_MS` 可调），
服务器慢或沉默都不会拖住已经成功的编辑——自动标注只多一行说明，不改工具结果。
`HERMIT_LSP=0` 整个关掉自动标注，`HERMIT_LSP_CMD` 强制指定命令行（测试用假服务器
就是靠它跑在没装 clangd 的机器上）。

### 1.11 System prompt 分段与 prefix-cache 契约

`cst_agent_build_prompt`（`src/prompt_build.c`）按固定逻辑段拼装 system 提示，**没有**
Cordis 式可覆盖 section 引擎。段标签只服务 PE A/B 与代码导航：

| 段 | 内容 | 缓存角色 |
|---|---|---|
| S1–S11 | intro / 协议 / workflow / refactor / tool-use / safety / 任务控制等 | **稳定前缀**：同 mode、同 tool set、同 protocol 时跨 turn 字节一致 |
| S12–S14 | skills 索引、subagent 角色、项目规则（合并 `AGENTS.md`/`CLAUDE.md`/`CST.md`） | **创建时冻结进 system**；会话中途变更由 `sync_notes` 追加 `[cst]` user note 下发新索引/新规则，不重建 system |
| S15–S16 | Environment、PLAN MODE 块 | 运行时 `agent_frozen_prompt` 强制 `plan_mode=0`，S15 冻结为创建快照，S16 不在正常会话触发；分支/日期/审批/Plan 开关的实际变化全部由 `sync_notes` 以 `[cst]` note 同步 |

约束（PE 改文案时遵守）：

1. **不要**在稳定前缀中段插入会随 turn 变化的事实（日期、分支、用户最新指令）。
2. 纠偏与「下一步怎么想」走 **request-only** nudge / deferred CoT 槽
   （`agent_build_request_msgs` 的 `NUDGE_*`，统一带 `[cst]` 前缀且不入库），**禁止** `append_msg` 进会话历史。
   持久化运行时通知统一以 `[cst]` 开头，S9 已向模型声明其权威来源。
3. Plan mode **不**从 `tools[]` 里删工具（稳 cache）；运行时拒绝一切副作用调用
   （统一由 `call_mutating` 判定）：`WRITE` 类工具、`run_shell`、`download`，以及变更型
   `task`（非只读角色或 `worker_id` 续接）和 `worker_start(kind!="read")`。只读 `task`
   子代理仍可并行调用；`read_only` 配置还会额外把 `write_file` 类与 `download` 从可用工具
   中隐藏（`cst_tool_active`），而 `plan_mode` 只拦执行不改 `tools[]`。
4. 插件 `prompt` 钩子若整体替换 system，等同于自担 cache miss；`before_tool` 钩子改写
   参数后必须重新通过 `cst_tool_active`、worker scope、Plan mode 等所有依赖参数的门禁。
5. `task_finish(status, summary, action)` 只在显式标记 partial/blocked 或收尾失败动作时使用；正常收尾直接输出文本总结。
   自动收尾要求工具证据的条件是本轮**确有工具被执行**（而非仅仅发起过调用），因此 Plan
   模式下被拒写工具后直接给方案不会再误触"action requires tool evidence"追问。
   `evidence_read` 参数为 `evidence_id`（兼容 `job_id` 别名）。子代理角色分通用代码核验 `verify` 与数学盲解 `math-verify`。

验收锚定：`tests/test_prefix_stable.c`（多 turn 请求前缀逐字节延伸）。

### 1.12 `/mode`：中途乱切会搅乱工具与原则

`/mode coding|general|math`（及 `-M`）切换的是整套 intro + workflow（math 还会拿掉
refactor 段、钉上 `derivation.md` / `calc`）。**任务做到一半**再切 mode，下一 turn
的原则与工具用法会换一套，模型容易在「编码验收纪律」和「文档/推导节奏」之间串台，
也会打断对稳定前缀的预期。产品不强制发送后锁定；文档约定是：换工作形态时优先
`/new`（或开新会话），而不是在同一条长调试里来回 `/mode`。

---

## 2. 架构

```
                      ┌─────────────────────────────┐
   TUI (tui.c, 8.4k)  │                             │  --web  (http_srv + webui)
   CLI (main.c)  ────▶│      agent_loop.c  4.2k     │◀──── SSE / cst-webui/1
   attach/remote      │  turn → step → tool → 结果   │
                      └──────────┬──────────────────┘
                                 │
        ┌────────────────────────┼──────────────────────────┐
        ▼                        ▼                          ▼
  llm_openai.c            tools/registry.c            runtime.c
  (5 种协议)              (29 内置 + 动态注册)         (异步作业/证据)
        │                        │                          │
  llm_retry.c             ┌──────┴───────┐            subagent.c
  (429/TPM 节流)          ▼              ▼            + worktree.c
                    fs/shell/net     math_kernel.c    (隔离编辑)
                          │
                    sandbox_exec.c
              (landlock / seccomp / seatbelt / lowil)
                          │
        session.c · agent_store.c · undo.c · permissions.c · settings.c
        realm.c · peer_auth.c · parliament*.c · mcp.c · plugins.c · skills.c
```

**一次工具调用的完整路径**（这条链是理解整个仓库的最短路径）：

1. `llm_openai.c` 流式解析模型输出，协议可以是 `native-eos`（OpenAI tools[]，流结束执行）、
   `native-inc`（参数一完整就执行）、`ctl` / `ctl-heredoc`（纯文本定界协议，边流边执行）、
   `xml`（MiniMax 文本协议）——`include/cst_agent.h:28-51`。
2. `agent_loop.c` 去重、查权限并执行副作用门控。副作用统一由 `call_mutating` 判定
   （供工作区独占锁、runtime `readonly`、Plan mode、`write_epoch` 与 runtime `mutations`
   统计共用），而不是各处散落的三套内联判断。审批询问取决于 `needs_confirm(perm)`：
   `perm` 表达副作用性质，`cst_tool_def_t.auto_approve` 只决定是否跳过确认弹窗——
   MCP 工具按 `annotations.readOnlyHint`（布尔 true）设 `perm=CST_TP_READ`（其余为
   `CST_TP_WRITE`），`autoApprove` 只写 `auto_approve` 字段；因此自动批准的 MCP 写工具
   仍会被 Plan/`read_only`/runtime `readonly` 拒绝、不计并行，而未 `autoApprove` 的写
   工具按 `confirm_write` 询问。
3. 写类工具先落 `/undo` 快照（`src/undo.c`，单文件上限 8 MiB，超限记 `toolarge`）。
4. `sandbox_exec.c` 在受限环境里执行 shell。传输层 429 有独立重试预算
   （`HERMIT_RETRY_429`，默认 6，不消耗通用 `LLM_MAX_RETRIES` 预算），429 与 5xx 的
   `Retry-After` 支持小数秒、`0`（立即重试）和 HTTP-date（`cst_retry_after_parse` /
   `cst_retry_backoff_ms_ex`）；通用重试与断流重试才递增 `attempt`。
5. 执行后处理：只有实际执行（`executed`）且不在 `task_state`/`task_finish`/`job_read`/
   `job_wait`/`evidence_read`/`skill` 之列的工具才写入 evidence；证据文件写入**原始完整
   字节**（`cst_runtime_evidence` 收到 `output_len`，落盘失败不递增计数），取消（exit 130）
   不计 `failures`/`last_failure`。随后按 `TOOL_OUT_CAP` 生成内联 brief，完整内容留在
   evidence 里供 `evidence_read` 按字节区间取回。非只读 shell 且非 `read_only_shell`
   模式下，工具成功的 mutating 调用才递增 `write_epoch` 与 `mutations`。
   内置 `verify` 角色（且 `source=="builtin"`，用户同名覆写不算）通过内部
   `read_only_shell=1` 获准运行白名单只读 `run_shell`：白名单内命令免确认、计入非
   变更（`call_mutating=0`）、有 OS 沙箱时强制沙箱运行、禁止逃逸升级；白名单外命令
   一律硬拒绝（即使 YOLO/`auto_approve` 也直接拒绝，绝不弹确认框）。父 agent 的
   `read_only_shell` 不会被子 agent 继承，恢复 worker snapshot 时还会校验角色为
   内置 `verify` 且 snapshot 的 `read_only_shell` 为 true 才恢复该标志。
6. `metrics.c` 记录每次 step/call 的耗时、token、重试与重叠执行时间，
   `scripts/summarize.py` 直接读它出表。

---

## 3. 和同类工具的对比

同一台机器（Arch Linux ARM aarch64，8 核）、同一个模型（TokenHub `deepseek-v4-pro`）、
同一批 fixture、同一 600 秒超时、同一判分脚本（`fixtures/*/check.sh`）。
两侧都用各自的原生 headless 模式 + 自动批准，fixture 与判分器完全共享：

| fixture | 内容 | Hermit | opencode 1.19.5 |
|---|---|---|---|
| `mini_calc` | 修 off-by-one + 实现整除 | ✅ 17 s | ✅ 31 s |
| `test_fix_test` | 先跑测试 → 修 → 再跑 | ✅ 22 s | ✅ 63 s |
| `multi_file_refactor` | 跨文件重命名 + 修折扣 bug | ✅ 54 s | ✅ 62 s |
| `makefile_tab` | 写带真 TAB 的 Makefile 并验证 | ✅ 15 s | ✅ 39 s |
| `big_file` | 用 write_file 写 500 行文件 | ✅ 29 s | ✅ 33 s |
| `snake_cpp` | 从零写一个 C++ 贪吃蛇 | ✅ 87 s | ✅ 91 s |
| **合计（6 项）** | | **224 s / 6 全过** | **319 s / 6 全过** |

同正确率下总耗时约 **1.42×** 差距（中位数 25.5 s vs 50.5 s）。差距主要来自进程启动
与每轮工具调用的固定开销：opencode 每次 `run` 都要拉起 Bun 运行时、LSP、formatter、
文件监视器；Hermit 是一次 `execve`。

`ask_or_todo` 这一项两边**都不计入**：它的判分器读 `<ws>/.agent/sessions/*/session.jsonl`
找 `todo_write` 的完成记录，这是 Hermit 的会话格式；opencode 把会话存在自己的数据目录，
判分器看不到，判它失败并不公平。

判分不是"看起来对了"：`test_fix_test` 检查 `make test` **至少跑了两次**（改前改后）
且 `tests/` 未被篡改；`multi_file_refactor` 用 `grep -rn compute_total` 确认旧名彻底消失；
`makefile_tab` 用 `grep "$(printf '^\t')"` 确认缩进是真 TAB。

进程启动开销（同一台机器，各跑 7 次取中位数）：

| | `--version` 中位数 | 最小 |
|---|---|---|
| `hermit` | **6.4 ms** | 4.2 ms |
| `opencode` | **370.8 ms** | 366.8 ms |

这也是上表差距的主要来源——每一次工具循环都在这个底子上累加。

非性能维度的差别：

| | Hermit | opencode |
|---|---|---|
| 分发形态 | 4.27 MiB 单 ELF，无运行时 | 211 MB 单文件（打包了 Bun + 依赖） |
| 沙箱 | Landlock / seccomp / Seatbelt / lowil，能力探测 | 依赖外部机制与权限弹窗 |
| 数学 | 内建精确内核，会拒绝 | 交给模型或外部工具 |
| 多机协作 | Realm + 议会 + peer 认证内建 | 无 |
| 子 agent 隔离 | Git worktree + diff 审阅 + 冲突保留 | 会话内子任务 |
| 可嵌入 | `libcstcore.a` | 通过 server API |

复现：`scripts/bench_compare.sh`（见第 5 节）。


---

