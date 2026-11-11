# TokenHub 上报稿（可直接贴）

> 使用说明：发群/提工单时贴【正文】部分即可。附件建议带
> `bench/TOKENHUB-AUDIT.md`（完整实验矩阵 + curl 复现）。
> 已做去敏：不含内部系统名、不含 API key、题目描述泛化为「长程算法推理题」。

---

## 【标题】

TokenHub 网关非流式长推理请求零字节挂死 + 推理预算耗尽导致空正文的缺陷反馈

## 【一句话】

在 `stream:false` 且未指定 `max_tokens` 时，长推理请求返回 **0 字节并保持连接**（无状态码、无错误体、无超时）；显式传 `max_tokens` 后同一请求立即恢复正常，据此定位为网关默认路径缺少上游读超时保护。

## 【正文】

老师好，

我们在把 TokenHub 接入自动化评测客户端时，对几款主流推理模型做长程算法推导压测，抓到一组网关层的问题。已做 15 组受控实验（跨 3 个模型、2 条 API 路由、流式/非流式），结论如下。

### 一、P0（无争议，建议最高优先级）：非流式默认路径零字节挂死

**现象**：

| 请求 | 结果 |
|---|---|
| `POST /v1/chat/completions`，`stream:false`，**不传 `max_tokens`** | **0 字节，110s / 300s 均超时**，无状态码 |
| `POST /v1/responses`，`stream:false`，**不传 `max_tokens`** | **0 字节，140s 超时** |
| 同上，但**传 `max_tokens: 500`** | **200，18.6s**，正常 JSON |
| 同上，**`max_tokens: 1000`** | **200，34.2s** |
| 同上，**`max_tokens: 2000`** | **200，72.9s** |
| 控制组：同端点、同时段、短 prompt | **200，5.0s** |

**关键点**：显式给出 `max_tokens` 后立即恢复，说明上游和模型本身工作正常，问题只在「未指定 `max_tokens`」这条默认路径——网关既不施加默认上限，也不设读超时。

**影响**：这类"连接保持但零字节"的行为，在客户端侧会让 HTTP 连接、worker 线程、socket 句柄被逐步占用，并发场景下可能耗尽调用方连接池。同时客户端无法区分"网关故障"和"服务在思考"，无法做正确的重试决策。

**建议**：非流式路径配置上游读超时（如 120–300s），超时返回标准 `504` 或 `500` + JSON 错误体；未指定 `max_tokens` 时施加一个默认上限。

### 二、P1（协议可辩解，但下游体验不可接受）：推理预算吃满导致空正文却报成功

**现象**：题目较难时，`reasoning_tokens` 会吃满全部 `completion_tokens` 预算，正文输出 0 字符，但响应是 HTTP 200 + `finish_reason:"length"`。

**决定性证据**（`max_tokens: 2000`）：

```json
{"usage": {"prompt_tokens": 171, "completion_tokens": 2000, "total_tokens": 2171,
           "completion_tokens_details": {"reasoning_tokens": 2000}}}
```

`reasoning_tokens == completion_tokens == max_tokens`，正文预算为 0。`max_tokens` 取 500 / 1000 / 2000 均精确对齐此规律。

**我们理解**：按 OpenAI 规范 `max_tokens` 确实包含推理 token，因此"截断"本身合规，这里不是指责协议违约。但有两个顾虑：

1. **下游状态机误判**。标准 SDK 把 `200 + finish_reason:"length"` 视为正常完成，不会抛异常也不触发重试，任务会带着空数据继续流转。生产实践里 fail-loud 优于 fail-silent。
2. **计费**：为 2000 个 completion tokens 付费，交付 0 字符正文。

**建议（任一即可）**：

- 响应中附加可识别字段，例如 `"tokenhub_notice":{"type":"reasoning_budget_exhausted","reasoning_tokens":2000}`
- 或至少加响应头 `X-TokenHub-Notice: reasoning-budget-exhausted`
- 计费策略上评估纯推理无正文请求是否全额计 completion 费用

