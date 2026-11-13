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
3. 每步用 `calc` 核对（精确有理数、符号求导、等价判定）；`refused:` 是内核的
   缺口，不是转浮点的许可——python3 没有代数能力，只用于本质上就是数值的步骤
   （求根、求和），且必须标注为数值而非证明；
4. 收尾给出答案、成立范围、以及未能验证的部分。

**验收**：`./hermit -M math` 的提示词包含 `math mode` / `derivation.md` /
`proof skeleton` / `refused:`；提示词长度 **5990 字节**（`test_prompt_contract`
的 6000 字节上限只剩 10 字节余量——见下文「已知问题」）。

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
**D**（math 模式裁剪）、**E**（内核边界：约分 / 积分 / 双二次 / 有理指数 /
部分分式 / 单轮分部积分 / Cardano / 乘积→分式归一 / abs 求导）。
**F**（呈现层：纯文本 / LaTeX / MathML 三台打印机）、
**G**（内核诚实性：三层判词、同一式子归一、定义域洞、精确常量环）、
**H**（零摩擦输入：按人写的样子解析，读不出来就点名拒绝）。

当前规模：`tests/math_eval` **260 题全绿**，`tests/test_math_kernel` **272 项
断言 0 失败**，`-Wall -Wextra` 零警告。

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

### C. 数学评测集 —— **已完成，且已扩容到 189 题**

`tests/math_eval/`：`cases.txt` **189 题**，`run.py` 逐题跑 `tools/calc_cli`
（与 `calc` 工具同一代码路径，所以通过率是工具本身的属性）。判分是二值、机器可
判的：数值答案比对，规范形完全相等，`!reason` 断言必须被拒绝且理由正确。

新增一种断言语法 `@@`，用来钉住**定义域**而不是只钉值：

```
cancel-001 | cancel | (x^2-1)/(x-1) | x + 1 @@ x != 1
sym-004    | simplify | x + x       | 2*x @@"      ← 裸 @@：必须没报任何限制
```

`@@` 之前的做精确比对，之后的必须出现在内核报的限制里。少了这一半，化简结果对了
但洞被吞掉的 bug 照样能通过。

**基线：189/189（100%）**。已挂进 `make check`。

拒绝类题目被算作通过 —— 这是刻意的：一个敢说"我不会"的工具比一个乱猜的工具更有
价值，评测集必须把这个价值观固化成可执行断言。

**注意：100% 不等于能力够。** 这套题测的是**内核算子**，不是**失败模式**。曾出
现过 152/152 全绿而内核仍在三种情况下说假话的情形（见「内核诚实性」一节）。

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
现在 `math_eval` 里拒绝类题目全部被算作通过。

### G. 内核诚实性 —— **已完成（2026-11-10，优先级最高的一轮）**

这一轮没有提高覆盖率，修的是**内核会说三种假话**。假话比缺口危险：缺口会让模型
换解法，假话会让它相信自己已经对了。

**1. 判词从两层拆成三层**

原来 `NOT IDENTICAL` 同时表示"采样发现反例"和"采样一致但没证明"——一个已证否，
一个未决。模型读到同一个词，会把未决当成已否定，从而推翻自己正确的步骤。

| 观测 | 判词 | 逻辑地位 |
|---|---|---|
| 规范形相同 | `IDENTICAL` | 证明相同 |
| 采样找到反例 | `DISAGREE` | **证明不同**（反例即证） |
| 采样一致 / 无共同定义域 | `UNDECIDED` | 未决，不是"不同" |

采样一致时另起一行写明 "necessary, not proof"。

**2. 同一表达式的两种写法归一**

`1/x` ≡ `x^(-1)`、`sqrt(2)` ≡ `2^(1/2)`、`x^(1/2)` ≡ `sqrt(x)`、`2*x^(-2)` ≡
`2/x^2` 现在全部 `IDENTICAL`。改动分布在解析器（负整数指数折成倒数、`1/2` 指数
折成 `F_SQRT`，注意负号是 `N_NEG` 包住分子而不是商）、`poly_from_node` 的
`N_POW`（负指数进原子指数）、`atoms_node`（负指数按商打印）、`poly_to_node`
（系数乘商时放进分子）。

**3. 化简不再吞掉定义域上的洞**

