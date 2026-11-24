# OCS 网课助手 + DeepSeek 搜题

给 [OCS 网课助手](https://docs.ocsjs.com)（v5.4.0）加一个内置的 DeepSeek 题库：
填自己的 API Key，题目直接发到 `api.deepseek.com` 让 `deepseek-flash` 作答，
不经过任何第三方题库网站。

## 文件

| 文件 | 说明 |
| --- | --- |
| `OCS-deepseek-v3.user.js` | 打好补丁的完整脚本（直接装这个） |
| `deepseek.patch.js` | 补丁源码，追加在 `OCS.user.js` 最后一个 IIFE 之后 |
| `serve.py` | 本地 HTTP 服务，给 ScriptCat 安装用 |

## 安装

```sh
python3 examples/ocs-deepseek/serve.py 8899
```

然后浏览器打开 `http://127.0.0.1:8899/OCS-deepseek-v3.user.js`，
ScriptCat 会拦截 `.user.js` 并弹出安装页。**覆盖原 OCS 条目**（uuid 不变）。

> `serve.py` 带 `Cache-Control: no-store`：同一个 URL 反复装到旧版是浏览器缓存
> 导致的，别去掉。

## 使用

1. 到 <https://platform.deepseek.com/api_keys> 申请 Key（`sk-...`）。
2. OCS 悬浮窗 → 通用 → **⚙️ 全局设置** → 拉到最下面 **「DeepSeek 搜题」** 分组。
3. 填 **DeepSeek API Key**（`password` 框，自动保存），点 **连接测试** 确认可用。
4. 题库配置里会多出 **「DeepSeek AI（内置）」**，和别的题库一样可单独开关。

调试入口：控制台 `__deepseekOcs.config()` / `__deepseekOcs.sync()` /
`__deepseekOcs.configs()`。

## 设计

**为什么是补丁而不是「自定义题库」**：OCS 的自定义题库配置里 Key 会明文躺在配置框里，
而且 handler 里出现 `fetch` / `GM_xmlhttpRequest` 会被风险扫描 `DANGEROUS_PATTERNS` 拦下。
所以这里往 `scripts.settings.configs` 里塞 4 个原生配置项，走 OCS 自己的
GM 存储和 UI，再把 DeepSeek 作为一条内置题库写进 `cfg.answererWrappers`
（完全复用 OCS 的并发 / 缓存 / 超时逻辑）。

**三个字符串函数**（OCS 用 `Function(src)()` 求值，取不到闭包）：

- `HANDLER` — 解析 DeepSeek 响应 → `[[题干, 答案]]`
- `PROMPT` — 系统提示词
- `MESSAGES_HANDLER` — 组装 `data.messages`，含多模态分支

### 踩过的坑

1. **判断题答案格式**：OCS 的 `resolveJudgement()` 拿答案去匹配**选项文本**
   （`对/错`、`正确/错误`、`√/×`），回 `A`/`B` 匹配不上，整题判失败。
   所以 `PROMPT` 里明确「判断题直接抄选项里的文字，不要回 A/B」。
2. **`答案 C` 没被识别**：正则 `^(?:最终|正确)?答案\s*[:：=]` 不认「答案是」。
   改成 `^(?:最终|正确)?答案(?:[\s:：=]|是|为)*(.+)$`。
3. **多选**：`isPlainAnswer()` 接受连写字母（`ABD`），所以提示词要求连写不加分隔符。
4. **面板找不到**（`lib.h` 不存在）：OCS 的导出对象上**只有 54 个键**，
   没有 `h` / `$ui`（`h` 在 `dom` 模块里，`$ui` 在 `ui` 模块里，都是内部模块）。
   早先的版本用 `lib.h(...)` 手搓 DOM 卡片，`if (!l.h) return null` 直接返回 null，
   卡片从来没被创建过。现在改成往 `scripts.settings.configs` 加**原生配置项**——
   面板渲染时本来就会遍历它，不用碰 DOM。
5. **配置项注入时机**：必须在 `start()` 的第一次 `await` **之前**加进去，
   否则面板已经渲染完。补丁跟在 OCS 主 IIFE 后面同步执行，正好赶在之前；
   挂到 `DOMContentLoaded` 上就晚了（那时 `readyState` 已是 `interactive`）。
6. **多模态 `data` 嵌套**：OCS 只在 `data` 的**顶层 key** 上认 `{handler}`，
   嵌在数组里不算。所以 `messages: { handler: MESSAGES_HANDLER }`。
7. **图片优化识别**：`isAnswererWrapperSupportImageOptimize()` 用 `/images/`
   正则测 `data` 顶层 handler，`MESSAGES_HANDLER` 里有 `env.images` → 正确识别。

### 多模态

纯文字题 `content` 是字符串（省 token）；带图题 OCS 的「图片题优化」把题图转成
`data:image/png;base64,...`，`MESSAGES_HANDLER` 拼成 OpenAI 兼容的多模态数组。
`deepseek-flash` 官方支持 JPEG/PNG/GIF/WebP。
