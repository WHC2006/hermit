# TokenHub 反馈（可直接贴）

> 只写我们发出的请求和收到的响应。不含实现推断、不含修复方案。
> 已去敏：不含内部系统名、不含 API key、题目泛化为「长程算法推理题」。
> 完整实验矩阵见附件 `TOKENHUB-AUDIT.md`。

---

## 【标题】

TokenHub 非流式长推理请求无响应体，及部分响应正文为空的现象反馈

## 【正文】

老师好，

我们在把 TokenHub 接入自研的自动化评测程序时，遇到两组现象，整理如下，附完整复现命令。

测试涉及 `glm-5.3`、`kimi-k3.1-pro`、`deepseek/deepseek-flash` 三个模型，`/chat/completions` 与 `/responses` 两条路由，共 15 组请求。

---

### 现象一：非流式请求不返回响应体

**我们发出的请求**：

```
POST /v1/chat/completions
{"model":"glm-5.3","messages":[{"role":"user","content":"<长程算法推理题>"}],"stream":false}
```

不传 `max_tokens`，curl `-m 110`。

**我们收到的**：

```
http=000  total=110.002178  size=0
```

110 秒内 **0 字节**。没有 HTTP 状态码（`http_code` 为 `000`），没有响应体，没有错误 JSON，连接未关闭。把上限提到 300 秒复测，结果相同。

`/v1/responses` 路由下我们观察到同样的现象：`0 字节，140 秒`。

**我们做的对照实验**：

| 我们改动的地方 | 我们收到的 |
|---|---|
| 把 prompt 换成 `"Say OK"` | `http=200  total=5.0s`，正常响应体 |
| 同一条长题，加 `max_tokens:500` | `http=200  total=18.6s  size=2078` |
| 同一条长题，加 `max_tokens:1000` | `http=200  total=34.2s  size=3746` |
| 同一条长题，加 `max_tokens:2000` | `http=200  total=72.9s  size=6891` |

**我们观察到的事实**：同一端点、同一时段，短 prompt 5.0 秒返回 200；不传 `max_tokens` 的长题 110–300 秒零字节；传了 `max_tokens` 的同一长题 18.6–72.9 秒返回 200，耗时与 `max_tokens` 大致成比例。

**我们想请教**：不传 `max_tokens` 时，客户端应该预期收到什么？我们目前拿不到状态码，无法判断该重试还是该等待。

---

### 现象二：HTTP 200，`finish_reason:"length"`，但正文为空

**我们收到的响应**（`max_tokens:500`，非流式，18.6 秒）：

```json
{"choices":[{"finish_reason":"length",
             "message":{"content":"","reasoning_content":<非空>}}],
 "usage":{"completion_tokens":500,
          "completion_tokens_details":{"reasoning_tokens":500}}}
```

`content` 为 0 字符，`reasoning_tokens` 等于 `completion_tokens` 上限。

`max_tokens:2000`、流式、62.8 秒（收到 `[DONE]`）时同样：

```json
{"usage":{"prompt_tokens":171,"completion_tokens":2000,"total_tokens":2171,
          "completion_tokens_details":{"reasoning_tokens":2000}}}
```

**我们记录的 11 组数据**：

| 路由 | stream | max_tokens | effort | 模型 | 我们观测到的耗时 | reasoning | content | finish_reason |
|---|---|---|---|---|---|---|---|---|
| `/chat/completions` | true | 默认 | low | glm-5.3 | 95s 超时 | 5252 字符 | **0** | 未收到 |
| `/chat/completions` | true | 默认 | — | glm-5.3 | 125s 超时 | 7430 字符 | **0** | 未收到 |
| `/responses` | true | 默认 | — | glm-5.3 | 140s 超时 | 1089 个 delta | **0** | 未收到 |
| `/chat/completions` | true | 默认 | — | glm-5.3 | 115s 超时 | 6019 字符 | **0** | 未收到 |
| `/chat/completions` | true | 2000 | — | glm-5.3 | 62.8s | 6315 字符 | **0** | `length` |
| `/chat/completions` | true | 20000 | — | glm-5.3 | 290s 超时 | 18283 字符 | **0** | 未收到 |
| `/chat/completions` | true | 2000 | — | deepseek-flash | 13.3s | 7364 字符 | **0** | `length` |
| `/chat/completions` | true | 2000 | — | kimi-k3.1-pro | 47.7s | 4428 字符 | **0** | `length` |
| `/chat/completions` | false | 500 | — | glm-5.3 | 18.6s | 非空 | **0** | `length` |
| `/chat/completions` | false | 1000 | — | glm-5.3 | 34.2s | 非空 | **0** | `length` |
| `/chat/completions` | false | 2000 | — | glm-5.3 | 72.9s | 6348 字符 | **0** | `length` |