```
cancel (x^2-1)/(x-1)      →  lowest terms: x + 1      domain: x != 1
simplify (x^4-1)/(x^2-1)  →  canonical form: x^2 + 1  domain: x != 1 and x != -1
```

实现在 `struct cst_math.cond[192]`：`cancel_common_factor` 记录被约掉因子的根
（线性精确、二次只报有理根、高次报整因子 `≠ 0`，**绝不猜**），新增
`cst_math_conditions()` 暴露给调用方。`canon_best` 在约分结果未被采用时回滚
`cond`，避免报告不属于答案的限制。

**4. 精确常量环**

`sin(pi)` 以前返回浮点字面量 `1.2246e-16`——不是舍入细节，是**另一个数**，而推导
会把它写成"约等于 0"然后当作已证。现在 π 是符号，三角函数在有理数倍 π 处查表：

```
sin(pi)=0  cos(pi)=-1  sin(pi/2)=1  sin(pi/6)=1/2  cos(pi/3)=1/2
```

只收**精确为有理数**的角。`sin(pi/3)` 是 √3/2，**必须**保持未化简而不是四舍五入。

**5. 精确根：一个 `a^(p/q)` 只有一种写法**

`sqrt()` 会折完全平方而幂写法不会，于是 `4^(1/2)→2` 但 `8^(1/3)` 留成原子。
新增 `i128_nth_root()`（整数牛顿法），统一走精确根判定：`8^(1/3)→2`、
`16^(1/4)→2`、`8^(2/3)→4`、`8^(-2/3)→1/4`；`2^(1/3)` 保持不动。

**6. 算子出口统一规范化**

`diff` / `integrate` / `cancel` 的结果必须经过与 `simplify` 同一条通道
`canon_best_in()`。原来 `diff` 只做 `canon_node`，于是 `d/dx(1/x^2)` 输出
`-2*x/x^4`——正确但没人能接着用，而推导链会把它当作终值抄下去。现在是 `-2/x^3`。

**过程中引入并修掉的两个回归**（都被测试抓住）：
- `n->exp == -1` 是"符号指数"哨兵，当成真负指数后 `e^x` 变 `1/e`、`2^(2^(2^4))` 变 `1/2`
- 负分数指数误走负整数分支，`8^(-2/3)` 给 `1/8`（正确是 `1/4`）——一个看起来很像对的错答案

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

### H. 零摩擦输入 —— **已完成（2026-11-13）**

这一轮不加能力，专门拆掉"写对了却算不出来"和"算出来了却是别的题"这两类摩擦。
判据只有一个：**用户写下的是他想算的那道题，内核就该算那道题**；
读不出来就点名拒绝，绝不猜一个看起来像答案的东西。

**先说修掉的假话（都比缺口危险）：**

| 输入 | 原来 | 现在 | 根因 |
|---|---|---|---|
| `e^(-x)` | `e^(x)`，x=1 得 2.718 | `e^(-x)`，得 0.368 | 解析器剥掉负号取整数指数，把**绝对值**存回 `n->b` |
| `log(x)` | `log*x` | `ln(x)` | `log`/`lg` 不在 `FN_NAME`，落进变量路径 |
| `log10(x)` | `log10*x` | `refused:` 点名 | 名字后跟 `(` 被当作隐式乘法 |
| `sin 2x` | `sin(2)*x` | `sin(2*x)` | 无括号函数应用只吞一个 primary |
| `1 000` | `0` | `refused:` 点名 | 两个数字相邻被读成隐式乘法（1*000） |
| `0/0`、`1/(x-x)` | `0`、`1/0` | `refused: division by zero` | 「0 除以什么都得 0」抢在检查分母之前 |
| `1/(2-1)` | `1/1` | `1` | 分子做了 `poly_combine`，分母没做 |

**再加上认得出的写法**（语法层翻译，不参与语义判断）：

```
2x  x(x+1)  1/2 x          隐式乘与 '*' '/' 同一优先级、左结合
|x|  |x-1|                 abs(...)，独立的小循环以便参数可以是和
sin x  sin 2x  sin^2(x)    无括号应用；sin^2(x) 读作 sin(x)^2
x²  x⁻¹  x²³  x**2         上标整段读作一个指数，不止一位
π  √  −  ×  ÷  ·  ⋅  {}     文档/手机键盘出来的符号，各有唯一读法
```

