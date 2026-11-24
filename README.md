# Hermit

一个用 C11 写的本地 coding agent：单个二进制、无运行时依赖、内核级沙箱，
可在终端（TUI）、浏览器（Web UI）和手机上（Android）运行，并能把对话里
描述的界面直接锻造（forge）成可安装的独立 APK。

```bash
make -j$(nproc) && ./hermit          # 4.3 MB 二进制，不需要 node / python / JVM
```

---

## 这是什么

Hermit 是一个在本地运行的 AI agent 程序。它把模型（OpenAI 兼容接口）接到你
的工作目录上，让模型能读文件、改文件、跑命令、查资料，并在每一步之前按你设的
权限策略决定是否需要你确认。

它不是库、不是云服务、也不是某个编辑器的插件，而是一个能独立运行的可执行文件。

| | |
|---|---|
| 语言 / 构建 | C11；Make 与 CMake 双构建，TinyCC 也能编 |
| 代码量 | `src/` + `include/` = 59 个 `.c`、39 个 `.h`、约 56,000 行 |
| 产物 | `hermit` 约 4.3 MiB；`libcstcore.a` 约 6.2 MiB（嵌入用的静态库） |
| 外部依赖 | 4 个 C 库，全部 vendor 在树内：cJSON、Monocypher、sashidown、一个正则库 |
| 工具 | 28 个编译期内置 + 运行期注册（子 agent、后台作业、skill、MCP） |
| 测试 | 57 个测试二进制 + 260 题数学评测，`make check` 一条命令全跑 |
| 平台 | Linux（glibc / musl）、macOS、Windows、Android（APK 与 Termux） |

---

## 我们做了什么

按能力分，每条都对应代码里的具体实现。

### 一个可执行文件跑完整套 agent

核心引擎（模型调用、工具执行、会话、权限、沙箱）全部在一个二进制里。模型协议
支持 OpenAI `tools[]`、增量参数、纯文本定界协议和 XML 协议四种，通过
`llm_openai.c` 统一适配；429 / TPM 限流在 `llm_retry.c` 里重试。

### 内核级沙箱

写文件和执行命令走 `sandbox_exec.c`，在 Linux 上用 Landlock + seccomp，
macOS 用 seatbelt，Windows 用 low-integrity token。沙箱是默认开启的，不是
提示模型"请小心"。

### 内置数学内核，并且会自证

`math_kernel.c` 实现了精确有理数运算、符号求导、二次方程求解和定积分。
每次结果都会**反向验证**（求导验证积分、代入验证方程），验证不过就返回
"做不到"而不是给一个可能错的答案。`math` 模式下每一步推导写进工作区的
`derivation.md`，并用 `calc` 工具复核。

### 会话压缩是一等机制

上下文接近上限时，`compact.c` 按结构化摘要压缩历史，而不是简单截断。
工具的完整输出留在 evidence 里，用 `evidence_read` 按字节区间取回，模型看到的
是截断版、需要时可以要回原文。

### 子 agent 在 Git worktree 里编辑

`worker_start(kind=edit)` 在独立 worktree 里干活，`worker_diff` 预览增量，
`worker_integrate` 才落盘。冲突时保留 worktree 和 patch，不覆盖用户改动。

### 多机协作

`realm.c` / `peer_auth.c` / `parliament.c` / `discover.c` 实现多台机器之间
的会话共享：密码派生密钥（磁盘只存 salt 和公钥），一台当主席、其余加入席位，
后台按 revision 同步，跨网段用 `peers.json` 直连。

### 三种前端，一个引擎

TUI（`tui.c`）、Web UI（`--web`，内建 HTTP/SSE 服务）和 Android 壳共用同一个
`libcstcore.a`，事件协议是同一套 `cst-webui/1`。

### 锻造：把界面描述变成真 APK

`--forge` 读一份 JSON spec（屏幕树 + 状态 + 动作），把它和预先构建好的
外壳模板（`scripts/build_shell.sh` 产出）合成、改包名、换图标、**用内置 RSA
签名器签上 APK Signature Scheme v2**，产出一个能直接安装的独立应用。

