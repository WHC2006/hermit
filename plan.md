# Plan: 强化 Hermit 的数学推导能力

记录当前状态、已落地改动与后续路线。每项都标注了代价、收益和验收方式，
方便一段时间后回来接着做时不必重新调研。

## 问题定义

数学推导在 agent 框架里失败的四种方式，与写代码不同：

1. **跳步**：把"显然"当成推导，省略改变表达式的步骤，读者（和模型自己）无法复核。
2. **无人验算**：每一步看起来都成立，链在一起却错了。代码有编译器，推导没有。
3. **长链被上下文机制截断**：压缩与工具输出上限会静默吃掉推导中段，而摘要读起来仍然完整。
4. **推理深度被自己锁死**：模型明明有更深的推理档位，框架却发不出去。

第 4 条在调查时发现是 Hermit 自身的 bug，不是 provider 限制。

## 已落地（2026-11）

### 1. `math` 模式

第三种内置模式，与 `coding` / `general` 并列。

- `src/settings.c`：`MODE_NAMES` 增加 `"math"`，`cst_mode_valid` / `cst_mode_name` 自动覆盖。
- `src/agent_loop.c`：`math_mode()`、`DEF_INTRO_MATH`、`put_workflow_math()`。
- `src/main.c`：`-M math` 帮助文案；`CST_DEFAULT_MAX_STEPS_MATH = 80`，仅在未显式指定
  `-n` / `HERMIT_MAX_STEPS` 时生效（显式值永远优先）。
- `src/tui.c`：`/mode` 选择器三项。

提示词契约（`DEF_INTRO_MATH`）：

- 先给结果，再给推导；
- 每一步必须写清"为什么合法"（代入、恒等式、求导、不等式规则）；
- 每个数值结论必须用自己记忆之外的东西核对（代回、对原函数求导、数值求值、量级比对）；
- 不确定的公式必须重推或声明不确定，不许凭记忆引用；
- 域与假设（实/复、分支割线、收敛性、分母非零）在它开始起作用的地方说明；
- 检验与推导冲突时，推导是错的，直到找出是哪一步；不许改检验去迁就推导；
- 无法验证的步骤必须明说，并标记为未验证。

工作流（`put_workflow_math`）：

1. 用自己的话复述问题，列出已知与所求，把证明骨架写成 todo（一步一项）；
2. 推导落到工作区根目录 `derivation.md`：`write_file` 建骨架，`edit_file` 逐步追加；
3. 能用数值就先用 `run_shell` + python3 验算，再决定是否接受这一步；
4. 收尾给出答案、成立范围、以及未能验证的部分。

**验收**：`./hermit -M math` 的提示词包含 `math mode` / `derivation.md` /
`proof skeleton` / `python3`；提示词长度 6545 字节（coding 5537、general 5912）。

### 2. 推导落盘 + 压缩保护

原来最危险的一条：压缩采样对每条消息截断 2000 字节。一段 20 KB 的推导压缩后
只剩开头 2 KB，摘要却读起来很完整——链断了但不报警。

- `COMPACT_ASK_MATH`：按模式分叉的压缩询问，要求保留问题陈述、定义与假设、已定
  步骤（含依据）、进行中的步骤、失败的检验及原因、当前答案，并**显式说明哪些结论
  仍未验证**。
- `build_compact_blob()`：math 模式每消息上限 6000 字节（其他模式仍 2000）。
- 落盘本身是更根本的解法：文件不参与压缩，`derivation.md` 是推导的唯一权威副本。

**验收**：`d/dx (x² sin x)` 任务生成的 `derivation.md` 2421 字节，含骨架、步骤、
两重独立检验；Σk² 归纳证明生成 170 行完整证明。

### 3. TokenHub `reasoning_effort` 探测式降级

挖出的真因：`src/models_builtin.json` 里 tokenhub 没有 `effort` 字段，于是
`cst_effort_wire()` 返回 `NULL`，**`-e high` 从未被发送过**。而 `llm_openai.c`
里那段"tokenhub 无条件降为 low"的代码因此也是死代码。

