# TokenHub 观测报告

只记录我们发出的请求与收到的响应。不做实现推断，不提修复方案。

| 项 | 内容 |
|---|---|
| 端点 | `https://tokenhub.tencentmaas.com/v1` |
| 日期 | 2026-11-11 |
| 客户端 | 自动化评测程序（自研，非 OpenAI 官方 SDK） |
| 实验数 | 15 组 |
| 涉及模型 | `glm-5.3`、`kimi-k3.1-pro`、`deepseek/deepseek-flash` |
| 涉及路由 | `/chat/completions`、`/responses` |

---

## 现象一：非流式请求不返回响应体

### 我们的操作

```
POST /v1/chat/completions
{"model":"glm-5.3","messages":[{"role":"user","content":"<长程算法推理题>"}],"stream":false}
```

curl 参数 `-m 110`（110 秒上限），不传 `max_tokens`。

### 观察到的现象

```
http=000  total=110.002178  size=0
```

- 110 秒内收到 **0 字节**
- 没有 HTTP 状态码（curl 报 `(28) Operation timed out`，`http_code` 为 `000`）
- 没有响应体，没有错误 JSON
- 连接未关闭，一直保持

复测将上限提到 300 秒，结果相同：`0 字节，300 秒`。

同一现象在 `/v1/responses` 上同样出现：`0 字节，140 秒`。

### 对照实验

| 变更 | 我们的操作 | 观察到的现象 |
|---|---|---|
| 换短 prompt | `"Say OK"` | `http=200  total=5.0s`，正常响应体 |
| 加 `max_tokens:500` | 同一条长题 | `http=200  total=18.6s  size=2078` |
| 加 `max_tokens:1000` | 同一条长题 | `http=200  total=34.2s  size=3746` |
| 加 `max_tokens:2000` | 同一条长题 | `http=200  total=72.9s  size=6891` |

同一端点、同一时段：短 prompt 5.0 秒返回 200；不传 `max_tokens` 的长题 110–300 秒零字节；传了 `max_tokens` 的同一长题 18.6–72.9 秒返回 200。

### 关键观察

**是否传 `max_tokens`，是本现象的唯一分界线。** 传任意值即恢复正常，耗时与 `max_tokens` 成正比（约 34 ms/token）。

---

## 现象二：HTTP 200 但正文为空

### 我们的操作

流式与非流式都试过，`max_tokens` 取默认、500、1000、2000、20000。

### 观察到的现象

响应为 `http=200`，`finish_reason:"length"`，`content` 为 0 字符，`reasoning_content` 有内容。

`max_tokens:2000` 时的完整 usage（流式，62.8 秒，收到 `[DONE]`）：

```json
{"prompt_tokens": 171, "completion_tokens": 2000, "total_tokens": 2171,
 "completion_tokens_details": {"reasoning_tokens": 2000}}
```

`max_tokens:500` 时的非流式响应（18.6 秒）：

```json
{"choices":[{"finish_reason":"length","message":{"content":"","reasoning_content":<非空>}}],
 "usage":{"completion_tokens":500,"completion_tokens_details":{"reasoning_tokens":500}}}
```

### 数据

| 实验 | 路由 | stream | max_tokens | effort | 模型 | 耗时 | reasoning | content | finish_reason |
|---|---|---|---|---|---|---|---|---|---|
| B | `/chat/completions` | true | 默认 | low | glm-5.3 | 95 s 超时 | 5252 字符 | **0** | 未返回 |
| C | `/chat/completions` | true | 默认 | — | glm-5.3 | 125 s 超时 | 7430 字符 | **0** | 未返回 |
| E | `/responses` | true | 默认 | — | glm-5.3 | 140 s 超时 | 1089 个 delta | **0** | 未返回 |
| F | `/chat/completions` | true | 默认 | — | glm-5.3 | 115 s 超时 | 6019 字符 | **0** | 未返回 |
| G | `/chat/completions` | true | 2000 | — | glm-5.3 | 62.8 s | 6315 字符 | **0** | `length` |
| H | `/chat/completions` | true | 20000 | — | glm-5.3 | 290 s 超时 | 18283 字符 | **0** | 未返回 |
| I | `/chat/completions` | true | 2000 | — | deepseek-flash | 13.3 s | 7364 字符 | **0** | `length` |
| J | `/chat/completions` | true | 2000 | — | kimi-k3.1-pro | 47.7 s | 4428 字符 | **0** | `length` |
| N500 | `/chat/completions` | false | 500 | — | glm-5.3 | 18.6 s | 非空 | **0** | `length` |
| N1000 | `/chat/completions` | false | 1000 | — | glm-5.3 | 34.2 s | 非空 | **0** | `length` |
| N2000 | `/chat/completions` | false | 2000 | — | glm-5.3 | 72.9 s | 6348 字符 | **0** | `length` |

