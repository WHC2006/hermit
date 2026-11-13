# Hermit

> 一个 C11 写的本地 coding agent：单文件二进制、零运行时依赖、内核级沙箱、
> 自带可自证的数学内核与多机协作层。

```bash
make -j$(nproc) && ./hermit          # 4.3 MB 二进制，无 node / python / JVM
```

| | |
|---|---|
| 语言 / 构建 | C11，Make + CMake 双构建；TinyCC 也能编 |
| 代码量 | `src/` + `include/` = 59 个 `.c`、39 个 `.h`、**55,982 行** |
| 产物 | `hermit` **4.27 MiB**；`libcstcore.a` **6.15 MiB**（可嵌入引擎） |
| 外部依赖 | 4 个 C 库，全部 vendor 在树内：cJSON、Monocypher(+Ed25519)、sashidown、tre-regex |
| 工具 | 28 个编译期内置 + 11 个运行期注册（子 agent / 后台作业 / skill / MCP） |
| 测试 | 50 个测试二进制 + 260 题数学评测，`make check` 单条命令全跑 |
| 平台 | Linux(glibc/musl)、macOS、Windows、Android/Termux |

---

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

`calc` 不是把字符串丢给 Python `eval`，而是 `src/math_kernel.c`（4,380 行）里一棵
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

**输入就按人写的样子认**，不为语法分歧多绕一轮：

```
$ ./tools/calc_cli simplify '1/2 x'      → 1/2*x        （不是 1/(2x)）
$ ./tools/calc_cli simplify 'x(x+1)'     → x^2 + x
$ ./tools/calc_cli simplify 'sin 2x'     → sin(2*x)     （不是 sin(2)*x）
$ ./tools/calc_cli simplify '|x-1|'      → abs(x - 1)
$ ./tools/calc_cli simplify '√(x+1)'     → sqrt(x + 1)
$ ./tools/calc_cli simplify 'x²+2π'      → x^2 + 2*pi
```

`x**2`、`x²`、`{…}` 分组、`− × ÷ · ⋅ π √` 都在解析前翻译成内核语法；`log` 就是 `ln`。
没有的一个都不猜：`log10(x)`、`sinh(x)`、`2|x|`、`1 000`、`x!` 一律
`refused:` 并点名原因与可用写法。语法清单也写进了 `calc` 的工具描述，
模型不必靠试错发现。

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
  (5 种协议)              (28 内置 + 动态注册)         (异步作业/证据)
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

## 4. 快速开始

```bash
# 源码增量编译 → ~/.local/bin/hermit（+ cst-agent 软链）
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash

# 预编译包（失败回退源码）
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash -s -- --release

./scripts/bootstrap_linux.sh .        # 在已有检出里
hermit --version                      # hermit 1.1.1
hermit-update                         # 升级
```

第一次用：

```bash
cd ~/my-project && hermit             # TUI；首次会问 provider 和 API key
hermit --web                         # HTTP/SSE 引擎 + 健康页（127.0.0.1:8787）
hermit --headless -p '…'             # 一次性
hermit -M math                       # 推导：每步落 derivation.md 并用 calc 复核
```

三种模式（`/mode` 或 `-M`）：`coding`（默认）、`general`（文档/数据/研究）、
`math`（推导与证明，默认步数预算 80）。

---

## 5. 构建与测试

```bash
make -j$(nproc)          # hermit + libcstcore.a + cst-agent 软链
make -j$(nproc) check    # 50 个测试二进制 + 260 题数学评测
make asan                # ASan + UBSan 全量重编并跑 check
make install-user        # 免 root 装到 ~/.local/bin
make hermit-font         # 烘焙彩色位图字体（Pillow + fonttools）
make CC=tcc check        # TinyCC 也能编过全部测试
```

CMake 同样可用：`cmake -B build && cmake --build build && ctest --test-dir build`。

和别的 agent 对比跑分（同 fixture、同模型、同判分器；默认对 opencode）：

