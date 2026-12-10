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
- **分发是一个文件**，Windows 版连 shell 都自带（busybox-w32），不需要 WSL 或 Git-Bash。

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

工具输出单独限流（`TOOL_OUT_CAP` 48 KiB，wire 上限另算），重复读同一文件直接跳过并
标记 `skipped duplicate`（`agent_loop.c:1497`），长文件用 offset/limit 分段读。
`math` 模式更进一步：推导写进工作区根目录的 `derivation.md`，**故意不放在会话里**，
因为会话会被压缩，文件不会（`agent_loop.c:240-254`）。

### 1.6 子 agent 在 Git worktree 里编辑，主进程回滚

`worker_start(kind=edit)` 在独立 Git worktree 里干活，返回 `job_id`；
`worker_diff` 预览这个 worktree 的增量而不碰用户的 index，`worker_integrate` 才落盘。
冲突保留 worktree 和 patch，绝不覆盖用户改动。这是把"多 agent 并行"当成
**版本控制问题**而不是"再起一个 LLM 线程"来解决。

异步作业的语义也写死了：`job_read` 不消耗结果、`job_wait` 最多 30 秒、
`evidence_read` 按字节区间取回被截断的完整输出、`task_finish` 需要工具证据才能报完成。
主循环在未完成作业上真正等待，而不是反复请求模型轮询。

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
shell 用 busybox-w32；Unix 侧 `os_compat.c` 吸收 POSIX 差异（`os_realpath`、`os_run_shell_c`、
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
2. `agent_loop.c` 去重、查权限、需要确认就生成预览并问用户。
3. 写类工具先落 `/undo` 快照（`src/undo.c`，单文件上限 8 MiB，超限记 `toolarge`）。
4. `sandbox_exec.c` 在受限环境里执行 shell。
5. 输出按 `TOOL_OUT_CAP` 截断，完整内容留在 evidence 里供 `evidence_read` 取回。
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

