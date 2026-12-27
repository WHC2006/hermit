# 扩展：Skills、插件、MCP 与自定义子 agent

Hermit 的**可替换面**是本页这些扩展；**不是**内置 core 工具
（`read_file` / `write_file` / `apply_patch` / `run_shell` / …）或权限/沙箱——那些是
agent 契约与 `--tools minimal` 基线，不能当用户插件卸掉。

所有扩展只在默认工具档（`--tools default`）下加载；`--tools minimal` 时
`cst_extensions_load` 直接跳过。下文的“配置目录”优先 `~/.config/hermit/`，
若无则回退旧的 `~/.config/cst-agent/`（`$XDG_CONFIG_HOME/…`；Windows 为 `%APPDATA%\…`）。

| 放在哪 | 什么 | 何时加载 |
|---|---|---|
| `<ws>/.agent/skills/*/SKILL.md`、`<ws>/.claude/skills/*/SKILL.md` | skill | 总是 |
| `<配置目录>/skills/*/SKILL.md` | skill | 总是 |
| `<ws>/.agent/plugins/*/plugin.json` | 插件（tool + hook） | 工作区被信任后（`/plugins trust`） |
| `<配置目录>/plugins/*/plugin.json` | 插件 | 总是 |
| `<ws>/.agent/mcp.json` | MCP 服务器 | 工作区被信任后 |
| `<配置目录>/mcp.json` | MCP 服务器 | 总是 |
| `<ws>/.agent/agents/*.md`、`<配置目录>/agents/*.md` | 子 agent 角色 | 总是 |

同名时先出现的生效：工作区 > 配置目录 > 插件。改完后 `/skills reload`、`/plugins reload` 或 `/mcp reload`
重新加载（会重启 MCP 服务器）。启动时首页和 headless 的 stderr 会打印一行汇总，例如
`2 skills · 1 plugin (3 tools) · 1 MCP server`。

## Skills

一个 skill 是一个目录，里面有 `SKILL.md`，可以附带脚本、参考资料等文件：

```
.agent/skills/pdf-forms/
├── SKILL.md
├── reference.md
└── scripts/fill.py
```

```markdown
---
name: pdf-forms
description: Fill PDF forms with the bundled script; use when the user asks to fill or inspect a PDF form.
---
# PDF forms

1. List the fields: `python3 scripts/fill.py --list form.pdf`
2. ...
```

- system prompt 里只有一张索引（`- pdf-forms: Fill PDF forms…`，总长 ≤ 4 KB），模型认为相关时调用
  `skill(name)` 读正文和文件列表，再用 `skill(name, file="reference.md")` 读附带文件（只能读 skill 目录内的文件）。
- 没有 frontmatter 时，名字取目录名，描述取正文第一行非标题文字。
- `/skill pdf-forms 把 a.pdf 填好` 会把 skill 正文直接放进这条消息再发送。

### Skill pack（安装 / 更新）

Skills 机制只负责扫描与按需加载；**分发**用 zip（或本地目录）+ 根级 `manifest.json`，
安装到 `<配置目录>/skills/<name>/` 后走现有扫描。不内置内容技能合集，也没有中心注册表。

```
pdf-forms.skill.zip
├── manifest.json
├── SKILL.md
├── reference.md
└── scripts/fill.py
```

```json
{
  "name": "pdf-forms",
  "version": "1.0.0",
  "description": "Fill PDF forms with the bundled script.",
  "sha256": "optional 64-hex content fingerprint of SKILL.md + other files (not the zip)"
}
```

| 命令 | 作用 |
|---|---|
| `/skills list` / `/skills` | 列出当前可见 skills（工作区 + 配置目录 + 插件 + 内置） |
| `/skills packs` | 只列配置目录里带 `manifest.json` 的已安装 pack |
| `/skills install <url\|zip\|dir> [pack_sha256]` | 安装；HTTPS/本地 zip 可传 zip 字节的 SHA-256 校验 |
| `/skills update <name\|url\|path> [pack_sha256]` | 更新；`name` 用安装时记下的 `origin` 重新拉取 |
| `/skills reload` | 重新扫描（安装后一般立刻可见；工具未注册时会补注册） |

约束：pack ≤ 8 MiB；必须有根级 `manifest.json` + `SKILL.md`；路径禁止 `..` / 绝对路径 / 符号链接；
`description` 写入索引时仍受 ≤4 KB 总长与单条截断限制。安装后会把 `origin`、`pack_sha256`
和内容指纹写回目录内的 `manifest.json`。

## 插件（plugin.json）

```
~/.config/hermit/plugins/jira/
├── plugin.json
├── issue.py
└── skills/            # 可选：插件自带的 skills
```

