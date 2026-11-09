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

## 待做，按收益排序

### A. `calc` 工具（数值代回验证）—— 下一步优先

框架目前完全没有计算能力：本机 `sympy` / `mpmath` / `numpy` 均不存在，`pip` 也没有，
只有 python3 stdlib（`fractions`、`decimal`、`cmath`）。所以模型写出的推导，
Hermit 无法独立验算，只能靠模型自己"看着像对的"。

纯 C 实现一个 `calc` 工具：

- 精确有理数运算（`__int128` 或自写大数）；
- 任意精度十进制；
- `abs/exp/log/sqrt/sin/cos` 高精度；
- 输入表达式字符串，输出数值。

用途是**数值代回**：把闭式解代进原式，两侧比对到 1e-30。这一步能抓住绝大多数
代数/微积分错误，而且不需要符号系统。

验收：`tests/math_eval/` 里 30–50 题，每题带可机器判定的数值答案，`calc` 独立
判定通过率。

### B. `verify` role（独立复算）

现有子 agent 角色只有 `explore`（只读搜索）和 `plan`（只读规划），都是**生产型**，
没有**审查型**（`src/subagent.c:47-60`）。

数学上最有效的手段之一是独立复算：让第二个 worker 在**看不到第一份推导**的前提下
独立求解，然后比对。一致 → 可信度大增；不一致 → 分歧点就是嫌疑步骤。
可复用现有 `worker_start` 的隔离工作区，只需新增 one role + "只给题目、不给推导"
的 prompt 约束。

验收：同一题分别跑主 agent 与 verify worker，比对最终答案；统计一致率。

### C. 数学评测集

仓库里 `make check` 全是 C 单测，没有任何数学能力基准。没有它，上述每条改动都是盲改。

`tests/math_eval/`：30–50 题（算术/代数/微积分/线代/概率/证明各若干），每题带可
机器判定的答案（数值答案用 `calc` 比对，符号答案用化简后比对），跑 `--headless`
出通过率。

验收：一个数字。任何后续改动的效果都以它为基线。

### D. math 模式裁剪 `Refactoring` 段

math 模式下提示词仍带着完整的 `find_refs` / `rename_symbol` / `move_file` 段
（约 1000 字节），对推导无用。`put_refactor()` 应加 `math_mode()` 短路。

代价极小，纯省 token。

### E. 小型符号内核

表达式解析树、符号求导、多项式与有理函数化简、代入展开、解线性/低次方程。
不需要追 sympy 的覆盖面，覆盖"求导、积分表、展开、化简、解方程"五类即可让 agent
自己复核。可借鉴 `ctl_parse` / cjson 的解析基建。

替代路线：启动时探测 `sympy` / `sage` / `maxima`，有就挂 `math_kernel` 工具转发，
没有则退回 A。

### F. 呈现层

`sashidown` 里 `$$…$$` 只是换成洋红色输出（`render_ansi.c:443`），分数、矩阵、
上下标全是 ASCII 原样，TUI 读长公式基本不可用。

- 终端侧：`calc` / 符号工具输出**纯文本渲染**（`/`、`sqrt()`、矩阵按行对齐），
  不指望 TUI 排 LaTeX。
- Web UI 侧：`md_to_html` 那条路接 KaTeX 成本低得多。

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
| 子 agent 角色 | `src/subagent.c:37-60` |
| LaTeX 渲染 | `vendor/sashidown/src/render_ansi.c:443` |
