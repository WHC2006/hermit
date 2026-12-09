# Hermit

Hermit 是一个用 C11 编写的本地编码代理（coding agent）。它以单个可执行文件分发，
不依赖 Node、Python 或 JVM；同一份引擎提供终端界面、浏览器界面、桌面窗口与
Android 应用四种前端，并能把一份 JSON 界面描述构建成独立、已签名、可安装的 APK。

本文只陈述可以从源码与构建产物复核的事实。设计取舍的论证见
[docs/design.md](docs/design.md)，未修复的缺陷见
[docs/review-2026-11.md](docs/review-2026-11.md)。

```bash
make -j$(nproc) && ./hermit
```

---

## 1. 项目状态

| 项 | 值 |
|---|---|
| 当前版本 | 1.2.18（`include/cst_version.h`） |
| 最近发布 | [v1.2.18](https://git.whcself.xyz/WHC/Hermit/releases/tag/v1.2.18) |
| 仓库 | <https://git.whcself.xyz/WHC/Hermit> |
| 许可证 | Mozilla Public License 2.0（见 [LICENSE](LICENSE)） |
| 成熟度 | 功能完整、主要路径有测试覆盖；已知缺陷按 `docs/review-2026-11.md` 逐条跟踪，其中若干条尚未修复 |

发布产物（每个文件附同名 `.sha256`）：

| 文件 | 平台 | 大小（1.2.18） |
|---|---|---|
| `hermit-<ver>-linux-x86_64.tar.gz` | Linux x86_64（musl 静态链接） | 1.7 MiB |
| `hermit-<ver>-linux-x86.tar.gz` | Linux i686（musl 静态链接） | 1.8 MiB |
| `hermit-<ver>-linux-aarch64.tar.gz` | Linux aarch64（musl 静态链接） | 1.7 MiB |
| `Hermit-<ver>-x86_64.AppImage` | Linux x86_64 桌面应用（WebKitGTK 窗口） | 3.4 MiB |
| `hermit-<ver>-windows-x86_64.zip` | Windows x86_64 便携包（含 busybox-w32） | 1.9 MiB |
| `hermit-<ver>-windows-x86_64-setup.exe` | Windows x86_64 安装包（NSIS） | 1.7 MiB |
| `hermit-<ver>-arm64-v8a.apk` | Android arm64-v8a | 1.5 MiB |

`<ver>` 即当前版本号。每个包都带 `LICENSE`（Windows 包内为 `LICENSE.txt`），
Linux 包另含图标字体与动画帧。

解包后的单个可执行文件为 3,627,976 字节（3.46 MiB），静态链接 curl、ncursesw
与 musl libc。校验方式：

```bash
sha256sum -c hermit-1.2.18-linux-x86_64.tar.gz.sha256
```

---

## 2. 概述

Hermit 在本机运行，通过 OpenAI 兼容接口调用模型，并把当前工作目录作为模型的
操作范围：读文件、写文件、执行命令、检索资料。每一次写操作与命令执行是否放行，
由用户选择的权限模式与操作系统沙箱共同决定，而不是依靠提示词约束。

它是一套完整引擎，不是库、不是云服务，也不是编辑器的插件：模型协议、工具执行、
会话管理、权限判定、沙箱、Web 服务与 APK 构建都在同一个进程内完成。

| 项目 | 数值 | 复核方式 |
|---|---|---|
| 代码规模 | `src/`、`include/` 共 77 个 `.c`、46 个 `.h`，67,840 行 | `cat $(find src -name '*.c') $(find src -name '*.h') include/*.h \| wc -l` |
| 内置工具 | 28 个（编译期静态表），运行期另有子 agent、作业、skill、MCP 注册项 | `src/tools/registry.c` 的 `TOOLS[]` |
| 测试 | 58 个测试二进制，加 311 条数学评测用例，`make check` 一次执行 | `ls tests/*.c`、`tests/math_eval/cases.txt` |
| 外部依赖 | 4 个 C 库，均以源码内置于 `vendor/`：cJSON、Monocypher、sashidown、tre-regex | `ls vendor/` |
| 模型预设 | 8 个 provider、50 条模型元数据规则 | `src/models_builtin.json` |

---

## 3. 架构

### 3.1 执行模型

- **单进程**。模型调用、工具执行与各前端共用一个进程；没有守护进程或辅助二进制。
  例外是需要外部工具时才启动的子进程（`run_shell`），它由沙箱策略约束。
- **多线程**。会话主循环、HTTP/SSE 服务、子 agent、后台作业与锻造构建各自在
  独立线程中运行，通过事件队列与快照同步，前端不直接读引擎内部状态。
- **前端可替换**。TUI、Web UI、`--app` 窗口与 Android 壳都使用同一套事件协议
  `cst-webui/1`（[docs/webui.md](docs/webui.md)），可续接的快照加事件流保证
  刷新页面或断线重连后不丢内容。

### 3.2 沙箱

`sandbox_exec.c` 在 fork 出的子进程中施加限制，agent 自身不进入沙箱：

| 平台 | 机制 |
|---|---|
| Linux 5.13+ | Landlock 原始系统调用（不引入库） |
| Linux 5.5+（无 Landlock，含 Android/WSL） | seccomp user-notify + 手写 BPF 过滤器 |
| macOS | `sandbox_init` Seatbelt profile |
| Windows 10 1903+ | Low-integrity token + Job Object |

可写范围限于工作区、临时目录、`/dev/null`、`/dev/tty`；读取与执行不受限。
能力探测失败时状态栏如实显示 `auto · rules`，不声称存在沙箱。细节见
[docs/compat.md](docs/compat.md)。

### 3.3 工具与权限

工具是一张编译期的静态表（`src/tools/registry.c`），每个条目声明参数 schema、
权限类别（`READ`/`WRITE`/`SHELL`/`NET`/`ASK`/`META`）和可选的预览函数。权限
类别同时决定是否确认、是否写入 `/undo` 快照、能否并发执行，不依赖三套配置。

运行期注册项（子 agent、后台作业、skill、MCP）追加到固定容量数组，以原子计数
发布，读取方不会看到半成品条目。

### 3.4 会话与上下文

会话按目录存放，支持续接（`-c`）、按 id 前缀恢复（`-R`）与迁移（`--migrate-store`）。
上下文接近窗口上限时由 `compact.c` 生成结构化摘要，而不是直接截断；工具的完整
输出保留在 evidence 存储中，模型通过 `evidence_read` 按需取回原文，界面上呈现的
是截断版本。写操作前的文件内容进入 `/undo` 快照，可以按次回滚。

---

## 4. 能力范围

### 4.1 文件与代码

| 工具 | 作用 |
|---|---|
| `read_file` | 带行号区间读取，输出格式固定，便于引用 |
| `write_file` / `edit_file` / `apply_patch` | 整文件写入、精确替换、多文件补丁；写入走临时文件加 `rename` |
| `list_dir` / `glob` / `grep` | 目录树、通配匹配、按内容检索 |
| `move_file` / `delete_file` | 移动（可选重写 import）与删除 |
| `find_refs` / `rename_symbol` | 全仓库符号引用查找与重命名，附带解析检查 |
| `syntax_check` | 调用语言前端做语法检查，批量修改后使用 |
| `todo_write` | 任务清单，跨回合保留 |

### 4.2 执行与验证

`run_shell` 在沙箱内执行命令，支持长任务与资源锁；`parliament_note` 把结论写入
团队上下文。仓库自带 7 个 fixture 任务（`fixtures/`，各含 `TASK.md` 与
`check.sh`），判分脚本独立于实现。

### 4.3 检索

| 工具 | 说明 |
|---|---|
| `web_search` | 默认走 Exa；未配置 Exa key 时回落到 provider 自带搜索 |
| `web_fetch` | 抓取网页正文 |
| `download` | 把文件下载到工作区（上限 128 MB） |
| `read_pdf` | 读取 PDF 文本层 |

Exa key 与对话 provider 解耦，`/exa` 配置时会先实际请求一次再落盘（`0600`），
`/exa set|test|clear` 管理。回复中给出页面正文或 highlights，并要求标明结论
来源的 URL。

### 4.4 数学

`math_kernel.c` 实现精确有理数运算、符号求导与展开、等价判定、一元二次方程
精确求解与定积分，所有结果在返回前反向验证（对积分求导、对方程代入）；无法确认
的输入返回“不支持”，不输出猜测。`math` 模式把每步推导写入工作区的
`derivation.md`，并用 `calc` 工具复核。能力边界与路线记录在 [plan.md](plan.md)。

### 4.5 子 agent 与编排

`worker_start` 启动只读或可编辑的子 agent；`kind=edit` 在独立 Git worktree 中
修改，`worker_diff` 预览增量，`worker_integrate` 才写回工作区，冲突时保留
worktree 与 patch，不覆盖用户已有改动。`--orchestrate` 把编辑与 shell 工作交给
角色 worker。详见 [docs/workers.md](docs/workers.md)。

### 4.6 多机协作

`realm.c`、`peer_auth.c`、`parliament.c`、`discover.c` 支持多台机器共享会话
上下文：密钥由口令派生（磁盘只保存 salt 与公钥），一台机器担任主席，其余加入
席位，后台按 revision 同步，跨网段通过 `peers.json` 直连。协议与命令见
[docs/parliament.md](docs/parliament.md)。

### 4.7 扩展

| 机制 | 说明 |
|---|---|
| Skills | 以 `SKILL.md` 描述的可加载指令集，含内置项 |
| Plugins | 带钩子的扩展目录 |
| MCP | 以子进程方式接入的 Model Context Protocol 服务 |

`/skills`、`/plugins`、`/mcp` 管理，格式见 [docs/plugins.md](docs/plugins.md)。

### 4.8 锻造（forge）

`--forge` 读取一份 JSON spec（屏幕树、状态、动作），与预构建的外壳模板合成，
替换包名与图标，并以内置 RSA 签名器完成 APK Signature Scheme v2 签名，输出
可直接安装的独立应用。ZIP 写入、AXML 清单改写与 PNG 生成均在树内实现，
不依赖 Android SDK。

```bash
scripts/build_shell.sh                       # 外壳模板，仅需一次
hermit --forge --forge-shell dist/forge-shell-arm64-v8a.apk \
       --forge-spec examples/forge/lua-demo.json --forge-install
hermit --forge-list
```

锻造出的应用内嵌 Lua 5.4.7，运行在独立线程并带步数预算；`os`、`io`、`package`、
`debug`、`require` 已移除，状态表是唯一的数据通道。`examples/forge/` 提供
计时器、计算器与 Lua 示例三份 spec。卸载有两条路径：spec 内的
`{"do":"uninstall"}` 调起系统确认框，Web 面板通过 `DELETE /api/forge?sha256=…`
删除构建产物（被 gc root 引用时明确拒绝）。完整字段见 [docs/forge.md](docs/forge.md)。

---

## 5. 模型与 provider

内置预设覆盖 `minimax`（默认）、`deepseek`、`kimi`、`kimi-code`、`openai`、
`gemini`、`teamorouter`、`tokenhub`；`google` 等别名指向 `gemini`，腾讯云
别名指向 `tokenhub`。切换 provider 只改变 base URL 与默认模型；自定义 provider
与模型元数据写入 `<config>/models.json`，优先级高于内置表。Tokenhub 会从
`/models` 拉取可用模型，`--list-models` 打印三处来源的合并结果。

模型协议层（`llm_openai.c`）适配四种交互方式：原生 `tools[]`、增量参数、
纯文本定界与 XML；429 与 TPM 限流由 `llm_retry.c` 处理。环境变量与 provider
细节见 [docs/env_openai.md](docs/env_openai.md)。

---

## 6. 安全与数据流

- **只在本机运行**。引擎不向外提供服务；`--web` 默认监听 `127.0.0.1:8787`，
  绑定非回环地址时强制要求 token。
- **密钥**。API key 保存在 `~/.config/hermit/credentials`（权限 `0600`），
  `-k` 传入的 key 只用于本次运行。
- **外发内容**。请求只包含会话内容、工具结果与系统提示；`web_search`、
  `web_fetch`、`download` 会把查询词或 URL 发给第三方服务（Exa、目标站点），
  与对话 provider 是两条独立通道。
- **写入**。写文件通过临时文件加 `rename`；批量补丁在失败时报告已写入的部分。
- **边界说明**。沙箱限制的是文件写入与命令执行的范围，不判断改动是否符合意图；
  `--headless` 默认自动批准，`-A yolo` 全部放行。

---

## 7. 前端

| 端 | 入口 | 说明 |
|---|---|---|
| 终端 | `hermit` | 全屏 TUI，带命令面板、历史、文本选择与剪贴板 |
| 浏览器 | `hermit --web` | 内建 HTTP/SSE 服务，前端无构建步骤（`web/`） |
| 桌面窗口 | `hermit --app`、AppImage、Windows exe | WebKitGTK 2 或 WebView2 承载同一页面，窗口关闭即退出进程 |
| Android | 启动器图标 | 进程内 WebView + JNI 桥，不监听端口，无子进程 |

`--app` 依赖系统 WebView 组件，不随包分发：Linux 需要 GTK 3 与
webkit2gtk-4.1/4.0，Windows 需要 WebView2 运行时。缺少组件时构建出的二进制会
说明情况并建议改用 `--web`（见 [docs/desktop.md](docs/desktop.md)）。

---

## 8. 构建与测试

```bash
make -j$(nproc)          # hermit + libcstcore.a + cst-agent 软链
make check               # 58 个测试二进制 + 311 条数学评测
make asan                # ASan + UBSan 全量重编后执行 check
make install-user        # 免 root 安装至 ~/.local/bin
```

CMake 等价入口：`cmake -B build && cmake --build build && ctest --test-dir build`。
Windows 交叉构建用 `scripts/ci_windows_cross.sh`，Android APK 用
`scripts/build_apk.sh [--install] [--abi arm64-v8a|x86_64]`，四个端的产线见
[docs/packaging.md](docs/packaging.md)。

源码安装（含依赖检测与增量编译）：

```bash
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash
hermit-update            # 后续升级
```

### 测试覆盖方式

- 单元测试覆盖工具、补丁、沙箱、会话往返、SSE 解码、模型注册、锻造（含 Lua）、
  Realm 与 peer 握手、TUI 文本选择等；`tests/math_eval/cases.txt` 断言数学内核
  能决定与**不能**决定的输入。
- `scripts/e2e_webui*.sh` / `.py` 以真实 HTTP 客户端驱动 Web 引擎，覆盖事件流、
  快照续接与挂起问题。
- `scripts/bench_compare.sh` 与 `bench/` 对比同类工具，样本较小，结论仅作参考。

---

## 9. 平台支持

| 平台 | 状态 | 说明 |
|---|---|---|
| Linux glibc | 完整支持 | 开发与 CI 主平台，含 `--app` 原生窗口 |
| Linux musl | 完整支持 | 静态发布包（x86_64 / x86 / aarch64）；无 GTK 工具链，`--app` 给出提示 |
| macOS | 支持 | Seatbelt 沙箱；未纳入本项目的发布产线 |
| Windows 10/11 | 支持 | 便携包与 NSIS 安装包；low-integrity 沙箱；busybox-w32 提供 shell |
| Android | 支持 | APK（arm64-v8a / x86_64），进程内运行；也可在 Termux 中使用 |
| 其它 POSIX | 尽力支持 | 无沙箱时以规则模式运行并明确标注 |

---

## 10. 目录结构

```
src/                引擎（agent_loop、llm_*、tools/、sandbox*、session、realm 等）
include/            公共头文件（cst_agent.h 为主契约）
tests/              58 个测试二进制，math_eval/ 为 311 条评测用例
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

## 11. 文档

| 文档 | 内容 |
|---|---|
| [docs/README.md](docs/README.md) | 索引 |
| [docs/design.md](docs/design.md) | 设计取向与取舍论证 |
| [docs/env_openai.md](docs/env_openai.md) | Provider、模型、密钥与环境变量 |
| [docs/compat.md](docs/compat.md) | 平台支持与沙箱细节 |
| [docs/forge.md](docs/forge.md) | spec 格式、外壳模板、签名、Lua 动作 |
| [docs/webui.md](docs/webui.md) | `cst-webui/1` 契约与全部 API |
| [docs/webui-schema.md](docs/webui-schema.md) | 事件与消息字段速查 |
| [docs/parliament.md](docs/parliament.md) | 议会与 Realm 多机协作 |
| [docs/workers.md](docs/workers.md) | 子 agent 与编排 |
| [docs/plugins.md](docs/plugins.md) | Skills、插件与 MCP |
| [docs/desktop.md](docs/desktop.md) | 桌面端、构建探测、应用菜单 |
| [docs/packaging.md](docs/packaging.md) | 四个端的打包产线 |
| [docs/android.md](docs/android.md) | Android 构建与设备侧运行 |
| [docs/README-windows.md](docs/README-windows.md) | Windows 安装与自检 |
| [docs/windows_selftest.md](docs/windows_selftest.md) | Windows 自检项 |
| [docs/demo-network.md](docs/demo-network.md) | 网络功能的演示脚本 |
| [MIGRATION.md](MIGRATION.md) | 配置与存储路径的迁移说明 |
| [plan.md](plan.md) | 数学能力路线与验收记录 |
| [docs/review-2026-11.md](docs/review-2026-11.md) | 全项目不足盘点（含未修项） |

---

## 12. 已知限制

- **依赖外部模型**。模型质量决定任务结果；引擎只保证工具执行、上下文管理与
  权限判定是确定性的。断网或 provider 故障时不可用。
- **沙箱不等于审查**。沙箱限定文件写入与命令执行的范围，不判断改动是否符合
  任务意图；`--headless` 与 `-A yolo` 会跳过确认。
- **数学内核覆盖有限**。精确有理数、多项式、单变量微积分与方程；多元、级数、
  特殊函数不在范围内，会明确返回不支持。
- **锻造应用为数据驱动**。界面由 spec 描述，Lua 只能读写状态，无法访问视图树、
  文件系统或网络；外观能力受外壳模板约束。
- **Windows 与 Android 产物需交叉工具链**。Windows 用 mingw-w64 与 NSIS，
  Android 用 NDK 与 build-tools，均不在本机默认环境中。
- **跑分样本较小**。`bench/` 只覆盖少量 fixture，结果不构成普遍结论。
- **已知缺陷未全部修复**。`docs/review-2026-11.md` 列出数据安全、上下文、
  权限与测试覆盖方面的问题，修复状态以该文为准。
- **测试在单机环境验证**。CI 覆盖 Linux 构建与单元测试；Windows、macOS 与
  真机验证依赖维护者手工执行。

---

## 13. 许可与反馈

Hermit 以 [Mozilla Public License 2.0](LICENSE) 发布。要点：

- **按文件生效的弱著佐权**。修改过的 MPL 覆盖文件在分发时必须继续以 MPL-2.0
  提供源码；未修改的文件与新增文件不受此约束。
- **可用于更大的作品**。MPL 允许与采用其它许可证的代码组合成一个程序，组合
  程序整体可以按其它条款分发，但 MPL 覆盖部分仍受 MPL 约束。
- **分发二进制即需提供源码**。发布构建、APK 或安装包时，须同时提供对应源码，
  本仓库的 tag 即可满足这一条（发布资产与源码 tag 一一对应）。
- **商标与专利**。许可证不授予项目名称与图标的使用权；贡献者就其必要专利授予
  许可，该许可随许可证终止而失效。
- **提交贡献**。向本仓库提交补丁即表示同意按 MPL-2.0 授权该贡献（inbound =
  outbound）。

### 第三方组件

项目源码树内含以下第三方代码，各自保留原许可证，MPL-2.0 不覆盖它们：

| 组件 | 位置 | 许可证 |
|---|---|---|
| cJSON | `vendor/cjson` | MIT |
| Monocypher | `vendor/monocypher` | BSD-2-Clause 或 CC0（二选一） |
| musl 正则（tre 派生） | `vendor/tre-regex` | MIT |
| Lua 5.4.7 | `third_party/lua` | MIT |
| sashidown | `vendor/sashidown` | 维护者的独立项目，随仓库内嵌；树内未附独立许可证文件 |

Windows 包另附 `LICENSE.WebView2.txt` 与 `LICENSE.busybox`，对应 WebView2 运行时
加载器与 busybox-w32。

### 反馈

缺陷与功能请求提交到 <https://git.whcself.xyz/WHC/Hermit/issues>。安全相关问题请
勿在公开 issue 中披露细节。

---

## 附：一分钟上手

```bash
cd ~/my-project
hermit                    # TUI；首次启动时询问 provider 与 API key
hermit --web              # 浏览器界面，127.0.0.1:8787
hermit --headless -p '修复这个构建失败'    # 单次执行，输出到 stdout
hermit -M math            # 推导模式：每步写入 derivation.md 并由 calc 复核
hermit --app              # 原生窗口（需要系统 WebView 组件）
```

模式通过 `/mode` 或 `-M` 切换：`coding`（默认）、`general`（文档、数据、研究）、
`math`（推导与证明）。配置与密钥位于 `~/.config/hermit/`（遵循 XDG）。