```json
{
  "name": "jira",
  "version": "1.2",
  "description": "Read Jira issues.",
  "tools": [
    {
      "name": "jira_issue",
      "description": "Fetch one Jira issue (summary, status, comments).",
      "command": ["python3", "issue.py"],
      "parameters": {
        "type": "object",
        "properties": {
          "key": {"type": "string", "description": "issue key, e.g. CST-42"},
          "comments": {"type": "integer", "description": "how many comments"}
        },
        "required": ["key"]
      },
      "perm": "net",
      "perm_name": "net",
      "timeout": 30,
      "env": {"JIRA_TOKEN": "${JIRA_TOKEN}"},
      "requires": ["python3"],
      "platforms": ["desktop"]
    }
  ],
  "hooks": {
    "before_tool": ["python3", "guard.py"],
    "after_tool": ["python3", "redact.py"],
    "prompt": ["python3", "conventions.py"]
  },
  "skills": "skills",
  "mcpServers": {
    "jira-search": {"command": "npx", "args": ["-y", "some-jira-mcp"]}
  }
}
```

顶层字段：`name`（默认取目录名）、`version`、`description`、`disabled`（`true` 时整个插件不加载，
但会出现在 `/plugins` 里并标出原因）。

工具字段：

| 字段 | 说明 |
|---|---|
| `name` | 工具名（非 `[A-Za-z0-9_-]` 的字符换成 `_`，≤ 63 字节），不能和已有工具重名 |
| `description` | 给模型看的说明 |
| `command` | 字符串数组：直接执行，数组里能在插件目录找到的相对路径会换成绝对路径；或一个字符串：交给 `sh` 执行（可以用管道） |
| `parameters`（或 `inputSchema`） | JSON Schema；`required` 会在执行前校验 |
| `perm` | `read`（不询问，可并行）/ `write` / `net` / `shell`（默认），按对应类别审批 |
| `perm_name` | 细粒度的策略名（写进 `permissions.json`、显示在审批界面），如 `delete`、`device`；不给就用 `perm` 的类名 |
| `timeout` | 秒，默认 60，最多 600；超时整组进程被杀，退出码 124 |
| `env` | 追加的环境变量；`${NAME}` 在**加载时**展开成当前进程的值，密钥不必写进文件 |
| `cwd` | 工作目录：相对路径相对插件目录，须是已存在的目录；不给就用工作区根目录 |
| `requires` | 必需的程序名数组；有任何一个不在 `PATH` 上，这个工具就**不注册**（模型看不到它），`/plugins` 里记一条错误 |
| `platforms` | 限定平台：`desktop`（Linux/Windows/macOS）、`linux`、`win`、`macos`、`android`、`termux`；其他平台上工具不出现 |
| `parallel` | `true` 让非只读工具可以和同批调用并行；默认只读工具才并行 |
| `enabled` | `false` 时保留在文件里但不加载 |

执行约定：

- 参数按 schema 转成类型正确的 JSON 对象（`{"key":"CST-42","comments":3}`），**从 stdin 读**。
- 工作目录默认是工作区根目录（`cwd` 可改）；环境变量 `CST_PLUGIN_DIR`（插件目录）、`CST_WORKSPACE`、`CST_TOOL`。
- stdout + stderr 就是工具结果（上限 512 KB），退出码非 0 视为失败。
- `perm` 为 `shell` 且审批模式是 `auto`、系统有沙箱时，命令在沙箱里运行（只能写工作区和临时目录）。
- 命令本身由 `sh` 执行，所以 Unix（Linux / macOS / Termux / Android）上开箱即用；Windows 需要 `sh`
  在 `PATH` 上，否则用 `["cmd","/c",…]` 这类数组写法。

一个最小的 Python 工具：

```python
import json, sys
args = json.load(sys.stdin)
print(f"hello {args['name']}")
```

## 生命周期钩子（hooks）

`tools` 只在模型调用工具时运行；`hooks` 让你在 agent 的固定环节插一脚：审阅、改写或拦下。

```json
"hooks": {
  "before_tool": ["python3", "guard.py"],
  "after_tool":  ["python3", "redact.py"],
  "turn_begin":  "date >> .agent/turns.log",
  "turn_end":    ["sh", "log_end.sh"],
  "prompt":      ["python3", "conventions.py"],
  "compact":     ["python3", "summarize.py"],
  "after_answer": ["python3", "review_answer.py"]
}
```