`√x²` 是 `sqrt(x²)` 而不是 `sqrt(x)²`——重写成 `sqrt ` 后那个空格是有意的。

**仍然拒绝**（都有测试钉住，理由都在注释里）：`log10(x)`、`sinh(x)`、`2|x|`、
`1 000`、`x!`、嵌套 `||x||`。`2|x|` 的 `|` 既是因子起点又是结束符，
无歧义判定做不到，拒绝优于猜测。`x(x+1)` 反而**恢复**了：上一版为堵 `log10(x)`
把所有「名字+`(`」都拒了，连带拒掉了最常见的因式写法；判据改成名字长度 > 1，
`log10`/`sinh` 仍被点名，`x(x+1)` 与 `2(x+1)`、`(x+1)(x-1)` 口径一致。
单字母 `f(x)` 读作 `f*x`（与 `2(x+1)` 同一规则），作为**有意的选择**写进测试。

**验收**：`tests/test_math_kernel` 173 → **272 项断言 0 失败**，
`math_eval` **260/260**，`make check` 全绿；`calc` 的工具描述补上语法清单
与 `integrate`/`cancel` 两个漏掉的 op，模型不必靠试错发现语法。

### I. 指数与 1/x^k：两处「本该会」的空缺 —— **已完成（2026-11-13）**

继续零摩擦，但这一段不是语法，是**能力缺口出现在了最基本的地方**。

**`e^x` 求导与积分都不存在。** `e^x` 在树里是「底 + 符号指数」，`diff_node`
的 `N_POW` 分支把所有符号指数一律拒绝，理由还写错了（`non-integer power`）。
于是 `d/dx e^x`、`d/dx 2^x`、`∫e^x dx` 全部 `refused:`——教科书第一页的三条。

现在补上，并守住能守的条件：

| 形式 | 结果 | 守住的边界 |
|---|---|---|
| `d/dx a^u` | `a^u * ln(a) * u'` | 底必须**可证正**（`e` 或正数） |
| `∫ a^u dx` | `a^u / (k ln a)`（`u` 线性，斜率 `k`） | 底正且 ≠ 1 |
| `x^x` | `refused:` 点名需要 `u > 0` | 内核只能表达 `!=` 形式的域 |
| `(-2)^x` | `refused:` 点名底必须为正 | 不是实函数 |
| `1^x` | `refused:` 点名底不能为 1 | `∫1^x` 是 `x`，不是 `a^x/ln(1)` |

`ln(e)` 顺带折成 `1`：`e` 不是有理数，有理快路径看不见它，于是每个指数导数
都印成 `e^x * ln(e)`——真命题，但把该内核做的一步留给了读者。

**`1/x^k` 的两个写法两个判决。** `x^(-2)` 能积，`1/x^2` 不能——后者落到部分分式，
那里拒绝重复线性因子。同一个积分的两种拼写给出两个答案，是最难解释的一类不一致。
现在两者都走幂律，并且**极点照旧进 `cst_math_conditions()`**：把 `x != 0` 藏起来的
反导数会让推导跨过它。

**过程中的一个真坑**：第一版用 `pow_node(base, exp+1)` 建 `x^(-1)`，而 `pow_node`
的 `exp` 字段用 `-1` 当**符号指数**哨兵，于是 `x^-1` 被当成 `x^u`，`-1/x` 求导回来
是 `4/x^3`。内核自己的「反向求导自验」挡住它并拒绝输出——这正是那条红线的作用。

**验收**：`tests/test_math_kernel` 248 → **272 项 0 失败**，`math_eval` 260/260；
新加的积分全部通过有限差分复核（两点各一次）。
仍拒绝：`∫ sin^2(x)`、`∫ sin(x^2)`、`∫ sin(x)*cos(x)`、`∫ 1/sqrt(1-x^2)`、
`∫ 1/(x^2+2x+1)`（分母展开后才看得见的重复因子），都点名原因。

### J. 线性代换 `∫f(ax+b)` —— **已完成（2026-11-13）**