```bash
OPENCODE_BIN=/path/to/opencode scripts/bench_compare.sh
OPENCODE_BIN=… BENCH_MODEL=deepseek-v4-pro scripts/bench_compare.sh mini_calc snake_cpp
```

结果写在 `out/bench-<stamp>/`：`results.tsv` 汇总、`logs/` 每轮完整输出与判分日志、
`ws-*/` 工作区快照（用于复盘改动）。

CI（`.gitea/workflows/ci.yml`）：

1. **TinyCC job** — 用 tcc 编全部并跑 `make check` + `hermit --demo-ctl` + WebUI e2e
   （不需要 API key，回放录制的 SSE 流）；
2. **Linux job** — musl 静态二进制，gcc `-Werror`，x86_64 / x86 / aarch64 三架构，
   aarch64 用 qemu 冒烟；
3. **Windows job** — mingw-w64 UCRT `-Werror`，出 zip + NSIS 安装包。

---

## 6. 目录

```
src/                引擎（agent_loop, llm_*, tools/, sandbox*, session, realm, parliament…）
include/            公共头（cst_agent.h 是主契约）
tests/              50 个测试二进制 + math_eval/ 260 题用例
fixtures/           e2e 任务（每个含 TASK.md + check.sh，判分独立于实现）
scripts/            bootstrap / 打包 / CI / e2e / 跑分矩阵
web/                内建健康页
vendor/             cJSON, Monocypher, sashidown, tre-regex
docs/               契约与平台文档（见下）
```

---

## 7. 文档

| 文档 | 内容 |
|---|---|
| [docs/README.md](docs/README.md) | 索引 |
| [docs/env_openai.md](docs/env_openai.md) | Provider / 模型 / Key / 环境变量 |
| [docs/compat.md](docs/compat.md) | 平台支持与沙箱细节 |
| [docs/parliament.md](docs/parliament.md) | 议会与 Realm 多机协作 |
| [docs/workers.md](docs/workers.md) | 多模型 worker 与编排 |
| [docs/webui.md](docs/webui.md) / [webui-schema.md](docs/webui-schema.md) | `cst-webui/1` 契约 |
| [docs/plugins.md](docs/plugins.md) | Skills / 插件 / MCP |
| [docs/README-windows.md](docs/README-windows.md) · [docs/android.md](docs/android.md) | 平台细节 |
| [MIGRATION.md](MIGRATION.md) | 从 `CST-Agent` 改名迁移 |
| [plan.md](plan.md) | 数学能力路线与验收记录 |
| [docs/review-2026-11.md](docs/review-2026-11.md) | 全项目不足盘点（含未修项） |

---

## 8. 已知边界（诚实版本）

- **无人值守的长任务**仍需盯着：默认 headless 会自动批准，`-A yolo` 更是全放行。
  沙箱管得住文件写，管不住"逻辑上正确但你不想要"的改动。
- **seccomp 路径不是安全边界**：内核在检查后会重新读路径，恶意多线程程序可以换掉它。
  它挡住的是失误，不是攻击（`docs/compat.md` 明说）。
- **Android 上沙箱降级**：只能报 `auto · rules`，不假装有内核隔离。
- **上下文压缩是启发式**：摘要质量取决于压缩用的模型；数学/长链任务请用 `math` 模式
  把推导落到 `derivation.md`。
- **TUI 每帧全窗重绘**，超长会话的滚动仍有优化空间（`docs/review-2026-11.md` D5）。
- **没有内建 GUI**：Web 侧只交付健康页和 API 契约，SPA/桌面客户端由外部按契约实现。

---

兼容：安装后提供 `cst-agent` → `hermit` 软链；环境变量 `HERMIT_*` 优先，仍接受 `CST_*`；
配置目录优先 `~/.config/hermit`，若无则回退 `~/.config/cst-agent`。

提交信息用仓库里的 `.gitmessage`（结尾固定带 `Co-authored-by: hermit`）：
`git config commit.template .gitmessage`。