签名、ZIP 写入、AXML 二进制清单改写、PNG 生成都是树内自己实现的，没有依赖
Android SDK 的构建工具链。

**1.2.1 新增：锻造出的应用内嵌 Lua 5.4.7。** spec 里可以写

```json
{"do":"lua","key":"sum","code":"return tonumber(state.a) + tonumber(state.b)"}
```

或返回一张表一次写多个状态键：

```json
{"do":"lua","code":"return {total = #state.items * 10, label = '合计'}"}
```

Lua 在独立线程上跑，带步数预算（超预算报错而不是卡死 UI），
`os` / `io` / `package` / `debug` / `require` 全部摘除，每次调用一个全新解释器。
状态是唯一通道：进去是 `state` 表，出来是返回值。

### 锻造应用可以删掉

两条路，都实现了并已在真机验证：

- **应用内**：spec 里加 `{"do":"uninstall"}`，点它会调起系统的卸载确认框
  （静默自删在 Android 上不存在，也不应该是原语）。
- **Web UI**：锻造面板每行有「删除」按钮，调 `DELETE /api/forge?sha256=…`
  删掉 store 里的构建产物。被 gc root 钉住的会明确拒绝，而不是悄悄解钉。

---

## 怎么用

### 安装

```bash
# 源码增量编译 → ~/.local/bin/hermit（含 cst-agent 软链）
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash

# 优先用预编译包，失败回退源码
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash -s -- --release
```

在已有检出里：

```bash
./scripts/bootstrap_linux.sh .
hermit --version      # hermit 1.2.5
hermit-update         # 升级
```

### 日常使用

```bash
cd ~/my-project && hermit             # TUI；首次会问 provider 和 API key
hermit --web                          # 浏览器界面，127.0.0.1:8787
hermit --headless -p '修一下这个 bug'  # 一次性，输出到 stdout
hermit -M math                        # 推导模式：每步落 derivation.md 并用 calc 复核
```

三种模式用 `/mode` 或 `-M` 切换：`coding`（默认）、`general`（文档/数据/研究）、
`math`（推导与证明）。

配置和密钥在 `~/.hermit/`。环境变量（`HERMIT_*` 与旧的 `CST_*` 都认）见
[docs/env_openai.md](docs/env_openai.md)。

### 锻造一个应用

```bash
# 1. 构建外壳模板（只需一次，或用 scripts/build_apk.sh 时自动构建）
scripts/build_shell.sh

# 2. 从一个 spec 锻造
hermit --forge --forge-shell dist/forge-shell-arm64-v8a.apk \
       --forge-spec examples/forge/lua-demo.json \
       --forge-install          # 顺便用 adb 装上

# 3. 看锻造出了什么
hermit --forge-list
```

三份可以直接改的例子在 `examples/forge/`：`timer.json`（计时器）、
`calculator.json`（计算器）、`lua-demo.json`（Lua 计算 + 表格 + 卸载按钮）。

spec 的完整字段见 [docs/forge.md](docs/forge.md)。

### 在手机上锻造

安装 `dist/hermit-1.2.5-arm64-v8a.apk`。手机上没有 adb、没有 `dist/` 目录，
所以外壳模板作为 asset 打在 APK 里，首次启动时解到私有目录；安装走 Android 的
`PackageInstaller` 会话，会弹系统确认框。

Web UI 的锻造面板能写 spec、构建、安装，也能删除已经构建的产物。

### 构建与测试

```bash
make -j$(nproc)          # hermit + libcstcore.a + cst-agent 软链
make check               # 57 个测试二进制 + 260 题数学评测
make asan                # ASan + UBSan 全量重编后跑 check
make install-user        # 免 root 装到 ~/.local/bin
make CC=tcc check        # TinyCC 也能编过
```

CMake 同样可用：`cmake -B build && cmake --build build && ctest --test-dir build`。