`∫ sin 2x` 原来被拒，理由是「compound argument (that needs substitution)」。
这句话**对数学说错了**：线性参数的代换就是除以斜率，精确、可验证、不需要 CAS。

```
∫ sin 2x dx     = -1/2*cos(2*x)
∫ cos 3x dx     = 1/3*sin(3*x)
∫ sin(2x+1) dx  = -1/2*cos(2*x + 1)
∫ cos(x/2) dx   = 2*sin(1/2*x)
∫ exp 2x dx     = 1/2*exp(2*x)
∫ tan 2x dx     = -1/2*ln(cos(2*x))
```

「线性」用内核唯一能诚实判定的方式判：对参数求导，看结果是不是非零有理数。
`sin(x^2)`、`sin(sqrt(x))` 仍然拒绝，错误信息改成说清「实现了哪一种代换」，
而不是让人以为一种都没有。

**旧测试本身就是那个 bug 的书面版本**：它断言 `sin(2*x)` 必须被拒。断言搬到了
非线性那一侧，拒绝仍然被钉住，只是钉在了还成立的地方。

**一处没有关闭也没假装关闭的缺口**：`-ln(cos u)` 只在 `cos u > 0` 时是 `tan u`
的原函数。内核的域断言只有 `!=`，也没有 abs 原子，所以在 `cos u < 0` 的区间上
诚实答案应是 `-ln|cos u|`。这在本次改动**之前**就是 `∫tan x` 的状态，写进这里
而不是抹平。

## 已完成验证记录

```bash
make hermit                  # 通过，仅两个预存在的 draw_todo_f / draw_topbar_f 警告
make check                   # 全绿：test_math_kernel 272 checks 0 failures，
                             #        math_eval 260/260 (100%)，其余全部 OK
./hermit --version           # 1.1.1
```

**未能验证**：`make asan` / UBSan 构建在本机跑不起来——`libasan.so.8.0.0` 与 UBSan
运行时不在这台机器的 multilib 路径里，链接阶段就失败了（`collect2: error: ld`）。
这不是代码问题，但意味着**新增的 `i128_nth_root()` 整数牛顿法没有经过 sanitizer
复核**，只经过了边界用例（`0^(1/3)`、`1^(1/5)`、`1024^(1/10)`、负分数指数、
`sin(1000000*pi)`）与 `-Wall -Wextra` 干净编译。换一台有 sanitizer 运行时的机器
应先补跑 `make asan`。

端到端（真实 TokenHub `deepseek/deepseek-flash`）：

| 任务 | 耗时 | 结果 |
|---|---|---|
| `d/dx (x² sin x)`，x=1.3 数值检验 | 27 s | 答案正确；Richardson 外推差 1.6e-10；FTC+Simpson 差 1.3e-14 |
| Σk² 归纳证明，n=7/20 数值检验 | 61 s | 170 行证明；模型自查并纠正两处自己的错误 |

## 仓库清理（2026-11）

清掉三个已废弃的前端与它们留下的构建、脚本、文档和 ignore 条目。删除前都在
`git rm` 里，可整批回滚。

**删除**

| 路径 | 说明 |
|---|---|
| `archive/`（143 文件，约 2.1M） | `qt-app/`（Qt Quick）、`desktop-tauri/`、`web-spa/` 三套不再交付的前端 |
| `docs/screenshots/`（10 PNG，776K） | 全部是 archive 里 TUI/前端的截图 |
| `docs/review-2026-11.html` | 一次性评审稿 |
| `scripts/build_apk_android.sh`、`gradle-android-init.gradle` | Qt APK 打包，依赖已删的 `app/android/` |
| `scripts/package_windows_app.sh`、`qt6-host.nix` | Qt6 MSYS2 桌面打包 |

**保留**：`scripts/build_android.sh` + `build_third_party_android.sh`（`--web`
API 的 NDK 交叉编译，仍在用）、`src/tui_stub.c`（`CST_BUILD_TUI=OFF` 时的空实现）、
`docs/archive/theory_tool_cst.md`（`scripts/replay_starvation.sh` 仍在读）。

**改到的引用**

