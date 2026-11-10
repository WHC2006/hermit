# Hermit

> **仓库已更名。** 规范地址：[WHC/Hermit](https://git.whcself.xyz/WHC/Hermit)。  
> 本仓库 `CST-agent` 仅作迁移兼容入口。换远程：`./scripts/migrate_remote_to_hermit.sh`  
> 完整步骤：[MIGRATION.md](MIGRATION.md)。

本地 **极简 TUI** coding agent（原 CST-Agent）：在工作区里读改文件、跑命令、管会话。
C11 实现，OpenAI 兼容网关（DeepSeek / Kimi / MiniMax / OpenAI 等）。

本仓交付：`hermit` CLI/TUI、`libcstcore`、可替换 plugins/MCP/skills，以及 `hermit --web` 提供的 HTTP/SSE 引擎 API（`cst-webui/1`）。完整浏览器 SPA / 桌面 GUI 参考实现在 [`archive/`](archive/)（不编入默认产物）。

**适合**：有监督的本地改动与仓库探索（权限确认、diff、`/undo`、沙箱）。  
**慎用**：完全无人值守的长任务；headless 默认自动批准。

文档索引：[docs/README.md](docs/README.md)。

兼容：安装后提供 `cst-agent` → `hermit` 软链；环境变量 `HERMIT_*` 优先，仍接受 `CST_*`；配置目录优先 `~/.config/hermit`，若无则回退 `~/.config/cst-agent`。

---

## 安装

### Linux / WSL / macOS

```bash
# 预编译包（快；失败则回退源码）— 规范仓库 Hermit
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash -s -- --release

# 源码增量编译 → ~/.local/bin/hermit（+ cst-agent 软链）
curl -fsSL https://git.whcself.xyz/WHC/Hermit/raw/branch/main/scripts/bootstrap_linux.sh | bash
```

```bash
./scripts/bootstrap_linux.sh .
hermit --version          # hermit 1.1.x
hermit-update             # 升级（源码或 --release）；兼容 cst-agent-update
./scripts/migrate_remote_to_hermit.sh   # 已有 CST-agent 检出时改 origin
```

[Release](https://git.whcself.xyz/WHC/Hermit/releases)（旧 [CST-agent releases](https://git.whcself.xyz/WHC/CST-agent/releases) 过渡期可能仍有镜像）：`hermit-VERSION-linux-{x86_64,x86,aarch64}.tar.gz`。

### Windows

见 [docs/README-windows.md](docs/README-windows.md)（产物名逐步改为 `hermit-…`；旧 `cst-agent-…` 包过渡期可能仍有）。

### 第一次用

```bash
cd ~/my-project && hermit
```

---

## 构建

```bash
make -j$(nproc)          # 产出 hermit（并链 cst-agent）
make -j$(nproc) check
make install-user        # 免 root 安装到 ~/.local/bin（hermit + cst-agent）
make hermit-font         # 烘焙 PNG 帧 + hermit-icons.ttf（Pillow + fonttools）
make install PREFIX=$HOME/.local   # 同上，显式指定前缀（等价于 install-user）
```

外置客户端契约：hooks（`cst_agent_hooks_t`）与 [`docs/webui.md`](docs/webui.md) / [`docs/webui-schema.md`](docs/webui-schema.md)。归档 GUI：[`archive/desktop-tauri`](archive/desktop-tauri/)、[`archive/qt-app`](archive/qt-app/)、[`archive/web-spa`](archive/web-spa/)。

TUI 走 OpenCode 风文本界面：首页 `HERMIT` 单行字标（`HERMIT_LOGO=block` 切 3 行大字标），会话页顶栏 + 消息流 + 侧栏 + 底部输入框，侧栏与主面板用两块背景色直接相邻。环境变量 **`HERMIT_*` 优先，`CST_*` 仍接受**。

---

## 用法速览

```bash
hermit                              # TUI
hermit --web                        # HTTP/SSE API + health page
hermit --web --web-dev archive/web-spa   # archived full SPA
hermit --headless --prompt '…'
hermit -M math                      # derivations/proofs: steps on disk, checked
```

三种模式（`/mode` 或 `-M`）：`coding`（默认，代码）、`general`（文档/数据/研究）、`math`（数学推导与证明）。`math` 把推导写进工作区根目录的 `derivation.md`（避免长链被会话压缩截断），要求每步给出依据、每个结论用 `calc` 工具独立验算，并把默认步数预算提到 80。`calc` 是内嵌的小型数学内核（`src/math_kernel.c`）：128 位精确有理数、符号求导、展开与同类项合并、等价判定、一次/二次方程精确求解，十个 op（`simplify`/`diff`/`integrate`/`eval`/`equiv`/`check`/`solve`/`cancel`/`latex`/`mathml`）。它能约分有理函数、对常见函数求积分（每个答案都用反向求导自验）、精确解一到二次方程和能完全分解的三次方程；它**拒绝**它做不到的事（分部积分、换元、部分分式、Cardano、高次方程、超越恒等式证明）并说明原因，而不是给出一个看着对的答案。同一棵表达式树有三个打印机：终端纯文本、LaTeX（`op=latex`，可粘进任何 TeX 文档）、MathML（`op=mathml`）。`md_to_html` 与 WebUI 用 MathML 排公式：浏览器原生支持，不需要 `<script>`、不需要下载字体，生成的 HTML 仍然是一个离线可开的文件。公式只认内核自己的语法，`$\frac{1}{2}$` 这类 LaTeX 排不出来就原样显示源码——呈现层不猜。`$5 and $6` 也不会被当成公式（两个裸词之间没有运算符就是散文）。`make test-math-eval` 跑 137 题基线。长链且答案重要时，math 模式会让 `task` 起一个 `verify` 子 agent（`read_only`，只给题目、不给推导）独立复算一遍：一致则可信度大增，不一致则分歧点就是嫌疑步骤。TokenHub 的 `reasoning_effort` 不再无条件降为 `low`：先发用户要求的档位，只有在网关真的回 400 拒绝后才降级并记忆。

首页品牌 **HERMIT** 单行字标 + 居中输入框；色板：brand `#277F94`、crab `#F68042`、eye `#9957AD`。

更多：Provider / 工具 / 议会 / 引擎 API 见 [docs/](docs/)。数学能力路线见 [plan.md](plan.md)。

---

## CI 与发布

`.gitea/workflows/ci.yml`：TinyCC check → 打 Linux/Windows 包 → `scripts/ci_publish.sh`。  
共用逻辑：[scripts/lib_release.sh](scripts/lib_release.sh)。

## 开发者

```bash
make check
scripts/prompt_smoke.sh
scripts/e2e_webui.sh
```

提交信息用仓库里的 `.gitmessage`（结尾固定带 `Co-authored-by: hermit`）。启用一次即可：

```bash
git config commit.template .gitmessage
```

`icons/agent-motion/` 为 SVG 资产；`make hermit-font` 生成 `res/hermit-icons.ttf`（sbix 彩色位图，96 帧）与 `res/hermit-frames/`。安装脚本会把字体装进系统字体目录。
