# Hermit

Hermit 是一个以 C11 实现的本地 coding agent。它以单个可执行文件分发，不依赖
Node、Python 或 JVM 等运行时，提供终端（TUI）、浏览器（Web UI）与 Android 三种
前端；此外可以将一段 JSON 界面描述锻造（forge）为独立、已签名、可安装的 APK。

```bash
make -j$(nproc) && ./hermit
```

---

## 概述

Hermit 在本机运行，通过 OpenAI 兼容接口连接模型，并把当前工作目录作为模型的
操作范围：读文件、写文件、执行命令、检索资料。每一步操作是否放行，由用户设定的
权限策略决定。

它的形态是一个独立进程，不是库、不是云服务，也不是编辑器的插件。

| 项目 | 说明 |
|---|---|
| 语言 / 构建 | C11；Make 与 CMake 双构建，亦可由 TinyCC 编译 |
| 代码规模 | `src/` 与 `include/` 合计 75 个 `.c`、44 个 `.h`，约 65,700 行 |
| 产物 | `hermit` 可执行文件（静态链接的发布构建约 3.3 MiB）；`libcstcore.a` 约 6.3 MiB |
| 外部依赖 | 4 个 C 库，均以源码形式内置于 `vendor/`：cJSON、Monocypher、sashidown、tre-regex |
| 内置工具 | 28 个，另有运行期注册的子 agent、后台作业、skill 与 MCP 通道 |
| 测试 | 58 个测试二进制，加 260 条数学评测用例，`make check` 一次执行 |
| 支持平台 | Linux（glibc / musl）、macOS、Windows、Android（APK 与 Termux） |

---

## 设计要点

以下各项均对应源码中的具体实现，可对照章节末尾的模块名查阅。

### 单一可执行文件的完整引擎

模型调用、工具执行、会话管理、权限判定与沙箱均编译进同一个二进制。模型协议层
（`llm_openai.c`）统一适配 OpenAI `tools[]`、增量参数、纯文本定界与 XML 四种
交互方式；限流与重试（429 / TPM）由 `llm_retry.c` 处理。

内置 provider 预设覆盖 `minimax`（默认）、`deepseek`、`kimi`、`kimi-code`、
`openai`、`gemini`、`teamorouter` 与 `tokenhub`。其中 `gemini` 走 Google 官方的
OpenAI 兼容端点，接受 `google` 别名；切换 provider 只需改变 base URL 与默认模型。
自定义 provider 与模型元数据写在 `<config>/models.json`，优先级高于内置表。

### 内核级沙箱

文件写入与命令执行经 `sandbox_exec.c` 实施限制：Linux 使用 Landlock 与 seccomp，
macOS 使用 seatbelt（sandbox-exec），Windows 使用 low-integrity token。沙箱默认
开启，属于强制机制，而非对模型的提示约束。

### Exa 联网搜索

`web_search` 默认走 **Exa**（`exa.c`）：一个神经检索 key 与对话 provider 解耦，
`/exa` 配置（粘贴后先真打一次 API 验证再落盘，0600），`/exa status|test|clear`
管理。回复里给的是页面 highlights 或正文（`include_content=true`，每页最多 2400
字符），比 provider 自带的搜索片段更适合引用。没有 Exa key 时行为不变，回落到
Kimi/DeepSeek 的官方搜索；其它 provider 下会明确报出两条修复路径。系统提示词另
写明何时该搜（版本、变更日志、拿不准的 API/报错、训练期之后的事实）、一次好查询
优于多次，以及必须标明每条结论来自哪个 URL。

### 可自证的数学内核

`math_kernel.c` 实现精确有理数运算、符号求导、一元二次方程求解与定积分。结果在
返回前经过反向验证（对积分求导、对方程代入），验证不通过时明确返回"不支持"，
不输出未经确认的答案。`math` 模式下每步推导写入工作区的 `derivation.md`，并由
`calc` 工具复核。

### 会话压缩与证据留存

上下文接近上限时，`compact.c` 以结构化摘要压缩历史，而非直接截断。工具的完整
输出保留在 evidence 存储中，模型通过 `evidence_read` 按字节区间取回；上下文中
呈现的是截断版本，需要时再取原文。

### 子 agent 的隔离编辑

`worker_start(kind=edit)` 在独立的 Git worktree 中执行修改，`worker_diff` 用于
预览增量，`worker_integrate` 才写入工作区。发生冲突时保留 worktree 与 patch，
不覆盖用户已有的改动。

### 多机协作

`realm.c`、`peer_auth.c`、`parliament.c` 与 `discover.c` 实现多台机器间的会话
共享：密钥由口令派生（磁盘仅保存 salt 与公钥），一台机器担任主席，其余加入席位，
后台按 revision 同步，跨网段通过 `peers.json` 直连。

### 三种前端，同一引擎

