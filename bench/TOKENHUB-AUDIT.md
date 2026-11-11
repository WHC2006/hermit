# TokenHub 网关缺陷审计报告

| 项 | 内容 |
|---|---|
| 审计对象 | `https://tokenhub.tencentmaas.com/v1` |
| 审计日期 | 2026-11-11 |
| 触发场景 | 自动化评测客户端进行长程算法推导压测时，被评测进程大面积零产出 |
| 实验规模 | 15 组受控实验，跨 3 个模型、2 条 API 路由、流式/非流式两条路径 |

## 结论分级

| 级别 | 缺陷 | 是否有争议 |
|---|---|---|
| **P0** | 非流式路径在**未显式指定 `max_tokens`** 时，长推理请求返回 **0 字节并保持连接**，无状态码、无错误体、无超时 | **无争议**，纯网关实现缺陷 |
| **P1** | 推理预算吃满时返回 `finish_reason:"length"` 且正文为空，HTTP 200，下游无法与正常空回复区分 | 协议层面可辩解，体验层面不可接受 |
| **P2** | 无独立推理预算参数，`reasoning_effort` 对最终结果无效 | 属功能缺失，非缺陷 |

---

## 摘要

两类现象，性质完全不同，建议分开看：

**现象一（P0，无争议）**：非流式请求在**不传 `max_tokens`** 时，只要题目触发长推理，网关返回 0 字节并一直保持连接，直到客户端自己放弃。客户端拿不到 HTTP 状态码，无法区分"网关故障"和"服务很慢"。这是反向代理层缺少上游读超时保护的典型表现。

**现象二（P1，可辩解但需处理）**：推理模型的 `reasoning_tokens` 与 `content` 共用 `completion_tokens` 预算。题目较难时推理独占全部预算，正文输出 0 字符，但网关返回 HTTP 200 + `finish_reason:"length"`。按 OpenAI 规范 `max_tokens` 确实包含推理，故"截断"本身合规；**但返回空正文却报告成功完成，会让下游状态机误判**，且用户为 2000 个 completion tokens 付费却未获得任何字符产出。

---

## 1. 复现实验

触发题为一道长程算法组合推理题（编号 P23，题面为圆环奇偶翻转 + 递推步长序列，N=10⁹，M=2×10⁵）。控制组用相同 key、不同 prompt。

### 1.1 P0：非流式挂死

| # | 端点 | max_tokens | 结果 |
|---|---|---|---|
| **K** | `/chat/completions` | — | **控制组**（短 prompt "Say OK"）：**200，5.0 s** |
| A | `/chat/completions` | **未指定** | **0 字节，110 s 超时** |
| A2 | `/chat/completions` | **未指定**（复测） | **0 字节，300 s 超时** |
| D | `/v1/responses` | **未指定** | **0 字节，140 s 超时** |
| **N500** | `/chat/completions` | **500** | **200，18.6 s**，size 2078 |
| **N1000** | `/chat/completions` | **1000** | **200，34.2 s**，size 3746 |
| **N2000** | `/chat/completions` | **2000** | **200，72.9 s**，size 6891 |

**关键观察**：显式给出 `max_tokens` 后，非流式路径**立即恢复正常**——返回 200、有完整 JSON 体、耗时与 max_tokens 成正比（约 34 ms/token）。

这排除了"上游模型太慢"的解释，把问题精确锁定在**默认无上限时的连接管理**：不传 `max_tokens` 时网关既不设默认上限，也不设读超时，于是上游一直产 token、网关一直等，客户端永远拿不到响应。

### 1.2 P1：推理占满预算，正文为 0

| # | 端点 | stream | max_tokens | effort | 模型 | 结果 |
|---|---|---|---|---|---|---|
| B | `/chat/completions` | true | 默认 | low | glm-5.3 | 152 KB，reasoning 5252 字符，**content 0** |
| C | `/chat/completions` | true | 默认 | — | glm-5.3 | 199 KB，reasoning 7430 字符，**content 0**（**换一道不同的难题，同样复现**）|
| E | `/v1/responses` | true | 默认 | — | glm-5.3 | 238 KB，1089 个 reasoning delta，**content 0** |
| F | `/chat/completions` | true | 默认 | — | glm-5.3 | 加提示降难度：reasoning 6019 字符，**content 仍 0** |
| G | `/chat/completions` | true | **2000** | — | glm-5.3 | 62.8 s 收 `[DONE]`，content 0，`finish_reason:"length"` |
| H | `/chat/completions` | true | **20000** | — | glm-5.3 | 290 s 收 491 KB，reasoning 18283 字符，**content 仍 0**，无 finish |
| I | `/chat/completions` | true | 2000 | — | deepseek-flash | 13.3 s，reasoning 7364 字符，**content 0** |
| J | `/chat/completions` | true | 2000 | — | kimi-k3.1-pro | 47.7 s，reasoning 4428 字符，**content 0** |

### 1.3 决定性证据：Usage

实验 G（流式，max_tokens=2000）：

```json
{"prompt_tokens": 171, "completion_tokens": 2000, "total_tokens": 2171,
 "completion_tokens_details": {"reasoning_tokens": 2000}}
```

实验 N500 / N1000 / N2000（非流式）同样精确对齐：`completion_tokens == reasoning_tokens == max_tokens`，正文 0 字符。

即 **`reasoning_tokens` 精确等于 `completion_tokens` 上限，正文预算为 0**。

---

## 2. 缺陷定性

### 2.1 P0：非流式默认路径缺少上游读超时（无争议）

实验 A / A2 / D 在 110–300 秒内收到 **0 字节**：无 HTTP 状态码、无 `{"error":...}`、连接保持。