- 构建：`CMakeLists.txt` 去掉 `CST_BUILD_APP` option 与 `add_subdirectory(archive/qt-app)`；
  `default.nix` 去掉 `-DCST_BUILD_APP=ON`、`installPhase` 不再 `--component app`、
  `mainProgram` 改为 `hermit`；`scripts/build_android.sh` 去掉 `-DCST_BUILD_APP=OFF`；
  `shell-win.nix` 去掉只为 Qt6 打包解 `.pkg.tar.zst` 而加的 `zstd`。
- 文档：`README.md`、`docs/README.md`、`docs/webui.md`、`docs/webui-schema.md`、
  `docs/desktop.md`（整篇重写）、`docs/android.md`（整篇重写，去掉 Qt APK 一节）
  里的 archive 引用改为「不在本仓交付物」。
- 运行时文案：`src/main.c` 的 `--web-dev` 帮助、`include/cst_webui.h` 注释、
  `web/index.html` 首页的「SPA reference」段落，统一改成 `--web-dev DIR`。
- `.gitignore`：删掉 `third_party/msys-qt6/`、`third_party/prefix-qt6-host`、
  `build-apk-android/`、`*.apk`、`*.aab`、`app/android/*`、`apps/desktop/*`；
  `libcstcore.a` 那条注释里的 `app/ links it` 也一并去掉。

**验证**：`make check` 全绿（260/260，173 checks 0 failures）；全仓
`grep` 已无 `archive/`、`CST_BUILD_APP`、已删脚本的引用。`cmake` 与 `nix` 在本机
未安装，`CMakeLists.txt` / `default.nix` / `shell-win.nix` 的改动**只做了语法与
引用检查，没有实际配置/构建过**。

## 已知问题 / 下一步

**P0 残余（优先级最高的三条）**

1. ~~**`diff x^(-1/2)` 仍是未化简的**~~ **已修**。根因不是求导，而是 atom 的指数
   只能是 `int`：`sqrt(x)` 只能当不透明原子（指数 1），于是 `sqrt(x)/sqrt(x)`
   折不成 1，`d/dx x^(-1/2)` 返回的嵌套分式也没有任何一层能合并。现在 atom 的
   指数是精确有理数 `rat_t`，`sqrt(g)` 在多项式视图里就是 `g^(1/2)`，乘除走
   factored bag（指数相加减）。结果：`d/dx x^(-1/2)` = `-1/(2*sqrt(x)^3)`，
   `sqrt(x)/sqrt(x)` = `1`，`1/x*x` 与 `x*1/x` 终于给出同一个答案（都是 `1`
   加 `domain: x != 0`）。
   **刻意保留的缺口**：`sqrt(x)^2` 不折成 `x`。那只在 x≥0 成立，而内核的域断言
   只有 `!=` 形式，表达不了不等式——折了就等于丢前提，和丢掉 `x != 0` 是同一类
   谎言。要折它得先让内核能表达 `x >= 0`。
2. **`cst_math_conditions()` 在 `diff`/`integrate` 上的语义未定**：`diff 1/x^2`
   现在会报 `domain: x != 0`，但它来自对**答案**做的约分，而不是对**原式**的约分。
   目前无害（答案在 x=0 确实无定义），但条件和答案的因果关系是间接的，需要复核
   每一条路径。
3. **`test_prompt_contract.c:81` 的 6000 字节硬上限只剩 10 字节余量**。任何提示词
   改动都会撞上它，然后大概率被人顺手调高阈值。建议改成测量并打印实际字节数，
   超过 6500 才失败——预算该有，但不该逼着人写电报体。

4. ~~**`eval` 不做分数指数的精确折叠**~~ **已修**。`eval "(27/8)^(1/3)"`
   现在给 `exact: 3/2`。根因不是 `eval`，而是三条精确开方分支
   （`poly_from_node` 的 `N_POW` 正分数指数、负分数指数，以及 `F_SQRT`）
   各自要求 `coef.d == 1`（整数底），所以 `8^(1/3)` 折、`(27/8)^(1/3)` 不折。
   有理数对开方是封闭的，判据该分别落在分子和分母上。现在合并成一个
   `rat_exact_root()` / `rat_exact_pow()`（定义在 `rat_norm` 之前，前置声明
   `rat_norm` / `rat_mul`），三条分支共用。
   守住的反面同样进了测试：`26^(1/3)`、`(1/2)^(3/2)`、`sqrt(27/8)` **不折**
   ——`i128_nth_root` 是向下取整的，跳过"根值复原底数"的检查就会把
   `26^(1/3)` 悄悄答成 2。
   顺带说明：`sqrt(27/8)` 不折是对的，它的值是无理数 1.837…；
   而 `sqrt(9/4) = 3/2` 一直就折，两者不矛盾。