（另有一组换用不同长程推导题，现象相同。）

**我们观察到的事实**：所有空正文的响应中，`reasoning_tokens` 都精确等于 `completion_tokens` 上限，`content` 为 0 字符。

**我们试过但未改变结果的三种做法**：
- 加 `reasoning_effort:"low"` → `reasoning_tokens` 仍占满
- 用提示把题目说简单一些 → 仍占满
- 把 `max_tokens` 提到 20000 → reasoning 仍在增长，290 秒未收敛

**我们想请教**：这种情况下我们的程序收到 200，会把空正文当成正常完成继续往下走。是否有字段或响应头可以让我们识别「这次没有正文」？如果没有，我们只能统一把空正文当失败重试，但那样也会误伤真正该返回空的时候。

---

### 对我们的影响

我们跑的是同一套题、同一批模型、三个不同客户端（自研）。首轮记录的对比结果是：

| 客户端 | 首轮记录 |
|---|---|
| A | 通过（150.01 s）|
| B | 失败（150.00 s）|
| C | 失败（150.02 s）|

查到上述现象后，意识到这三行无法区分「客户端能力差异」和「接入层未返回内容」，**该列成绩已作废**。

我们已在评测框架里加了独立字段，把「未拿到正文」与「答错」分开记录，不再计入得分。

---

### 我们已知的局限

- 没查 TokenHub 官方文档，`reasoning_effort` 的取值语义我们未验证；若该参数被忽略，上表中带 `low` 的那行需重新解读
- 未探测是否存在其他可控制推理量的参数
- 网络经代理，未做路径隔离；不过对照实验（同端点同时段 5.0 秒返回 200）与失败请求（0 字节）是在同一时段交替进行的
- **未做并发压测**，以上全部是单请求串行实验
- 每个配置只跑 1 次

---

### 复现命令

```bash
KEY=<key>

# PROMPT 必须是能触发长思维链的题目。我们用的是下面这道（431 字符），
# 它是我们实际跑出下述结果的那一条，建议原样使用以便结果对齐。
# 简单题（如 1+1）不会触发，无法复现。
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

如果上面这道题在你们环境里没有触发，我们再补充观测数据。我们对触发条件
的现有认知只有一条：`max_tokens` 给到 500 时 `reasoning_tokens` 就已经占满，
所以模型单次推理量应当超过 500 tokens；给到 2000 时仍占满，所以可能远超
2000。更小的 `max_tokens`（例如 100）我们尚未测。

以上是我们在客户端侧能观察到的全部内容。如果上述参数用法或场景构造有不合适的地方，也请指正，我们按你们的说明重新验证。需要补充实验或提供抓包，我们随时配合。

---

## 【工单填写】

- **分类**：云开发 / 大模型知识引擎 / API 网关
- **标题**：TokenHub 非流式长推理请求无响应体，及部分响应正文为空
- **附件**：`TOKENHUB-AUDIT.md`

## 【可能被问到的问题，我们的答法】

| 问题 | 我们的回答 |
|---|---|
| 「是不是模型推理久？」 | 「同一请求加 `max_tokens:500` 后我们收到 200，18.6 秒。快慢差异在我们这边是能观察到的。」 |
| 「`max_tokens` 包含推理，符合 OpenAI 规范」 | 「我们理解，所以现象二只请教『有没有字段能识别空正文』，没有把它归为异常。现象一和不传 `max_tokens` 有关，这部分我们想确认该预期什么。」 |
| 「`reasoning_effort` 不保证生效」 | 「明白，我们只是记录那条请求的观测结果，并在局限里注明未验证语义。」 |
| 「请提供更多样本」 | 「可以，请指定模型与配置，我们按你们的规格补跑。」 |