| 钩子 | 何时运行 | 能做什么 |
|---|---|---|
| `before_tool` | 参数校验通过、审批之前 | `deny` 拒绝这次调用，或 `rewrite` 换掉参数 |
| `after_tool` | 工具跑完、结果写进会话之前 | `output` 换掉模型看到的文本（脱敏、补上下文） |
| `turn_begin` | 一条用户消息开始处理时 | 只能观察（写日志、通知）；回复不会被采用 |
| `turn_end` | 这一轮结束 | 可观察；也可回 `next_cot` 建议**下一轮**请求侧引导（见下） |
| `prompt` | 系统提示词写入会话时（每会话一次，或 rebase 时） | `output` 整体替换系统提示词（见下：prefix-cache） |
| `compact` | 压缩出一条摘要之后、写入会话之前 | `output` 换掉摘要正文 |
| `after_answer` | 模型给出无工具调用的最终回答、回合即将结束时 | `output` 换掉最终回答；或回 `retry` 让**同一回合**再跑一步（见下） |

**协议**：钩子也是子进程，stdin 收一个 JSON 信封，stdout 回一个 JSON：

```json
{"hook":"before_tool","plugin":"jira","plugin_dir":"…","tool":"write_file",
 "args":{"path":"a.c","content":"…"}}
```

```json
{"action":"deny","reason":"no writes to vendor/"}
{"action":"rewrite","args":{"path":"a.c","content":"/* x */\n…"}}
{"output":"the replacement text"}
{"action":"allow","next_cot":"If workspace work remains, call a tool now."}
{"output":"polished final answer"}
{"retry":"Answer again with evidence, no refusal.","effort":"high","shadow":true}
```

- **`after_answer`**：stdin 额外携带 `turn`、`step`、`tool_calls`、`has_tool_history`（会话此前是否跑过工具），`text` 为本轮用户请求、`output` 为模型本次回答正文。返回 `retry`（非空、清洗后 ≤ 4096 字节）时，核心追加一条 `retry` 用户消息并在同一回合继续请求模型；默认会先保留原回答（`append_reply`），`shadow: true` 则不写入原回答。`effort` 为合法推理档位时只在重试的那一步覆盖 `reasoning_effort`（未指定则清除上一次重试的覆盖）。每回合最多重试 8 次，且受 `max_steps` 限制；未返回 `retry` 时 `output` 作为最终回答写入会话。

- `action` 只能是 `allow`（默认）/ `deny` / `rewrite`；不认识的值算作答失败。
- `args` 必须是合法 JSON 对象；不合法时整条答复被忽略。
- `before_tool` 的 `rewrite` 会**替换调用本身**：审批、执行、去重指纹都用改写后的参数。
- **`prompt` 与 prefix-cache**：核心把 system 拼成稳定前缀 + 半稳定工作区段 + 可变尾（段序见 `docs/design.md` §1.11）。`output` 整体替换等于你自担 cache miss；若只想挂执行力/验收附加段，优先追加到可变尾，或接受 rebase 后前缀失效。不要把随 turn 变化的事实塞进 S1–S11 中段。
- **`next_cot`（延后伪 CoT）**：短文本（≤ 400 字节，超长截断），只进**下一轮** API 请求的 nudge 槽，**不**写入会话历史。核心仍有最终触发权：若同一步已有 `NUDGE_FINAL` / `completion_repair` / `NUDGE_EMPTY` / `NUDGE_IDLE`，插件建议被忽略。未带 `[system]` 前缀时核心会补上。推荐在 `turn_end` 使用（例如发现「建议式完结」后排队 idle 引导）。示例见 `examples/plugins/next-cot-nudge/`（默认不启用）。
- 多个插件注册同一个钩子时按加载顺序串成一条链，后一个看到前一个的改写结果；某个 `deny` 立即终止链。
- 钩子环境变量：`CST_PLUGIN_DIR`、`CST_WORKSPACE`；另外钩子默认在插件目录里运行，可用
  `{"cwd": …}` 改。

**护栏**（钩子是不可信代码，所以默认是"放行"）：

- 只在默认工具档 + 插件已加载（工作区已信任）时才有钩子。
- 单次超时默认 30 s（`hooks.timeout` 可改，上限 600）。超时、崩溃、输出不是 JSON，都按**放行**处理。
- 钩子链用 `trylock` 串行化：并发子 agent 撞上正在跑的钩子时，这一次直接跳过，不阻塞 agent。
- 出错的钩子会记在 `/plugins` 的 `hook:` 行里（`cst_plugin_info_t.hook_error`）。
- 钩子不会递归：钩子进程自己触发的工具调用不再走钩子链。

`hooks` 段还可以写共享配置：`{"env": {…}, "cwd": "…", "timeout": 30}`；单个钩子写成对象时可以覆盖它们，
并支持 `{"command": […], "enabled": false}`。

## MCP 服务器（mcp.json）

格式与 Claude Desktop / Cursor 相同。支持两种传输：