**sanitizer 复核仍然缺失**：`make asan` 在本机链接失败的原因已查明——`libasan`
包装未安装，GCC 的 spec 指向不存在的 `/usr/lib64/libasan.so.8.0.0`;
`libubsan.so.1.0.0` 同样缺失。没有 clang（compiler-rt 可绕过），没有 valgrind，
sudo 需要密码。因此 `i128_nth_root()`、`i128_sqrt()` 以及本轮新增的有理指数
运算只过了边界用例和 `-Wall -Wextra` 干净编译，**没有**经过 UBSan/ASan 复核。
装齐 `libasan`/`libubsan`（或 `sudo dnf install libasan libubsan`）后应补跑。

**P1 覆盖率（按性价比）**

`upoly_t`（稠密单变量多项式 + gcd + 长除法）已就绪，是现成地基：

1. ~~**双二次降次**~~ **已完成**。`solve x^4-5x^2+4` → `x = -2 or -1 or 1 or 2`。
   关键不只是「能降次」，而是**分支部分存活时不再全有全无**：`x^4=16` 现在给
   `x = -2 or 2` 并附 `note:` 说明 `x^2 = -4` 那支无实根，而不是因为有一支为负
   就把整组答案丢掉（这正是此前 5 个用例失败的真正原因——算对了却不输出）。
   同时把三种结果分清楚了：负判别式是**结论**（`no real solution`）不是拒绝；
   非完全平方的 y 根输出精确 surd（`sqrt(3)`，不是 1.732）；需要嵌套根式时
   拒绝并**点名理由**（`why` 出参），而不是笼统说「形状不对」。
2. ~~**部分分式**~~ **已完成**。`integrate 1/(x^2+1)` → `atan(x)`。
   实现守住三条边界（都在 `math_kernel_extra.inc` 的注释里）：
   - **前置带余除法**：`deg(num) >= deg(den)` 先除出多项式商，只对真分式分解。
   - **分解范围**：有理线性因子（`up_rational_roots` + 精确长除）和
     判别式为负的二次项（配方成 `(x+shift)^2 + s`）。留数用 cover-up 精确算
     `A_i = num(r_i)/den'(r_i)`，二次项部分用精确多项式除法取剩余，不拟合系数。
   - **点名拒识**：重复因子、无有理根的二次（极点为无理数）、去掉线性因子后
     高于二次（`x^4+x+1`）全部拒绝并说明是哪一种。
   `1/(x^2+x+1)` 被拒是因为配方的 `s = 3/4`，`sqrt(3)/2` 会进 arctan 的参数——
   内核没有无理数常量表示，所以宁可不答。
   **域断言同步**：极点自动进 `cst_math_conditions()`（`domain: x != 1; x != -1`），
   与 `cancel` 同一条链。`integrate 1/(x-1)` 现在也会报 `x != 1`——之前它
   静默地把 log 的定义域扩大到了整个实轴。
   顺手修掉一处排版 bug：四处 `(rat_text(x, (char[64]){0}, 64), "字面量")`
   逗号表达式把结果丢掉了，导致拒绝消息里出现 `s = s`、`x - r` 这类占位文字。
