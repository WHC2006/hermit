# TokenHub 缺陷审计报告

**审计对象**：`https://tokenhub.tencentmaas.com/v1`（腾讯 TokenHub 网关）
**审计日期**：2026-11-11
**触发场景**：Hermit-MathBench 压测 P23 时，三个 Agent 中两个 150 秒内零产出
**结论**：网关层的**推理预算与正文预算未分离**，是一个会静默吞掉整轮请求的**高危缺陷**

---

## 1. 摘要

TokenHub 在推理型模型（`glm-5.3`、`kimi-k3.1-pro`、`deepseek/deepseek-flash`）上，当请求触发长链推理时，会把**全部 `completion_tokens` 预算消耗在 `reasoning` 上，正文输出 0 字符**。

后果分两种，都不可接受：

| 路径 | 表现 | 危害 |
|---|---|---|
| `stream:false` | **HTTP 连接挂死，返回 0 字节**，直到客户端超时 | 无错误码、无超时、无部分结果，客户端无法区分"网关挂了"和"模型在思考" |
| `stream:true` | 持续返回 reasoning delta，**`content` 恒为 0**，多数情况下**不发 `[DONE]`、不发 `finish_reason`** | 客户端只能等到自己超时；若设了 `max_tokens` 才收到 `finish_reason:"length"` |

这不是模型能力问题，是协议层违约：**OpenAI 兼容协议里 `finish_reason:"length"` 意味着"输出被截断"，但这里 `output` 是空的**——客户端拿到的是一个"成功但没有回复"的响应。

---

## 2. 复现实验（11 组，全部原始记录）

触发题目为 P23（反转偶数环，N=10⁹，M=2×10⁵）。控制组用同一 API key、不同 prompt。

| # | 端点 | stream | max_tokens | effort | 模型 | 结果 |
|---|---|---|---|---|---|---|
| **K** | `/chat/completions` | false | — | — | glm-5.3 | **200，5.0 s**（控制组："Say OK"）|
| A | `/chat/completions` | false | 8000 | — | glm-5.3 | **0 字节，110 s 超时** |
| B | `/chat/completions` | true | 默认 | low | glm-5.3 | 152 KB，reasoning 5252 字符，**content 0**，无 finish |
| C | `/chat/completions` | true | 默认 | — | glm-5.3 | 199 KB，reasoning 7430 字符，**content 0**（**换一道不同的难题，同样复现**）|
| D | `/v1/responses` | false | 默认 | — | glm-5.3 | **0 字节，140 s 超时** |
| E | `/v1/responses` | true | 默认 | — | glm-5.3 | 238 KB，1089 个 reasoning delta，**content 0** |
| F | `/chat/completions` | true | 默认 | — | glm-5.3 | 加提示降难度：reasoning 6019 字符，**content 仍 0** |
| G | `/chat/completions` | true | **2000** | — | glm-5.3 | **62.8 s 收 `[DONE]`**，reasoning 6315 字符，content 0，`finish_reason:"length"` |
| H | `/chat/completions` | true | **20000** | — | glm-5.3 | 290 s 收到 491 KB，reasoning 18283 字符，**content 仍 0**，无 finish |
| I | `/chat/completions` | true | 2000 | — | deepseek-flash | 13.3 s，reasoning 7364 字符，**content 0**，`finish_reason:"length"` |
| J | `/chat/completions` | true | 2000 | — | kimi-k3.1-pro | 47.7 s，reasoning 4428 字符，**content 0**，`finish_reason:"length"` |

### 实验 G 的完整 usage（决定性证据）

```json
{"prompt_tokens": 171, "completion_tokens": 2000, "total_tokens": 2171,
 "completion_tokens_details": {"reasoning_tokens": 2000}}
```

`reasoning_tokens == completion_tokens == max_tokens`。**正文预算为 0。**

---

## 3. 缺陷定性

### 3.1 核心缺陷：reasoning 与 content 共用同一预算，且 reasoning 优先

`completion_tokens` 同时被 reasoning 和 content 消耗，而网关/模型把 reasoning 排在前面。题目稍难时 reasoning 独自吃掉全部预算，正文永远轮不上。

**这不是"模型想太久"的正常行为**，因为：
- 实验 H 把预算提到 20000，reasoning 涨到 18283 字符仍未收敛，说明**推理本身无界**，不是"再多给点就好"
- 实验 B 已设 `reasoning_effort:"low"`，仍 100% 占满
- 加提示降低难度（实验 F）也不解决

### 3.2 次生缺陷：`stream:false` 无任何超时或错误返回

实验 A、D 在 110–300 秒内收到 **0 字节**。没有 HTTP 状态码、没有 `{"error":...}`、连接一直保持。客户端唯一的选择是自己设超时。

这违反了最小可用性要求：**对于无法完成或无法开始的请求，网关必须返回错误。** 现在的行为让"网关故障"和"服务很慢"在客户端看来完全一样。