- `src/models_builtin.json`：tokenhub 补 `"effort": "passthrough"`。
- `src/llm_openai.c`：改为先发用户要求的档位；只有网关真回 400 才置
  `g_tokenhub_low` 并用 `low` 重发一次，进程内记忆。新增
  `cst_llm_tokenhub_effort_low()` / `cst_llm_set_tokenhub_effort_low()` /
  `cst_llm_effort_needs_downgrade()`。
- `src/agent_loop.c`：在主请求路径挂上降级重试，与已有的 cache-hint、image 降级并列。

**验收**：low / medium / high / max 四档 `RECORD_SSE` 抓包确认均按原样发出；
同一提问 `reasoning_tokens` low=11、high=19，档位确实传递到了模型。

## 进度总览

已完成：**A**（calc 工具 + 小符号内核）、**B**（verify role）、**C**（数学评测集）、
**D**（math 模式裁剪）、**E**（内核边界：约分 / 积分 / 三次方程）。
未开始：**F**（呈现层）。

下面按收益排序保留原始分析，已完成项就地标注并记录验收数据。

### A. `calc` 工具 + 小符号内核 —— **已落地（2026-11-10）**

框架原来完全没有计算能力：本机 `sympy` / `mpmath` / `numpy` 均不存在，`pip` 也没有，
只有 python3 stdlib。所以模型写出的推导，Hermit 无法独立验算。

现在有了一个**内嵌的、会认输的**内核，而不是引入外部 CAS：

- `src/math_kernel.c` + `include/cst_math.h`：表达式 AST 与解析（`^` 右结合、隐式乘
  `2x` / `3(x+1)` / `2 sin(x)`）、**128 位精确有理数**（`0.1+0.2` 精确等于 `3/10`）、
  `long double` 数值求值、符号求导（sin/cos/tan/asin/acos/atan/sqrt/exp/ln/abs）、
  展开与同类项合并、等价判定、代入验证、一次/二次方程精确求解。
- `src/tools/math_tools.c`：`calc` 工具，六个 op —— `simplify` / `diff` / `eval` /
  `equiv` / `check`（f 是否真是 F 的导数）/ `solve`。
- `src/agent_loop.c`：math 提示词把 `calc` 列为第一顺位检查手段，`run_shell`+python3
  降为"calc 拒绝时"的兜底。

**设计红线：不会就是不会。** 三次方程、积分、符号指数、超出 128 位的系数一律
`refused: <具体原因>`，绝不输出一个没把握的"漂亮答案"。`equiv` 在多项式规范形上
给出 IDENTICAL/NOT IDENTICAL，对超越式只报告采样最大偏差并明说"必要非充分"。

**三次踩坑（都已修，且都进了单测）**：

1. `F_COUNT` 与 `FN_NAME` 长度不一致 → 解析函数名时越界读到 NULL，段错误。
2. `opaque_term → canon_node → poly_from_node → opaque_term` 递归环 → 栈溢出。
3. 常数折叠把"参数不是常数"和"参数化简为 0"混为一谈 → `sqrt(2)` 打印成 `0`。
   这是最危险的一类错误：错误答案看起来完全正常。
4. （做约分时）`up_init` 用 `memset` 初始化稠密多项式，把 `rat_t` 的 `d` 置成 0；
   而 `rat_t` 的不变量是零值必须 `d == 1`。于是 `rat_add` 第一次就除以 0 把结果
   打成 0，**所有约分静默失败**——返回的还是原式，看起来"只是没化简"。
   教训：结构体不变量不能靠 `memset` 建立。

**验收**：`tests/test_math_kernel` 86 项断言全绿；`tests/math_eval/` 123 题
**123/123（100%）**，已挂进 `make check`；`tools/calc_smoke` 逐个 op 走真实
`cst_tool_run` 入口验证工具层。

### B. `verify` role（独立复算）—— **已落地（2026-11-10）**

原有子 agent 角色只有 `general` / `explore` / `plan`，全是**生产型**，没有**审查型**。

新增第四个内置角色 `verify`（`src/subagent.c`，`read_only = 1`）：

- 提示词第一句就是"你是第二意见，而且你没看过你要检查的那份工作"，并明确禁止读
  `derivation.md` 或工作区里任何草稿 —— 读过对方的答案再"独立"求解等于零。