3. ~~**分部积分（LIATE 单轮）**~~ **已完成**。覆盖 `x*exp(x)`、`x*sin(x)`、
   `x*cos(x)`、`x*ln(x)`、`x^2*ln(x)`，全部经「求导回去」验证。
   - **硬上限一轮**：`integ_node` 多了一个 `parts` 计数，进入一次后再次进入
     就直接放弃这条路径。`x^2*e^x` 要两轮，宁可拒识也不做「积了一半」——
     半成品和完整答案在推导里长得一模一样。
   - **dv 必须先自证可积**：选完 `dv` 先调普通路径积一次，成功才提交。
     `dv = sin(x^2)` 这种直接放弃，不会误入展开。
   - **`e^x*sin(x)` 明确不做**：它需要「积两次、把原积分移项」的技巧，
     属于另一类算法，不在本轮范围。
   实现中发现两处**顺序依赖**，都是真实 bug 而非口味问题：
   （a）`rest = v*du` 必须先归一化，否则 `(x^2/2)*(1/x)` 会二次进入
   by-parts 被预算挡掉，而它其实该走幂律；
   （b）`N_MUL` 分支要先试 `integrate_rational` 再试 by-parts，因为
   `1/2*x^2/(x^2+1)` 在树上是乘积、代数上是单个分式，by-parts 看不见这件事。
   ~~**已知未覆盖**：`x*atan(x)` 仍拒识~~ **已修**。诊断是对的：by-parts 的
   剩余项 `x^2/(2(1+x^2))` 在树上是乘积、代数上是单个分式，而两条改造尝试
   都失败，是因为问题不在 by-parts 里。真正的缺口在 `up_rational()`——
   它只处理 `N_DIV`，`N_MUL` 落到「整体展开为一个多项式」的默认分支，
   遇到因子里带除法就失败。补上 `(a/b)*(c/d) = (a*c)/(b*d)` 之后，
   `integrate x*atan(x)` → `1/2*x^2*atan(x) - 1/2*x + 1/2*atan(x)`。

   这一步同时照出一个**既有的静默错误**：`pf_term` 没存二次项的首项系数
   `a`，`integrate_pf_term` 便按首一二次式处理，arctan 系数算成
   `residual/sqrt(s)` 而非 `residual/(a*sqrt(s))`。对 `1/(2x^2+2)`
   （`a=2, s=1`）会得到 `atan(x)`，正确值是 `1/2*atan(x)`——差 2 倍。
   这个 bug 一直存在，只是被 `integrates_back` 拦下变成了拒识，所以从未
   输出过错误答案；`N_MUL` 规范化把它推进了更多输入路径，才显得像是回归。
   现在 `pf_term` 带 `lead` 字段，log 系数 `B/(2a)` 与 arctan 系数
   `residual/(a*sqrt(s))` 都除以 `a`。`1/(2x^2+2)` → `1/2*atan(x)`、
   `x/(2x^2+2)` → `1/4*ln(x^2+1)`。
4. ~~**Cardano**~~ **已完成**。`solve x^3-6x-6` → `x = 2^(1/3) + 4^(1/3)`。
   入口先做**首项系数归一化**（除以 `a` 不改变根），再走有理根试除，只有
   `nf == 0` 时才进 `solve_cubic_cardano()`。判别式 `D = q²/4 + p³/27` 三分：
   - **D > 0 且 D 是有理数完全平方**：`u³`、`v³` 都是有理数，
     `cbrt(u³) + cbrt(v³)` 是内核现有记号就能写出的精确闭式。这是**唯一**
     会给出答案的分支。
   - **D > 0 但 D 不是有理平方**：答案是 `cbrt(-q/2 ± sqrt(D))` 这种嵌套根式，
     内核没有化简规则，**点名拒识**（`x^3+x+1`，D=31/108）。
   - **D < 0**：casus irreducibilis，三个实根，但任何根式表达都要经过复数单位
     的立方根或 `arccos`，**点名拒识**，绝不吐浮点（`x^3-3x+1`，D=-3/4）。
   - D = 0：重根，`t = 3q/p` 与 `-3q/(2p)` 都是有理数，精确输出。

   **自检不是采样**。Cardano 根不是有理数，`exact_value()` 折叠不出来；而
   `eval_node` 拒绝「负底数 + 分数指数」，数值采样会静默跳过所有负侧样本。
   所以验算改用**精确有理恒等式**：`u³+v³ = -q` 与 `u·v = -p³/27`（注意不是
   `(u·v)³`——这正是实现时写错、被自检当场抓住的那一处，`x^3-6x-6` 因此一度
   被拒）。这两条在有理算术里成立就强制 `t = u+v` 满足 `t³+pt+q = 0`，是证明
   而非抽样。数值残差检查只留作代码级兜底（1e-9 相对精度）。

   三个顺带确立的约定：
   - **`p = 0`**：`u`、`v` 之一为 0，零被开方数是零项，不打印 `0^(1/3)`。
   - **负被开方数**：符号提到立方根外（`x^3+6x+2` → `2^(1/3) - 4^(1/3)`），
     否则写出的 `(-8)^(1/3)` 内核自己的求值器都读不了。
   - **统一 `^(1/3)`**：不为三次方程新造 `cbrt` 或 `\sqrt[3]{}`，复用既有的
     符号指数通路，也顺带复用下一项修好的括号规则。