对照实验 N500/N1000/N2000 立即正常返回，说明**网关本身工作正常，问题只在"未指定 max_tokens"这条默认路径上**。

任何生产级反向代理（Envoy / Nginx / Kong）都应配置 upstream read timeout，超时返回标准 `504 Gateway Timeout`。"保持连接却零字节悬挂"会让调用方连接池、worker 线程在并发下被逐步耗尽，是典型的雪崩诱因。**这是本次审计中唯一没有辩解空间的缺陷，建议列为最高优先级。**

### 2.2 P1：空正文 + `finish_reason:"length"` 的静默失败

按 OpenAI 规范，`max_tokens`（或 `max_completion_tokens`）确实包含 reasoning tokens，因此"推理把预算吃满导致截断"在协议上是允许的。

但仍有三个需要处理的问题：

1. **下游无法区分**。HTTP 200 + `finish_reason:"length"` + `content:""` 在标准 SDK 里是"正常完成、内容为空"。既不抛异常、也不触发重试，任务带着空数据继续流转。生产环境应遵循 **fail-loud 优于 fail-silent**。
2. **用户为无产出付费**。`completion_tokens: 2000` 计入计费，交付 0 字符。
3. **无告警可识别**。响应中没有任何 header 或字段提示"本次因推理预算耗尽而无正文"。

### 2.3 P2：无独立推理预算，`reasoning_effort` 无效

实验 B 已设 `reasoning_effort:"low"`，推理仍 100% 占满预算；实验 F 用提示降低题目难度，仍 100% 占满；实验 H 把预算提到 20000，推理涨到 18283 字符**仍未收敛**。

说明推理量由模型内部决定，网关当前无手段约束。这是功能缺失而非缺陷，但对长推理场景的可用性影响很大。

### 2.4 影响范围

三个模型全中（glm-5.3 / kimi-k3.1-pro / deepseek-flash），两条路由全中（`/chat/completions` / `/v1/responses`）。区别只是触顶速度（13.3 s 至 290 s 不等），不是"有的模型能答出来"。

---

## 3. 修复建议

### P0（建议最高优先级，无争议）

1. **为非流式路径设置默认上游读超时**（建议 120–300 s），超时返回标准 `504` 或 `500` + JSON 错误体。当前 0 字节悬挂不可接受。
2. **若未指定 `max_tokens`，网关应施加一个默认上限**，而不是无限等待。

### P1（体验与计费）

3. **正文为空时不要伪装成正常完成**。建议在响应中附加可识别字段，例如：
   ```json
   {"choices":[{"finish_reason":"length","message":{"content":""}}],
    "tokenhub_notice":{"type":"reasoning_budget_exhausted","reasoning_tokens":2000}}
   ```
   或至少加一个 response header（如 `X-TokenHub-Notice: reasoning-budget-exhausted`），让下游能自动识别并重试。
4. **考虑计费策略**：纯推理无正文的请求是否全额计 completion 费用，建议产品侧评估。

### P2（能力增强）

5. **提供独立推理预算参数**，参考 Anthropic 的 `thinking.budget_tokens`。这样调用方可以「给推理留 4000、给正文留 4000」，从根本上避免正文饿死。

---

## 4. 对评测的影响（内部参考）

首轮评测记录为「客户端 A 通过、客户端 B 失败、客户端 C 失败」，实际是网关缺陷投影：

- 通过的那个走 `/v1/responses`，恰好在我方超时基准线上被杀，死前已写对结果文件 → **成绩无效**
- 失败的两个流式收到 0 个 content chunk，无内容可用 → **非客户端缺陷**

已修复评测框架：新增 `verdict` 字段（`pass|wrong|timeout|gateway_fault`），计分板将网关故障单列，**确保基础设施故障永远不会被读成"某个客户端更差"**。

---

## 5. 审计局限性（必须声明）

1. **未取得 TokenHub 官方文档或状态页**。`reasoning_effort` 的合法取值与语义未经验证；实验中的 `low`/`medium` 可能被静默忽略，若如此，实验 B 不能证明「effort 无效」。
2. **未探测是否存在独立的推理预算参数**。若网关已支持、只是参数名未知，P2 第 5 条可直接绕过。
3. **网络经代理访问，未做路径隔离**。但控制组实验 K（同端点同时段 5.0 s 返回 200）与实验 A（0 字节）对比，说明差异在应用层。
4. **未做并发压测**。P0 描述的"连接池耗尽导致雪崩"是基于架构经验的推断，未实测验证。
5. **样本量**：每配置 1 次。实验 C 用不同题目复现了 P1 的核心现象，但未做多题系统扫描；P0 未做多题验证。

---

## 附：最小复现

```bash
KEY=<your-key>
PROMPT='<任意长程推理题>'

# P0: 不传 max_tokens，非流式 -> 0 字节挂死
curl -sS -m 120 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d "{\"model\":\"glm-5.3\",\"messages\":[{\"role\":\"user\",\"content\":\"$PROMPT\"}],\"stream\":false}" \
  -o /dev/null -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 实测：http=000 total=110.0 size=0

# 对照：传 max_tokens，同一请求立即恢复
curl -sS -m 120 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d "{\"model\":\"glm-5.3\",\"messages\":[{\"role\":\"user\",\"content\":\"$PROMPT\"}],\"stream\":false,\"max_tokens\":500}" \
  -o /tmp/r.json -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 实测：http=200 total=18.6 size=2078

# P1: 检查空正文
jq '{finish: .choices[0].finish_reason,
     content_len: (.choices[0].message.content|length),
     usage: .usage}' /tmp/r.json
# 实测：{"finish":"length","content_len":0,
#        "usage":{"completion_tokens":500,
#                 "completion_tokens_details":{"reasoning_tokens":500}}}
```