TUI（`tui.c`）、Web UI（`--web`，内建 HTTP/SSE 服务）与 Android 壳共用
`libcstcore.a`，事件协议统一为 `cst-webui/1`。

### 锻造：将界面描述构建为 APK

`--forge` 读取一份 JSON spec（屏幕树、状态与动作），与预构建的外壳模板
（由 `scripts/build_shell.sh` 产出）合成，修改包名与图标，并以内置 RSA 签名器
完成 APK Signature Scheme v2 签名，输出可直接安装的独立应用。

ZIP 写入、AXML 二进制清单改写与 PNG 生成均在树内实现，不依赖 Android SDK 的
构建工具链。

自 1.2.1 起，锻造出的应用内嵌 Lua 5.4.7。spec 中可以这样写：

```json
{"do":"lua","key":"sum","code":"return tonumber(state.a) + tonumber(state.b)"}
```

也可以返回一张表，一次写入多个状态键：

```json
{"do":"lua","code":"return {total = #state.items * 10, label = '合计'}"}
```

Lua 运行在独立线程，带步数预算（超出预算报错而非阻塞界面），
`os`、`io`、`package`、`debug`、`require` 均被移除，每次调用使用全新的解释器。
状态是唯一的数据通道：输入为 `state` 表，输出为返回值。

### 锻造应用的卸载

已实现并在真机验证两条路径：

- **应用内**：spec 中加入 `{"do":"uninstall"}`，点击后调起系统卸载确认框。
  Android 不提供静默自删，本实现也不将其作为原语。
- **Web UI**：锻造面板逐行提供「删除」按钮，调用
  `DELETE /api/forge?sha256=…` 删除 store 中的构建产物；被 gc root 引用的产物
  会被明确拒绝，而不是隐式解除引用。

---

## 使用

### 安装

```bash
# 源码增量编译至 ~/.local/bin/hermit（含 cst-agent 软链）
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash

# 优先使用预编译包，失败时回退到源码编译
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash -s -- --release
```

在已有检出中：

```bash
./scripts/bootstrap_linux.sh .
hermit --version      # hermit 1.2.8
hermit-update         # 升级
```

### 日常使用

```bash
cd ~/my-project && hermit             # TUI；首次启动时询问 provider 与 API key
hermit --web                          # 浏览器界面，127.0.0.1:8787
hermit --headless -p '修复这个构建失败'  # 单次执行，输出到 stdout
hermit -M math                        # 推导模式：每步写入 derivation.md，并用 calc 复核
```

三种模式通过 `/mode` 或 `-M` 切换：`coding`（默认）、`general`（文档、数据、
研究）、`math`（推导与证明）。

配置与密钥位于 `~/.config/hermit/`（遵循 XDG；旧路径 `~/.config/cst-agent/`
在 `hermit/` 不存在时回落到使用）。环境变量（`HERMIT_*` 与 `CST_*` 均可）见
[docs/env_openai.md](docs/env_openai.md)。

### 锻造一个应用

```bash
# 1. 构建外壳模板（仅需一次；scripts/build_apk.sh 也会自动构建）
scripts/build_shell.sh

# 2. 由 spec 锻造
hermit --forge --forge-shell dist/forge-shell-arm64-v8a.apk \
       --forge-spec examples/forge/lua-demo.json \
       --forge-install          # 可选：通过 adb 安装

# 3. 查看构建结果
hermit --forge-list
```

`examples/forge/` 提供三份可直接修改的示例：`timer.json`（计时器）、
`calculator.json`（计算器）、`lua-demo.json`（Lua 计算、表格与卸载按钮）。

spec 的完整字段见 [docs/forge.md](docs/forge.md)。

### 在手机上锻造

安装 `dist/hermit-1.2.8-arm64-v8a.apk`。手机环境没有 adb，也没有 `dist/`
目录，因此外壳模板作为 asset 打包在 APK 内，首次启动时解压到私有目录；安装通过
Android 的 `PackageInstaller` 会话完成，会弹出系统确认框。

Web UI 的锻造面板支持编写 spec、构建、安装，以及删除已构建的产物。

### 构建与测试

```bash
make -j$(nproc)          # hermit + libcstcore.a + cst-agent 软链
make check               # 57 个测试二进制 + 260 条数学评测
make asan                # ASan + UBSan 全量重编后执行 check
make install-user        # 免 root 安装至 ~/.local/bin
make CC=tcc check        # 验证 TinyCC 亦可编译
```

CMake 同样可用：`cmake -B build && cmake --build build && ctest --test-dir build`。

Android APK：`scripts/build_apk.sh [--install] [--abi arm64-v8a|x86_64]`。

---

## 平台与依赖