5. ~~**打印机往返破损**~~ **已完成（做 Cardano 的前置）**。
   `simplify "(27/8)^(1/3)"` 原样输出 `27/8^(1/3)`，而这段文本**用内核自己的
   解析器读回来是 `27/2`**——`equiv` 实测 `DISAGREE: gap 8.889e-01`。这是符号
   系统最致命的一类缺陷：输出文本与输出语义不一致，Agent 把答案写进
   `derivation.md` 之后，下一轮读回来算的是另一个数。根因是 `N_POW` 打印底数时
   用 `node_prec(n)`，而除法的优先级恰好等于 POW 的父级要求，括号被省掉。
   现在 `print_node` 与 `print_node_latex` 都对**真分数常量底数**
   （`N_NUM && d != 1`）强制加括号，LaTeX 侧打
   `\left(\frac{a}{b}\right)^{...}`（`\frac{27}{8}^{\frac{1}{3}}` 连人读都歧义）。
   `N_DIV` 底数经查已由既有优先级机制正确加括号（`((x+1)/(x-1))^(1/3)`）。
6. ~~**`abs` 分段导数**~~ **已完成**（路径与预想不同，是更省的一条）。
   没有引入不等式引擎，也没有造 `sgn` 原子，而是用内核已有的记号写
   `d/dx |g| = g/|g| * g'`——离 0 之外它就是符号函数，而 `g/|g|` 是
   两个已存在节点的比，求值、求导、打印三条通路全都现成。
   代价是 g = 0 一点无定义，**如实发布而不是吞掉**：`cond_excluded()`
   把 `g != 0` 送进 `cst_math_conditions()`。`abs(x)` → `x/abs(x)` 配
   `domain: x != 0`；`abs(x^2-1)` → `2*x*(x^2-1)/abs(x^2-1)` 配
   `x != 1 and x != -1`（两个根都点名）。
   非多项式参数（`abs(sin(x))`）不宣称域断言：内核表达不出
   `sin(x) != 0` 这种限制，**不宣称 ≠ 宣称无限制**。
   **保留的不完美**：`abs(x^3)` 给 `x^3 != 0` 而非等价的 `x != 0`——
   `cond_excluded` 对三次因子走「整个因子 != 0」分支，不递归因式分解。
   断言更强且等价，不夸大定义域，但不够漂亮；要改需在那里递归展开。
   **顺带纠正一条旧测试**：`diff abs(x)` 原先断言「必须拒识」。那是
   能力缺口，不是关于 `|x|` 的事实——和 `x*atan(x)` 是同一类，
   现已改写为断言真实答案加域断言。

**P2 长程推理的基础设施**

不引入 ToT/MCTS（单机 C、无训练权，照抄会得到一个跑不起来的架构）。用
`derivation.md` + `undo.c` 做轻量检查点：内核报 `DISAGREE` 时回滚到该步之前的
文件快照，重新提假设。`undo.c` 已有能力，缺的是把它接到推理主循环上——这是把
「磁盘回滚」升格成「推理回溯」的唯一一步，也是吞吐量优势唯一能兑现的地方。

**P3 科学扩展**

- 依赖生态探测：`run_shell` 前查 numpy/scipy 在不在，不在就明确报告
  `ENV_MISSING`，而不是让模型在 `ImportError` 里重试几十轮
- arXiv API 封装成 HTTP 工具（title/abstract/TeX 片段）
- PDF 目前只有文本层（`src/pdf_text.c`），图表/公式图像读不出来

**明确不做**

- **不引入 sympy 当后端**：依赖面 + 它给你浮点近似却不告诉你近似了。内核的价值
  就在于可审计
- **不做 Lean/Isabelle**：MiniF2F/PutnamBench 无法测，且 Lean 4 + Mathlib 是几 GB
  的 elan 环境，与单二进制分发直接冲突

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