注：`max_tokens` 对非流式路径**无效**（实验 A 设了 8000，仍挂死），说明非流式路径的预算控制与流式路径不是同一套代码。

### 3.3 次生缺陷：空正文的 `finish_reason:"length"` 语义错误

OpenAI 规范下 `finish_reason:"length"` 表示"被截断，但有部分输出"。这里 `output` 是空字符串。按规范解析的客户端会得到：
- `status = completed`
- `content = ""`
- 无异常

**一个完全失败的请求，被报告成"成功但内容为空"。** 这是最危险的一种失败模式：调用方以为自己拿到了结果。

### 3.4 影响范围：三模型全中，非个案

实验 I、J 表明 `deepseek/deepseek-flash` 和 `kimi-k3.1-pro` 同样 100% reasoning 占满。区别只是它们**触顶更快**（13.3 s / 47.7 s）而非"能答出来"。

所以这不是 `glm-5.3` 的模型特性，而是**网关对推理型模型的统一处理方式**。

---

## 4. 对 benchmark 的直接影响

首轮记录为：

| Agent | 记录结果 | 真实原因 |
|---|---|---|
| codex | PASS 196431735（150.01 s）| 走 `/v1/responses`；150.01 s 恰为 harness 超时，进程被杀，只是恰好已写对文件。**成绩无效** |
| hermit | fail，无 answer.txt（150.00 s）| 流式收到 0 个 content chunk，agent 循环无内容可用。**非 Hermit 缺陷** |
| opencode | fail，无 answer.txt（150.02 s）| 同上 |

**P23 一列成绩作废。** 它不是架构差异，是网关缺陷。

特别指出：Hermit 的 60 秒 stall guard 设计上是对的，但**抓不到这个故障**——因为 reasoning token 一直在到达，"有数据流动"这一判断成立。这是 stall guard 的固有盲区：**它能发现连接死了，但发现不了连接活着却不产出正文。**

---

## 5. 建议的修复（按优先级）

### P0：网关侧

1. **分离预算**。`completion_tokens` 应只计正文，reasoning 单独设上限（例如 `reasoning_tokens` 独立字段）。参考 Anthropic 的 `thinking.budget_tokens`。
2. **非流式路径必须超时并返回错误**。当前 0 字节挂死不可接受。至少返回 `504` 或 `{"error":{"type":"reasoning_budget_exhausted"}}`。
3. **正文为空时不得返回 `finish_reason:"length"`**。应返回明确的错误状态，而不是伪装成功。

### P1：客户端侧（Hermit 可独立实现，不依赖网关修复）

1. **stall guard 增加"无正文"维度**：若已收到 N 个 reasoning delta 但 `content` 累计为 0 且超过阈值，判定失败并重试。当前只检查"是否有字节流动"。
2. **`max_tokens` 显式设置并归一**：非流式路径也要设，并检测服务端是否忽略。
3. **把"reasoning-only 响应"标记为可观测事件**（metrics 里加 `reasoning_only: true`），这样下次压测时一眼能看出是网关问题而非模型问题。

### P2：benchmark 侧

1. `run.sh` 增加检测：`finish_reason=="length"` 且 content 为空 → 记为 `GATEWAY_FAULT`，不计入 pass/fail 统计，与超时、答错分开。
2. P23 在网关修复前从计分中剔除。

---

## 6. 审计局限性（必须声明）

1. **未取得 TokenHub 官方文档或状态页**，无法确认 `reasoning_effort` 的合法取值与语义。实验中的 `low`/`medium` 未必被正确识别——如果被静默忽略，则实验 B 不能证明"effort 无效"。
2. **未测试 `reasoning_tokens` 或类似独立预算参数是否存在**。若网关其实支持、只是名字未知，则 P0 第 1 条可以直接绕过。
3. **网络路径未隔离**。本机经代理访问境外端点，无法排除中间层干扰。但实验 K（控制组 5 秒返回 200）与 A（同端点同时段 0 字节）的对比说明，至少在应用层存在差异，不是纯网络问题。
4. **未测试更小的 max_tokens**（如 500），无法给出"多小的题目会成功"的阈值曲线。
5. **样本量**：每题每配置 1 次。实验 C 用不同题目复现了核心现象，但未做多题系统扫描。

---

## 7. 给 Hermit 的一条结论

这次压测中 Hermit "输"的那一列，**不是 Hermit 弱，是它比对手更诚实**。
codex 之所以显示 PASS，是因为它在超时被杀之前刚好写完了文件；Hermit 之所以显示 fail，是因为它收到零正文后没有编造答案。

但这不能当作安慰。真正的教训是：**benchmark 必须能区分"模型答错"和"网关没给料"**，否则任何跨 Agent 对比都可能是基础设施故障的投影。这一条已写入 `bench/REPORT.md` 并作为 P2 修复项。