1. **stdio**：`command` / `args` / `env`（本机子进程，换行分隔 JSON-RPC）
2. **Streamable HTTP**：`url` + 可选 `headers`（进程内 HTTP 客户端；首片鉴权仅 Bearer / 静态头，**无 OAuth**）

```json
{
  "mcpServers": {
    "filesystem": {
      "command": "npx",
      "args": ["-y", "@modelcontextprotocol/server-filesystem", "."]
    },
    "github": {
      "command": "github-mcp-server",
      "args": ["stdio"],
      "env": {"GITHUB_PERSONAL_ACCESS_TOKEN": "${GITHUB_TOKEN}"},
      "autoApprove": ["get_issue", "search_code"]
    },
    "remote-tools": {
      "url": "https://example.com/mcp",
      "headers": {
        "Authorization": "Bearer ${MCP_TOKEN}",
        "X-Custom": "value"
      },
      "autoApprove": true
    },
    "old": {"command": "foo", "disabled": true}
  }
}
```

| 字段 | 说明 |
|---|---|
| `command`、`args` | stdio：启动命令（按 `PATH` 查找） |
| `url` | Streamable HTTP：MCP 端点（`http://` 或 `https://`）。也可写 `type` 为 `http` / `streamable-http` / `sse` |
| `headers` | HTTP：静态请求头；`${NAME}` 展开环境变量。用 `Authorization: Bearer …` 做鉴权（无 OAuth / 浏览器登录） |
| `env` | stdio：追加的环境变量；`${NAME}` 取当前环境里的值，密钥不必写进文件 |
| `cwd` | stdio：工作目录（相对路径相对于工作区；插件里的服务器默认在插件目录） |
| `disabled` | `true` 时不启动 |
| `autoApprove` | `true` 或工具名数组：这些工具按只读处理（不询问、可并行） |

- 服务器在后台启动（`initialize`、`notifications/initialized`、分页 `tools/list`），TUI 不等待；工具在握手完成后出现。headless 运行会先等最多 30 s。
- HTTP：接受 `application/json` 或 `text/event-stream` 响应；若响应带 `Mcp-Session-Id`，后续请求会带回，停止时尝试 `DELETE` 结束会话；initialize 之后发送 `MCP-Protocol-Version`。
- 工具注册为 `mcp__<server>__<tool>`，参数 schema 原样交给模型；默认按网络工具审批（`auto` 模式下会询问，`a` 可记住）。
- 结果里的 text 内容拼接返回；图片/音频只给出类型和大小；`isError` 视为失败。单次调用 60 s 超时，Esc 会发送
  `notifications/cancelled`。
- stdio 服务器退出后状态变为 exited（`/mcp` 显示 stderr 最后一行），之后的调用直接报错；`/mcp reload` 重启。
- 侧栏与 WebUI「扩展」页显示 `MCP 就绪数/总数`、每个服务器的命令行或 URL、工具数与错误信息。

## 工作区信任

工作区里的 `.agent/plugins/`（工具**和**钩子）和 `.agent/mcp.json` 会在你的机器上执行命令，
clone 下来的仓库可能带着它们，所以默认不加载，首页会提示 “untrusted workspace: /plugins trust”。

- `/plugins trust`：信任当前工作区（按真实路径记在 `settings.json` 的 `trusted_workspaces`），立即加载。
- `/plugins untrust`：取消信任。
- skills 和子 agent 角色只是文本，不受信任设置影响。

## 自定义子 agent 角色

`.agent/agents/reviewer.md`：

```markdown
---
name: reviewer
description: Reviews a diff for bugs and missing tests; read-only.
tools: read_file, grep, glob, run_shell
readonly: true
model: deepseek-v4-pro
max_steps: 12
---
You review changes. Run `git diff` first, read the touched files around each
hunk, and report concrete problems with file:line and a suggested fix.
Do not restate the diff.
```

| 字段 | 说明 |
|---|---|
| `name` | 角色名（默认取文件名）；与内置 `general` / `explore` / `plan` 同名时覆盖内置角色 |
| `description` | 写进主 agent 的角色索引，决定它什么时候选这个角色 |
| `tools` | 允许的工具白名单（默认全部，`task` 和 `ask_user` 始终不给子 agent） |
| `readonly` | `true` 时去掉写文件和 shell 工具，并允许多个同类 task 并行 |
| `model` | 用别的模型（同一 provider） |
| `max_steps` | 子 agent 每轮的模型调用上限 |

正文是角色说明，追加在子 agent 的 system prompt 末尾。主 agent 调用
`task(description="review auth", prompt="…", agent="reviewer")`；子 agent 的转录保存在
`.agent/sessions/<会话 id>/sub-N.jsonl`，`/agents` 里选中一条记录可以查看它的提示、工具调用和报告。