| 平台 | 状态 | 说明 |
|---|---|---|
| Linux glibc | 完整支持 | 开发与 CI 主平台，含 `--app` 原生窗口（WebKitGTK 2） |
| Linux musl | 完整支持 | 静态发布包（x86_64 / x86 / aarch64）；无 GUI 工具链，`--app` 为提示 |
| macOS | 完整支持 | sandbox-exec（seatbelt），Homebrew 提供的 curl 与 ncurses |
| Windows | 完整支持 | mingw-w64 UCRT，busybox-w32，`--app` 原生窗口（WebView2），NSIS 安装包 |
| Android APK | 完整支持 | arm64-v8a / x86_64，内建 Web UI 与锻造功能 |
| Termux | 完整支持 | `scripts/bootstrap_termux.sh` |

发布产物：`dist/hermit-<ver>-linux-<arch>.tar.gz`、
`dist/hermit-<ver>-windows-x86_64.zip`（另有同内容的 `-setup.exe` 安装包）、
`dist/hermit-<ver>-<abi>.apk`、`dist/Hermit-<ver>-x86_64.AppImage`。
Linux 包另附一份 `cst-agent-*` 同名别名，供仍按旧名取包的脚本使用。

四个端各有自己的 app 形态，除 TUI 外都是**双击即用的图形应用**：

| 端 | app 入口 | 窗口 |
|---|---|---|
| Linux | AppImage 桌面项 / `hermit --app` | WebKitGTK 2（系统组件，不打包） |
| Windows | 开始菜单 / `hermit.exe --app` | WebView2（Edge，系统组件） |
| Android | 启动器图标 | 进程内 WebView + JNI 桥 |

窗口里跑的还是 `hermit --web` 那套 `cst-webui/1`，只是监听 127.0.0.1 的随机
端口；关掉窗口进程就退出，不留后台。Linux 静态包没有 GTK 工具链，`--app`
会说明并建议 `--web`。

---

## 目录结构

```
src/                引擎（agent_loop、llm_*、tools/、sandbox*、session、realm 等）
include/            公共头文件（cst_agent.h 为主契约）
tests/              58 个测试二进制，math_eval/ 为 260 条评测用例
fixtures/           e2e 任务（各含 TASK.md 与 check.sh，判分独立于实现）
scripts/            bootstrap、打包、CI、e2e 与跑分脚本
web/                内建 Web 前端（无构建步骤）
app/shell/          锻造应用外壳（渲染器与 Lua JNI 桥）
app/android/        Android 主程序的 JNI 桥与 Activity
third_party/lua/    内置 Lua 5.4.7（仅用于锻造出的应用）
vendor/             cJSON、Monocypher、sashidown、tre-regex
docs/               契约与平台文档
examples/forge/     可直接锻造的 spec 示例
```

---

## 文档

| 文档 | 内容 |
|---|---|
| [docs/README.md](docs/README.md) | 索引 |
| [docs/design.md](docs/design.md) | 设计取向与取舍论证（完整版本） |
| [docs/env_openai.md](docs/env_openai.md) | Provider、模型、密钥与环境变量 |
| [docs/compat.md](docs/compat.md) | 平台支持与沙箱细节 |
| [docs/forge.md](docs/forge.md) | 锻造：spec 格式、外壳模板、签名、Lua 动作 |
| [docs/webui.md](docs/webui.md) | `cst-webui/1` 契约与全部 API |
| [docs/parliament.md](docs/parliament.md) | 议会与 Realm 多机协作 |
| [docs/workers.md](docs/workers.md) | 多模型 worker 与编排 |
| [docs/plugins.md](docs/plugins.md) | Skills、插件与 MCP |
| [docs/desktop.md](docs/desktop.md) | 桌面端：`--app` 原生窗口、构建探测、应用菜单 |
| [docs/packaging.md](docs/packaging.md) | 四个端的打包产线（AppImage / zip / tar.gz / APK） |
| [docs/android.md](docs/android.md) · [docs/README-windows.md](docs/README-windows.md) | 平台细节 |
| [plan.md](plan.md) | 数学能力路线与验收记录 |
| [docs/review-2026-11.md](docs/review-2026-11.md) | 不足盘点（含未修项） |

---

## 已知限制

- **无人值守的长任务仍需监督**：`--headless` 默认自动批准，`-A yolo` 全部放行。
  沙箱约束文件写入，但不判断改动在意图上是否符合预期。
- **数学内核覆盖范围有限**：精确有理数、多项式、单变量微积分与方程。多元、
  级数与特殊函数不在范围内，相关请求会明确返回不支持。
- **锻造应用为数据驱动**：界面由 spec 描述，Lua 只能读写状态，无法访问视图树、
  文件系统或网络。
- **Windows 交叉构建**需要 mingw-w64 工具链；CI 中有独立 job。
- **跑分对比样本较小**：仅覆盖 6 个 fixture，脚本与结果见 `scripts/bench_compare.sh`。