Android APK：`scripts/build_apk.sh [--install] [--abi arm64-v8a|x86_64]`。

---

## 平台与依赖

| 平台 | 状态 | 说明 |
|---|---|---|
| Linux glibc | 完整 | 开发与 CI 主平台 |
| Linux musl | 完整 | 静态发布包（x86_64 / x86 / aarch64） |
| macOS | 完整 | sandbox-exec（seatbelt），Homebrew 的 curl/ncurses |
| Windows | 完整 | mingw-w64 UCRT，busybox-w32，NSIS 安装包 |
| Android APK | 完整 | arm64-v8a / x86_64，内建 Web UI 与锻造 |
| Termux | 完整 | `scripts/bootstrap_termux.sh` |

发布产物：`dist/cst-agent-<ver>-linux-<arch>.tar.gz`、
`dist/cst-agent-<ver>-windows-x86_64.zip`、`dist/hermit-<ver>-<abi>.apk`、
`dist/Hermit-<ver>-x86_64.AppImage`。

---

## 目录

```
src/                引擎（agent_loop、llm_*、tools/、sandbox*、session、realm…）
include/            公共头（cst_agent.h 是主契约）
tests/              57 个测试二进制 + math_eval/ 260 题用例
fixtures/           e2e 任务（每个含 TASK.md + check.sh，判分独立于实现）
scripts/            bootstrap / 打包 / CI / e2e / 跑分
web/                内建 Web 前端（无构建步骤）
app/shell/          锻造应用的外壳（渲染器 + Lua JNI 桥）
app/android/        Android 主程序的 JNI 桥与 Activity
third_party/lua/    vendored Lua 5.4.7（只给锻造出的应用）
vendor/             cJSON, Monocypher, sashidown, tre-regex
docs/               契约与平台文档
examples/forge/     可直接锻造的 spec 例子
```

---

## 文档

| 文档 | 内容 |
|---|---|
| [docs/README.md](docs/README.md) | 索引 |
| [docs/design.md](docs/design.md) | 设计取向与取舍论证（较长的版本） |
| [docs/env_openai.md](docs/env_openai.md) | Provider / 模型 / Key / 环境变量 |
| [docs/compat.md](docs/compat.md) | 平台支持与沙箱细节 |
| [docs/forge.md](docs/forge.md) | 锻造：spec 格式、shell 模板、签名、Lua 动作 |
| [docs/webui.md](docs/webui.md) | `cst-webui/1` 契约与全部 API |
| [docs/parliament.md](docs/parliament.md) | 议会与 Realm 多机协作 |
| [docs/workers.md](docs/workers.md) | 多模型 worker 与编排 |
| [docs/plugins.md](docs/plugins.md) | Skills / 插件 / MCP |
| [docs/packaging.md](docs/packaging.md) | AppImage / APK 的构建与真机验证 |
| [docs/android.md](docs/android.md) · [docs/README-windows.md](docs/README-windows.md) | 平台细节 |
| [plan.md](plan.md) | 数学能力路线与验收记录 |
| [docs/review-2026-11.md](docs/review-2026-11.md) | 不足盘点（含未修项） |

---

## 已知边界

- **无人值守的长任务需要盯着**：`--headless` 默认自动批准，`-A yolo` 全放行。
  沙箱管得住文件写，管不住"逻辑上正确但你不想要"的改动。
- **数学内核覆盖有限**：精确有理数、多项式、单变量微积分和方程。多元、
  级数、特殊函数不在范围内，会明确返回不支持。
- **锻造出的应用是数据驱动的**：界面由 spec 描述，Lua 只能读写状态，
  不能碰视图树、文件或网络。
- **Windows 交叉构建**需要 mingw-w64 工具链；CI 里有专用 job。
- **跑分对比**只覆盖 6 个 fixture，样本小，脚本与结果在 `scripts/bench_compare.sh`。

## 许可

见 [LICENSE](LICENSE)。