### 三、P2（功能建议）：无独立推理预算

我们尝试过三种方式想避开正文饿死，均无效：

- `reasoning_effort: "low"` → 推理仍 100% 占满
- 用提示降低题目难度 → 推理仍 100% 占满
- `max_tokens: 20000` → 推理涨到 18283 字符仍未收敛

说明推理量由模型内部决定，当前网关无手段约束。**建议参考 Anthropic 的 `thinking.budget_tokens`，提供独立推理预算参数**，调用方即可"给推理留 4000、给正文留 4000"，从根本上解决问题。

### 四、影响范围

三个模型全中：`glm-5.3`、`kimi-k3.1-pro`、`deepseek/deepseek-flash`。
两条路由全中：`/v1/chat/completions`、`/v1/responses`。
区别只是触顶速度不同（13.3s 至 290s），不是"有的模型能答出来"。

### 五、复现方式

```bash
KEY=<your-key>
PROMPT='<任意需要长链推理的题目>'

# P0 复现：不传 max_tokens
curl -sS -m 120 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d "{\"model\":\"glm-5.3\",\"messages\":[{\"role\":\"user\",\"content\":\"$PROMPT\"}],\"stream\":false}" \
  -o /dev/null -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 实测：http=000 total=110.0 size=0

# 对照：传 max_tokens
curl -sS -m 120 -X POST 'https://tokenhub.tencentmaas.com/v1/chat/completions' \
  -H "Authorization: Bearer $KEY" -H 'Content-Type: application/json' \
  -d "{\"model\":\"glm-5.3\",\"messages\":[{\"role\":\"user\",\"content\":\"$PROMPT\"}],\"stream\":false,\"max_tokens\":500}" \
  -o /tmp/r.json -w 'http=%{http_code} total=%{time_total} size=%{size_download}\n'
# 实测：http=200 total=18.6 size=2078
```

### 六、已知局限（我们主动声明）

- 未取得 TokenHub 官方文档，`reasoning_effort` 的语义未经验证；若该参数被静默忽略，我们关于 P2 的推断需修正
- 未探测是否已存在独立的推理预算参数（若已支持，P2 可直接绕过）
- 网络经代理访问，未做路径隔离；但控制组同端点同时段 5.0s 返回，与失败请求 0 字节形成对照
- 未做并发压测，P0 中"连接池耗尽"是基于架构经验的推断，非实测
- 每配置 1 次，未做多题系统扫描

完整实验矩阵与报文记录见附件 `TOKENHUB-AUDIT.md`。辛苦转交网关/MaaS 研发团队评估，如需补充实验或提供抓包，我们随时配合。

---

## 【工单填写建议】

- **分类**：云开发 / 大模型知识引擎 / API 网关
- **标题**：`【高危】TokenHub 网关非流式长推理零字节挂死及空正文 finish_reason 异常`
- **优先级**：高（P0 部分会影响调用方可用性）
- **附件**：`TOKENHUB-AUDIT.md`

## 【预期可能的回应，及应对】

| 对方可能说 | 我们的回应 |
|---|---|
| 「模型推理久，正常现象」 | 「控制组实验 N500：同一请求加 `max_tokens:500` 后 18.6 秒正常返回。说明不是慢，是默认路径没设超时。」 |
| 「`max_tokens` 包含推理，符合 OpenAI 规范」 | 「我们不否认这点，P1 已标注为『协议可辩解』。我们的诉求只是加一个可识别的 notice 字段或 header，让下游能判断需要重试。这是 P1 而非 P0。」 |
| 「`reasoning_effort` 是我们的私有参数，不保证生效」 | 「理解。所以 P2 我们只提『建议提供独立推理预算』，没把它算作缺陷。」 |
| 「请提供更多样本」 | 「可以，我们可以针对具体模型/题目跑多轮，需要你们指定配置。」 |