- 只用 `calc` 复核自己的每一步；`refused` 就意味着必须自己推或标记未验证，不能猜。
- 输出顺序固定：答案 → 假设与适用域 → 哪些步骤用 calc 验过、哪些没有 → 题目本身的
  歧义点。短，重点是答案和依据，不是第二篇完整推导。
- `read_only` 是硬约束：它会直接失去 `write_file` / `run_shell`，因此不可能靠"悄悄
  改掉第一份推导"来完成检查。

math 提示词新增两步（按 `task` 工具可用性门控）：

- 原则层：自查有盲区——你会重读自己已经相信的那一步；独立复算才是唯一逃得出去的检查。
- 工作流第 5 步：长链且答案重要时 `task` + `agent=verify`，**只给题目，不给推导、不给
  答案、不给方向暗示**。一致 → 真证据；不一致 → 分歧点就是线索，用 `calc` 把那个分叉
  步骤定死。**不许取平均，不许因为自己先写就假定自己对。**

**验收**：`tests/test_subagent` 新增独立用例端到端跑通 verify —— 断言拿到了角色提示词、
拿到了 `calc`、**没有** `write_file` / `run_shell`、报告回传成功。`cst_roles_list` 现在
4 个内置角色，`cst_subagent_index` 自动列出。

### C. 数学评测集 —— **已完成**

`tests/math_eval/`：`cases.txt` 89 题（算术 / 代数 / 微积分 / 求值 / 等价 /
代入验证 / 解方程 / 拒绝），`run.py` 逐题跑 `tools/calc_cli`（与 `calc` 工具同一
代码路径，所以通过率是工具本身的属性）。判分是二值的、机器可判的：数值答案比对，
规范形完全相等，`!reason` 断言必须被拒绝且理由正确。

**基线：89/89（100%）**。已挂进 `make check`，任何后续改动都会立刻显现。

拒绝类题目占 13 题（14%），且被算作通过 —— 这是刻意的：一个敢说"我不会"的工具
比一个乱猜的工具更有价值，评测集必须把这个价值观固化成可执行断言。

### D. math 模式裁剪 `Refactoring` 段 —— **已完成**

`put_refactor()` 加了 `math_mode()` 短路。实测：math 提示词从 6557 字节降到
**5628 字节**（省 929，其中 Refactoring 段本身 1278 字节，同时新增了 calc 工作流），
比 coding 的 5549 字节只多 79。`tests/test_prompt_contract.c` 新增断言：math 提示词
必须含 `calc` / `refused:` / `derivation.md`，**不得**含 `Renaming or moving a symbol`，
且总长 < 6000 字节。

### E. 内核边界 —— **部分落地（2026-11-10）**

新增三块能力，每块都守住"不会就拒绝"：

**1. 有理函数约分**（`cancel_common_factor`，一元多项式 gcd + 长除法）
`(x^2-1)/(x-1) → x+1`、`(x^3-1)/(x-1) → x^2+x+1`、`(x^2-1)/(x^2+2x+1) → (x-1)/(x+1)`、
`(x-1)/(-x+1) → -1`。`simplify` 现在也会自动约分，除法不再一律变成不透明原子。
约分不出来就保留原式（永远安全的答案），不会为了"好看"硬凑。

**2. 积分**（`integ_node` / `cst_math_integrate_text`）
多项式、`1/x`、`k/(a*x+b)`、`sin/cos/exp/tan/ln/atan` 的表项。
**每个答案都用反向求导自验**：`integrates_back()` 把结果微分回去和原式比规范形，
不一致就拒绝而不报告。这一条比覆盖面重要——一个没验过的积分等于一个猜。
拒绝的情况按名字说明原因：需要分部积分（`x*exp(x)`）、需要换元（`sin(2x)`）、
需要部分分式（一般有理函数）。

**3. 三次方程**（`solve_cubic`，有理根定理 + 降次）
完全分解才给答案：`x^3-6x^2+11x-6 → x = 1 or 2 or 3`。
- 余下二次判别式 < 0 → 报告已找到的实根，并说明复根对不报告（内核只做实数）。
- 余下二次判别式 > 0 但非完全平方 → **拒绝**，不近似那个无理根对。
- 无有理根 → 拒绝，明说要 Cardano 而本内核没有实现。
所有根都代回原式精确验证为 0。