（实验 C 换了另一道长程推导题，现象相同。）

### 关键观察

所有出现空正文的响应里，`reasoning_tokens` 精确等于 `completion_tokens` 上限，`content` 为 0 字符。

我们试过三种方式想让 content 出现，都未成功：
- `reasoning_effort:"low"`（实验 B）→ `reasoning_tokens` 仍占满
- 用提示降低题目难度（实验 F）→ 仍占满
- `max_tokens:20000`（实验 H）→ reasoning 仍在增长，未收敛

---

## 对我们评测工作的影响

我们跑的是同一套题、同一批模型、三个不同客户端。首轮记录：

| 客户端 | 记录 | 实际 |
|---|---|---|
| A | 通过（150.01 s）| 恰好在我们 150 秒上限被杀，死前已写对结果文件 |
| B | 失败（150.00 s）| 流式收到 0 个 content chunk |
| C | 失败（150.02 s）| 同上 |

**该列成绩已作废**，因为无法区分「客户端能力差异」与「网关未返回内容」。

我们在评测框架里加了 `verdict` 字段（`pass | wrong | timeout | gateway_fault`），把接入层未返回内容的情况单列，不计入得分。这样基础设施现象不会再被读成某个客户端更差。

---

## 局限

- 未查 TokenHub 官方文档，`reasoning_effort` 的取值语义我们未验证；若该参数被忽略，实验 B 的结论需修正
- 未探测是否存在其他可控制推理量的参数
- 网络经代理，未做路径隔离；但控制组（同端点同时段 5.0 秒返回 200）与失败请求（0 字节）构成对照
- **未做并发压测**，上述所有结论均为单请求串行实验
- 每个配置只跑 1 次；现象一（零字节）只在一道题上验证，现象二有第二道题复现

---

## 最小复现

```bash
KEY=<key>

# 必须用能触发长思维链的题。下面这道（431 字符）就是跑出本文所有结果的
# 那一条，建议原样使用。简单题（如 1+1）不会触发。
PROMPT='A ring has N = 1000000000 bulbs numbered 0, 1, ..., N-1, arranged
clockwise. All start off. There are M = 200000 rounds. In round k
(1 <= k <= M) every bulb whose index is a multiple of d_k toggles (on becomes
off, off becomes on). The step sizes are d_1 = 2, d_2 = 3, and for k >= 3,
d_k = (d_{k-1} + 2*d_{k-2}) mod 10000 + 1. After all M rounds, let S be the
sum of the indices of the bulbs that are on. Compute S mod 1000000007.'

# 用 jq 组请求体：PROMPT 里有换行，直接拼字符串会得到 malformed JSON。
# 之所以知道，是因为我们第一版脚本就是这么写的，被网关以 400 拒绝。

# 现象一：不传 max_tokens
jq -nc --arg p "$PROMPT" '{model:"glm-5.3",messages:[{role:"user",content:$p}],stream:false}' > /tmp/req.json
curl -sS -m 110 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d @/tmp/req.json \
  -o /dev/null -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 我们观测到：http=000 total=110.0 size=0

# 对照：传 max_tokens
jq -nc --arg p "$PROMPT" '{model:"glm-5.3",messages:[{role:"user",content:$p}],stream:false,max_tokens:500}' > /tmp/req.json
curl -sS -m 110 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d @/tmp/req.json \
  -o /tmp/r.json -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 我们观测到：http=200 total=17.3 size=1901（另一次 24.6 / 1880）
# 耗时每次不同，量级稳定；原始带尾句的 prompt 是 18.6s / 2078 字节，
# 差异来自这里少了最后一句

# 现象二
jq '{finish:.choices[0].finish_reason,
     content_len:(.choices[0].message.content|length),
     usage:.usage}' /tmp/r.json
# 我们观测到：{"finish":"length","content_len":0,
#              "usage":{"completion_tokens":500,
#              "completion_tokens_details":{"reasoning_tokens":500}}}
# 响应体里 reasoning_content 有 1456 字符，content 为 0 字符
```

## 触发条件的已知边界

我们没有系统地找阈值，只能从现有数据反推：

- `max_tokens: 500` → `reasoning_tokens` 已占满，说明单次推理量 > 500
- `max_tokens: 2000` → 仍占满，说明可能远超 2000
- `max_tokens: 20000` → 290 秒内推理仍在增长，未收敛
- 短 prompt（"Say OK"）→ 5.0 秒正常返回，不触发

更小的 `max_tokens`（100 及以下）我们尚未测，因此无法给出下限。
