// ============================================================================
//  DeepSeek 搜题 — OCS 网课助手补丁
// ----------------------------------------------------------------------------
//  给 OCS 加一个内置的 DeepSeek 题库：填自己的 API Key，题目直接发到
//  api.deepseek.com 让 deepseek-flash 作答，不经过任何第三方题库网站。
//
//  为什么是「补丁」而不是「题库配置」：
//    OCS 本来就支持自定义题库（题库配置里贴一段 JSON），但那段 JSON 里的
//    API Key 会明文躺在配置框里，而且 handler 里出现 fetch / GM_xmlhttpRequest
//    会被风险扫描拦下。所以这里改源码：
//      1. 往「全局设置」的 configs 里塞 3 个原生配置项（Key / 模型 / 开关）
//         加 1 个测试按钮，走 OCS 自己的 GM 存储和 UI，Key 是 password 框。
//      2. 启动时把 DeepSeek 题库项同步进 cfg.answererWrappers，
//         之后的搜题流程完全复用 OCS 的并发、缓存、超时逻辑。
//
//  用法：
//    1. 到 https://platform.deepseek.com/api_keys 申请 Key（sk-...）。
//    2. OCS 悬浮窗 → 通用 → ⚙️ 全局设置 → 找到「DeepSeek 搜题」分组。
//    3. 填 Key（自动保存），点「测试连接」确认可用。
//    4. 题库配置里会出现「DeepSeek AI（内置）」，和别的题库一样可单独开关。
//
//  这个文件在 OCS.user.js 的最后那个 IIFE 之后追加。
//
//  实现注记（踩过的坑）：
//   - 早先的版本手搓 DOM 往 <script-panel-element> 里塞卡片，永远塞不进去：
//     OCS 的面板挂在一个 mode:"closed" 的 shadow root 里，而且它的导出对象
//     上并没有 h / $ui（54 个导出里只有 $、$elements、$store、CommonProject
//     等）。所以这里改成往脚本的 configs 里加原生配置项——面板渲染时本来
//     就会遍历它，不需要碰 DOM。
//   - 配置项必须在 start() 的第一次 await 之前加进去，否则面板已经渲染完。
//     本文件跟着 OCS 主 IIFE 同步执行，正好赶在之前。
// ============================================================================
(function () {
  "use strict";

  // ── 常量 ──────────────────────────────────────────────────────────────────
  var NS = "common.settings";
  var WRAPPER_NAME = "DeepSeek AI（内置）";
  var DEFAULT_MODEL = "deepseek-flash";
  var BASE_URL = "https://api.deepseek.com";

  var KEY_APIKEY = "deepseekApiKey";
  var KEY_MODEL = "deepseekModel";
  var KEY_ENABLED = "deepseekEnabled";

  /** OCS 把整个命名空间挂在自己的导出对象上（window.OCS）。 */
  function lib() {
    return typeof OCS !== "undefined" && OCS ? OCS : null;
  }
  function settingsScript() {
    var l = lib();
    var p = l && l.CommonProject;
    return p && p.scripts && p.scripts.settings ? p.scripts.settings : null;
  }

  // ── 配置读写 ──────────────────────────────────────────────────────────────
  // 值都走 cfg 的 Proxy：这三个 key 不在脚本声明的 configs 里（是后面加的），
  // 所以 Proxy 会直接落到 $store（GM 存储），读写都正确。
  function getConfig() {
    var s = settingsScript();
    if (!s || !s.cfg) return null;
    var c = s.cfg;
    var key = typeof c[KEY_APIKEY] === "string" ? c[KEY_APIKEY].trim() : "";
    var model = typeof c[KEY_MODEL] === "string" ? c[KEY_MODEL].trim() : "";
    return {
      apiKey: key,
      model: model || DEFAULT_MODEL,
      // 未设置过时默认开启（defaultValue 是 true，这里再兜一次底）。
      enabled: c[KEY_ENABLED] !== false
    };
  }

  // ── 题库项 ────────────────────────────────────────────────────────────────
  // handler 是字符串源码，OCS 用 Function(handler)() 求值，取不到本闭包。
  // 需要的东西只能通过 headers / data 传：Key 走 Authorization，模型走 data.model。
  //
  // 返回 [[题干, 答案], ...]。答案格式见 PROMPT 里的说明：单选回字母，
  // 多选回连写字母（isPlainAnswer 认），判断回选项文字，填空回原文。
  var HANDLER = [
    "return function (res) {",
    "  if (!res || !res.choices || !res.choices.length) {",
    "    var err = res && res.error && (res.error.message || res.error);",
    "    throw new Error('DeepSeek 无返回' + (err ? '：' + err : ''));",
    "  }",
    "  var msg = res.choices[0].message || {};",
    "  var text = String(msg.content || '').trim();",
    "  if (!text) throw new Error('DeepSeek 返回了空内容');",
    "  // 去掉代码块围栏和首尾引号，模型偶尔会加。",
    "  text = text.replace(/^```[a-zA-Z]*\\s*/m, '').replace(/```\\s*$/m, '').trim();",
    "  text = text.replace(/^[\\s\"'“”‘’]+|[\\s\"'“”‘’]+$/g, '');",
    "  var lines = text.split(/\\r?\\n/).map(function (s) { return s.trim(); })",
    "    .filter(function (s) { return s.length > 0; });",
    "  if (!lines.length) throw new Error('DeepSeek 返回了空内容');",
    "  // 优先取「答案：X」那一行，没有就取第一行。",
    "  var answer = lines[0];",
    "  for (var i = 0; i < lines.length; i++) {",
    "    // 三种写法都要认：「答案：B」「答案是 B」「答案为 B」。",
    "    var m = lines[i].match(/^(?:最终|正确)?答案(?:[\\s:：=]|是|为)*(.+)$/);",
    "    if (m) { answer = m[1].trim(); break; }",
    "  }",
    "  answer = answer.replace(/^[-*>\\s]+/, '').trim();",
    "  if (!answer) throw new Error('DeepSeek 没有给出答案');",
    "  return [['', answer]];",
    "};"
  ].join("\n");

  // OCS 的 env.type 是 "single" / "multiple" / "judgement" / "completion" / "unknown"。
  // 题型决定了答案该怎么写，尤其是判断题：OCS 的 resolveJudgement() 是拿答案
  // 去匹配选项文本（"对"/"错"、"正确"/"错误"、"√"/"×"），返回 "A"/"B" 匹配不上，
  // 整道题会被判成未命中。所以判断题必须直接回选项里的文字。
  var PROMPT = [
    '你是网课自动答题器。只输出结论，不要解释、不要复述题目、不要写推理过程。',
    "",
    "输出格式：只输出一行，形如",
    "答案：<结论>",
    "",
    "结论的写法按题型决定：",
    "- 单选题：选项里的那个字母，例如 B",
    "- 多选题：所有正确选项的字母连写，例如 ABD（不要逗号、不要空格、不要排序外的字符）",
    "- 判断题：直接抄选项里表示「对」或「错」的那一项的文字，",
    "  例如选项是「对/错」就回 对，是「正确/错误」就回 正确，是「√/×」就回 √。",
    "  不要回 A/B，也不要自己另造词。",
    "- 填空题 / 简答题：直接写答案内容；有多个空时用 === 分隔每个空的答案",
    "- 完全无法判断：写 不确定",
    "",
    "题目类型：${type}",
    "题目：${title}",
    "选项：${options}"
  ].join("\n");

  /**
   * 组装 data.messages。
   *
   * 纯文字题走最简格式；带图片时按 OpenAI 兼容的多模态格式发（deepseek-flash
   * 支持图片，OCS 的「图片题优化」会把题图下载并转成 data:image/png;base64）。
   *
   * 为什么用 data 顶层的 handler 而不是 `${images}` 占位符：
   * OCS 的 resolvePlaceHolder 只替换字符串，数组插进去会变成 "[object Array]"。
   * data.xxx = { handler: "..." } 是它留给复杂字段的入口，而且只认顶层 key
   * （见 defaultAnswerWrapperHandler 里对 wrapperData[key] 的判断）。
   */
  var MESSAGES_HANDLER = [
    "return function (env) {",
    "  var text = " + JSON.stringify(PROMPT) + ";",
    "  // 占位符手工替换：这段是我们自己拼的，OCS 不会再替一次。",
    "  text = text.split('${type}').join(env.type || 'unknown');",
    "  text = text.split('${title}').join(env.title || '');",
    "  text = text.split('${options}').join(env.options || '');",
    "  var imgs = Array.isArray(env.images) ? env.images : [];",
    "  var content = text;",
    "  if (imgs.length) {",
    "    // 有图就走多模态：文本块 + 若干 image_url 块。",
    "    content = [{ type: 'text', text: text }];",
    "    for (var i = 0; i < imgs.length; i++) {",
    "      if (typeof imgs[i] === 'string' && imgs[i])",
    "        content.push({ type: 'image_url', image_url: { url: imgs[i] } });",
    "    }",
    "  }",
    "  return [{ role: 'user', content: content }];",
    "};"
  ].join("\n");

  /** 按当前配置生成题库项；未启用或没 Key 时返回 null。 */
  function buildWrapper() {
    var cfg = getConfig();
    if (!cfg || !cfg.enabled || !cfg.apiKey) return null;
    return {
      name: WRAPPER_NAME,
      homepage: "https://platform.deepseek.com/",
      method: "post",
      type: "GM_xmlhttpRequest",
      contentType: "json",
      responseType: "json",
      headers: {
        "Content-Type": "application/json",
        Authorization: "Bearer " + cfg.apiKey
      },
      data: {
        model: cfg.model || DEFAULT_MODEL,
        temperature: 0,
        stream: false,
        // OCS 只在 data 的**顶层** key 上认 {handler}，嵌在数组里的不算。
        // 所以 content 在这里求值，messages 整个由这一段拼出来。
        messages: { handler: MESSAGES_HANDLER }
      },
      handler: HANDLER
    };
  }

  /**
   * 把 DeepSeek 题库同步进 cfg.answererWrappers。
   *
   * 幂等：先删同名旧项再追加。用户在题库列表里停用它
   * （disabledAnswererWrapperNames 含其名字）时不加回去，避免顶掉用户的开关。
   * 返回是否真的改了配置（没变就不写，免得 OCS 反复重渲染）。
   */
  function syncWrapper() {
    var s = settingsScript();
    if (!s || !s.cfg) return false;
    var list = Array.isArray(s.cfg.answererWrappers) ? s.cfg.answererWrappers.slice() : [];
    var idx = -1;
    for (var i = 0; i < list.length; i++) {
      if (list[i] && list[i].name === WRAPPER_NAME) {
        idx = i;
        break;
      }
    }
    var disabled = Array.isArray(s.cfg.disabledAnswererWrapperNames)
      ? s.cfg.disabledAnswererWrapperNames
      : [];
    var want = disabled.indexOf(WRAPPER_NAME) === -1 ? buildWrapper() : null;

    if (!want) {
      if (idx === -1) return false;
      list.splice(idx, 1);
      s.cfg.answererWrappers = list;
      return true;
    }
    if (idx !== -1 && JSON.stringify(list[idx]) === JSON.stringify(want)) return false;
    if (idx !== -1) list.splice(idx, 1);
    list.push(want);
    s.cfg.answererWrappers = list;
    return true;
  }

  // ── 测试连接 ──────────────────────────────────────────────────────────────
  function testConnection(apiKey, model, done) {
    if (typeof GM_xmlhttpRequest !== "function") {
      done("当前脚本管理器不支持 GM_xmlhttpRequest", false);
      return;
    }
    GM_xmlhttpRequest({
      url: BASE_URL + "/chat/completions",
      method: "POST",
      headers: {
        "Content-Type": "application/json",
        Authorization: "Bearer " + apiKey
      },
      data: JSON.stringify({
        model: model || DEFAULT_MODEL,
        temperature: 0,
        stream: false,
        messages: [{ role: "user", content: "只回复两个字：可用" }]
      }),
      responseType: "json",
      timeout: 30000,
      onload: function (res) {
        var body = res.response;
        if (typeof body === "string") {
          try {
            body = JSON.parse(body);
          } catch (e) {
            body = null;
          }
        }
        if (res.status === 200 && body && body.choices && body.choices.length) {
          done("连接成功，模型可用。", true);
        } else {
          var msg =
            (body && body.error && (body.error.message || body.error.type)) ||
            (body && body.message) ||
            "HTTP " + res.status;
          done("失败：" + msg, false);
        }
      },
      onerror: function () {
        done("网络请求失败，检查网络或代理。", false);
      },
      ontimeout: function () {
        done("请求超时。", false);
      }
    });
  }

  // ── 注入原生配置项 ────────────────────────────────────────────────────────
  /**
   * 往「⚙️ 全局设置」的脚本里加 4 个配置项。
   *
   * 必须直接改 scripts.settings.configs 这个对象本身（不能替换）：
   * configs 的 getter 会把解析结果缓存在 _resolvedConfigs 里，而
   * createConfigProxy 已经拿这个对象建过缓存了，原地加 key 才两边都看得见。
   *
   * 配置项的 label 是必需的——OCS 的 $ui.configs() 只渲染有 label 的项。
   * 值本身由 config-element 自己写进 store，不需要额外保存按钮。
   */
  function installConfigs() {
    var s = settingsScript();
    if (!s || !s.configs || s.configs[KEY_APIKEY]) return false;
    var configs = s.configs;

    configs[KEY_APIKEY] = {
      label: "DeepSeek API Key",
      separator: "DeepSeek 搜题",
      defaultValue: "",
      attrs: {
        type: "password",
        placeholder: "sk-...",
        autocomplete: "off",
        spellcheck: "false"
      }
    };
    configs[KEY_MODEL] = {
      label: "模型",
      defaultValue: DEFAULT_MODEL,
      attrs: { type: "text", placeholder: DEFAULT_MODEL, spellcheck: "false" }
    };
    configs[KEY_ENABLED] = {
      label: "启用 DeepSeek 题库",
      defaultValue: true,
      attrs: { type: "checkbox" }
    };
    configs["deepseekTest"] = {
      label: "连接测试",
      defaultValue: "测试连接",
      attrs: { type: "button" },
      onload: function (el) {
        var btn = this;
        btn.onclick = function () {
          var cfg = getConfig();
          if (!cfg || !cfg.apiKey) {
            btn.value = "请先填写 API Key";
            return;
          }
          btn.disabled = true;
          btn.value = "正在请求…";
          testConnection(cfg.apiKey, cfg.model, function (msg, ok) {
            btn.disabled = false;
            btn.value = ok ? "✅ 连接成功" : "❌ " + msg;
            if (ok) console.log("[DeepSeek] " + msg);
            else console.warn("[DeepSeek] " + msg);
          });
        };
      }
    };
    return true;
  }

  // ── 启动 ──────────────────────────────────────────────────────────────────
  /**
   * 立刻注入，不推迟到 DOMContentLoaded。
   *
   * OCS 的 start() 在第一次 await 之前就同步建好了 cfg 的 Proxy，而面板要等
   * readyState 变成 "interactive" 才渲染（见 start() 里的 mount() 调用）。
   * 本文件跟在 OCS 主 IIFE 后面同步执行，此时 Proxy 已就绪、面板还没画——
   * 正是唯一的窗口期。挂到 DOMContentLoaded 上就晚了：那个时点 readyState
   * 已经是 "interactive"，OCS 自己的 readystatechange 处理器可能先跑。
   */
  function boot() {
    if (installConfigs()) {
      // 配置项加进去了，题库项才有 Key 可读。
      syncWrapper();
    }

    // 兜底：OCS 哪天改成延迟建 cfg，轮询补一次。
    var tries = 0;
    var timer = setInterval(function () {
      var s = settingsScript();
      if (s && s.cfg) {
        if (installConfigs()) syncWrapper();
        clearInterval(timer);
      } else if (++tries > 150) {
        clearInterval(timer);
      }
    }, 200);

    // 改了 Key / 模型 / 开关，题库项跟着重建。
    try {
      if (typeof GM_addValueChangeListener === "function") {
        var resync = function () {
          syncWrapper();
        };
        GM_addValueChangeListener(NS + "." + KEY_APIKEY, resync);
        GM_addValueChangeListener(NS + "." + KEY_MODEL, resync);
        GM_addValueChangeListener(NS + "." + KEY_ENABLED, resync);
        GM_addValueChangeListener(NS + ".disabledAnswererWrapperNames", resync);
      }
    } catch (e) {}
  }

  boot();

  // 控制台调试入口。
  window.__deepseekOcs = {
    config: getConfig,
    wrapper: buildWrapper,
    configs: function () {
      var s = settingsScript();
      return s ? Object.keys(s.configs) : [];
    },
    sync: function () {
      var changed = syncWrapper();
      console.log("[DeepSeek] 同步题库:", changed);
      return changed;
    }
  };
})();