**仍未做**：分部积分、换元、部分分式、Cardano、三角恒等变换、
矩阵/线性代数。要不要继续扩，取决于评测集里出现多少这类题——
现在 `math_eval` 里拒绝类题目占 20/123，全部被算作通过。

### F. 呈现层

`sashidown` 里 `$$…$$` 只是换成洋红色输出（`render_ansi.c:443`），分数、矩阵、
上下标全是 ASCII 原样，TUI 读长公式基本不可用。

**已定方案**：呈现层不许自己编造数学，公式的唯一来源是内核的 AST。内核出三种
打印机，同一棵树换写法：

| 打印机 | 出口 | 用途 |
|---|---|---|
| `print_node` | `simplify`/`diff`/… | 终端纯文本，`/`、`^`、`sqrt()` |
| `print_node_latex` | `calc op=latex` | 可粘贴进任何 TeX/KaTeX 文档 |
| `print_mathml` | `calc op=mathml`、`md_to_html`、WebUI | 浏览器原生排版 |

三个出口共用 `canon_best()`，所以文档里排出来的形式和 `calc` 打印的是同一个。

- **终端侧**：只做纯文本，不指望 TUI 排 LaTeX。
- **Web 侧**：`md_to_html` 与 WebUI 走 MathML，不用 KaTeX。理由是三条硬约束：
  浏览器原生排版（不需要 `<script>`，`md_to_html` 那句 "no script, safe to open
  anywhere" 因此仍然成立）、不需要下载字体（文档仍然是一个离线可开的文件）、
  每个公式几百字节而不是 783 KiB。
- **公式入口只认内核语法**：`$x^2+1$` 能排，`$\frac{a}{b}$` 排不出来，原样显示
  源码。不做 LaTeX 反解析——那是第二个语法，会变成第二份真相。
- **`$5 and $6` 不算公式**：两个裸词之间没有运算符就是散文，原样输出。内核会把
  `5 and` 读成 5 乘变量 `and`（隐式乘法，对计算器正确、对钱错误），排成数学
  就是给作者从没写过的意思配了一张很确信的图。

## 已完成验证记录

```bash
make hermit                  # 通过，仅两个预存在的 draw_todo_f / draw_topbar_f 警告
make check                   # 全绿
./hermit --version           # 1.1.1
```

端到端（真实 TokenHub `deepseek/deepseek-flash`）：

| 任务 | 耗时 | 结果 |
|---|---|---|
| `d/dx (x² sin x)`，x=1.3 数值检验 | 27 s | 答案正确；Richardson 外推差 1.6e-10；FTC+Simpson 差 1.3e-14 |
| Σk² 归纳证明，n=7/20 数值检验 | 61 s | 170 行证明；模型自查并纠正两处自己的错误 |

## 相关代码位置

| 关注点 | 位置 |
|---|---|
| 模式名单 | `src/settings.c:212` |
| math 提示词 / 工作流 | `src/agent_loop.c` `DEF_INTRO_MATH`、`put_workflow_math` |
| 压缩询问分叉 | `src/agent_loop.c` `compact_ask()` |
| 压缩采样上限 | `src/agent_loop.c` `build_compact_blob()` |
| effort 降级 | `src/llm_openai.c` `cst_llm_effort_needs_downgrade()` |
| effort 降级重试 | `src/agent_loop.c` 主请求路径 |
| provider effort 模式 | `src/models_builtin.json` |
| 子 agent 角色 | `src/subagent.c:37-82`（general / explore / plan / verify） |
| LaTeX 渲染 | `vendor/sashidown/src/render_ansi.c:443` |
| 数学内核 | `src/math_kernel.c`、`include/cst_math.h` |
| 约分 / 积分 / 三次方程 | `src/math_kernel_extra.inc`（被 math_kernel.c 包含） |
| MathML 打印器 | `src/math_present.inc`（被 math_kernel.c 包含） |
| LaTeX 打印器 | `src/math_kernel.c` `print_node_latex()` |
| 公式进 HTML | `src/web_md.c` `math_body()` / `looks_like_prose()` |
| `calc` 工具 | `src/tools/math_tools.c`、注册于 `src/tools/registry.c` |
| 数学评测集 | `tests/math_eval/cases.txt`、`tests/math_eval/run.py` |
| 内核 CLI（评测/手工） | `tools/calc_cli.c` |
