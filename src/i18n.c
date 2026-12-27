#include "cst_i18n.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

static int g_mode = CST_LANG_AUTO;
static int g_active = CST_LANG_EN;

static const char *const STR_EN[CST_STR_COUNT] = {
    [CST_STR_NEW_SESSION] = "New session",
    [CST_STR_PLAN] = "Plan",
    [CST_STR_BUILD] = "Build",
    [CST_STR_ERR_FAILED_TURN_THREAD] = "Error: failed to start turn thread",
    [CST_STR_NO_API_KEY_FMT] = "No API key for %s yet — /key to enter one, or /provider to switch",
    [CST_STR_NEW_INSTR_SENT] = "New instruction sent; conflicting queued actions stopped.",
    [CST_STR_SIDE_ASK_INJECTED] = "(Side question conclusion injected into the main conversation)",
    [CST_STR_KEY_CONFLICTS_FMT] = "Key conflicts (the first binding wins):\n%s",
    [CST_STR_PASTE_TRUNCATED] = "(pasted text was truncated to fit the input buffer)",

    [CST_STR_TOOL] = "tool",
    [CST_STR_THOUGHT] = "Thought",
    [CST_STR_JOB_LABEL] = "job",
    [CST_STR_JOB_DONE] = "completed",
    [CST_STR_JOB_FAILED] = "failed",
    [CST_STR_JOB_CANCELLED] = "cancelled",
    [CST_STR_MORE_LINES_FMT] = "… %d more lines · /details",
    [CST_STR_JOB_MORE_FMT] = "… %d more bytes · /task or /details",

    [CST_STR_INPUT_PLACEHOLDER] = "Ask anything… type / for commands",
    [CST_STR_INPUT_BUSY_HINT] = "Enter to steer the active task, Esc to cancel",
    [CST_STR_ESC_CANCEL_SHORT] = "esc",
    [CST_STR_ATTACHING] = "attaching",
    [CST_STR_ESC_CANCEL] = "esc cancel",
    [CST_STR_WORKING] = "working",
    [CST_STR_HINT_ROW] = "/ commands   Tab mode   Enter expand card",
    [CST_STR_PALETTE_HINT] = "^P palette",
    [CST_STR_IMG_COUNT_FMT] = "%d img",
    [CST_STR_CANCELLING] = "cancelling…",

    [CST_STR_CTX] = "context",
    [CST_STR_SESSIONS] = "sessions",
    [CST_STR_CHANGES] = "changes",
    [CST_STR_NO_CHANGES] = "no uncommitted changes",
    [CST_STR_EMPTY_SESSIONS] = "(none — /new)",
    [CST_STR_MORE_SESSIONS_FMT] = "+%d earlier sessions",
    [CST_STR_FILES_MODIFIED_FMT] = "%d modified file%s",
    [CST_STR_SIDE_SOLO] = "solo",
    [CST_STR_SIDE_CHAIR] = "chair",
    [CST_STR_SIDE_MEMBER] = "member",
    [CST_STR_SIDE_OFFLINE] = "offline",
    [CST_STR_SIDE_PEERS_FMT] = ":%d  %d peer%s",
    [CST_STR_SIDE_LOGIN] = "login",
    [CST_STR_SEAT] = "seat",
    [CST_STR_K_MODE] = "mode",
    [CST_STR_K_EXPAND] = "expand",
    [CST_STR_K_LANG] = "language",
    [CST_STR_K_CMDS] = "palette",
    [CST_STR_MODE_PLAN_HINT] = "plan",

    [CST_STR_SETTINGS_TITLE] = "Settings",
    [CST_STR_SETTINGS_MODEL] = "pick or set the model",
    [CST_STR_SETTINGS_PROVIDER] = "switch API provider",
    [CST_STR_SETTINGS_KEY] = "enter or replace API key",
    [CST_STR_SETTINGS_MODE] = "working mode",
    [CST_STR_SETTINGS_EFFORT] = "reasoning effort budget",
    [CST_STR_SETTINGS_APPROVAL] = "approval: ask / auto / yolo",
    [CST_STR_SETTINGS_SANDBOX] = "shell sandbox status",
    [CST_STR_SETTINGS_PROTOCOL] = "tool-call protocol",
    [CST_STR_SETTINGS_TOOLS] = "enable or disable tools",
    [CST_STR_SETTINGS_THINKING] = "expand Thought blocks",
    [CST_STR_SETTINGS_MAX_STEPS] = "tool steps per turn",
    [CST_STR_SETTINGS_STATUS] = "full session dump",
    [CST_STR_SETTINGS_LANG] = "interface language (auto / zh / en)",
    [CST_STR_PALETTE_TITLE] = "Commands",
    [CST_STR_COMMANDS] = "Commands:",
    [CST_STR_KEYS_HEADING] = "Keys:",
    [CST_STR_KEYS_HINT_1] = "  Enter send · Esc cancel turn · Ctrl+C twice or Ctrl+D quit · Ctrl+P command palette",
    [CST_STR_KEYS_HINT_2] = "  Mouse: click cards / Thought to expand, wheel scrolls, drag copies (double-click word, triple line) · /mouse",
    [CST_STR_KEYS_HINT_3] = "  Rebind in keybinds.json next to settings.json",
    [CST_STR_MOUSE_HINT] = "Usage: /mouse [on|off]",
    [CST_STR_USAGE_LANG] = "Usage: /lang [auto|zh|en]",
    [CST_STR_LANG_SET_FMT] = "Interface language: %s (saved)",
    [CST_STR_LANG_ACTIVE_AUTO] = "auto",

    [CST_STR_HOME_TAGLINE] = "code · plan · seats",
    [CST_STR_HOME_HINT] = "tab modes   ctrl+p commands",
    [CST_STR_PARL_LOGIN] = "login",

    [CST_STR_TIP_0] = "Tab switches between Build and Plan (read-only) mode",
    [CST_STR_TIP_1] = "Shift+Tab cycles approval: ask, auto, yolo",
    [CST_STR_TIP_2] = "Ctrl+P opens the command palette",
    [CST_STR_TIP_3] = "Type @ to mention a file in your message",
    [CST_STR_TIP_4] = "/effort sets reasoning effort: none, low, medium, high, xhigh, max",
    [CST_STR_TIP_5] = "/mode general reframes the agent for non-code work",
    [CST_STR_TIP_6] = "/model lists the models your API key can use",
    [CST_STR_TIP_7] = "/undo reverts the file changes of the last turn",
    [CST_STR_TIP_8] = "/provider switches provider; keys are saved per provider",
    [CST_STR_TIP_9] = "Click a tool card or Thought to expand it",
    [CST_STR_TIP_10] = "Drag over the transcript to copy it; double-click copies a word",

    [CST_STR_SLASH_HELP] = "list commands and keys",
    [CST_STR_SLASH_NEW] = "start a new session",
    [CST_STR_SLASH_SESSION] = "pick or switch session",
    [CST_STR_SLASH_RENAME] = "name the current session",
    [CST_STR_SLASH_DELETE] = "delete a session (asks first)",
    [CST_STR_SLASH_MODEL] = "pick or set the model",
    [CST_STR_SLASH_PROVIDER] = "switch provider (asks for its key)",
    [CST_STR_SLASH_KEY] = "enter or replace the provider's API key",
    [CST_STR_SLASH_EXA] = "Exa neural search key for web_search",
    [CST_STR_SLASH_EFFORT] = "reasoning effort",
    [CST_STR_SLASH_PROTOCOL] = "pick or set the tool-call protocol",
    [CST_STR_SLASH_TOOLS] = "list or toggle tools",
    [CST_STR_SLASH_MODE] = "switch working mode (dynamic)",
    [CST_STR_SLASH_PERMISSIONS] = "show saved always-allow rules",
    [CST_STR_SLASH_SANDBOX] = "shell sandbox and labeled folders",
    [CST_STR_SLASH_APPROVAL] = "how tools get approved (Shift+Tab)",
    [CST_STR_SLASH_YOLO] = "toggle approving everything",
    [CST_STR_SLASH_SIDEBAR] = "show or hide the sidebar",
    [CST_STR_SLASH_SIDE_ASK] = "split-pane side question (read-only Q&A)",
    [CST_STR_SLASH_MOTION] = "sidebar ASCII micro-motion",
    [CST_STR_SLASH_MOUSE] = "toggle mouse support (drag copies)",
    [CST_STR_SLASH_MAX_STEPS] = "tool steps allowed per turn",
    [CST_STR_SLASH_STATUS] = "session, model, context and settings",
    [CST_STR_SLASH_SETTINGS] = "unified run settings (model, mode, approval, sandbox…)",
    [CST_STR_SLASH_REALM] = "Realm / parliament status, claim chair, join as seat, or stop service",
    [CST_STR_SLASH_COST] = "tokens, cache hit rate and estimated cost",
    [CST_STR_SLASH_TODO] = "show the agent's task list",
    [CST_STR_SLASH_UNDO] = "revert file changes of the last turn",
    [CST_STR_SLASH_RETRY] = "drop the last reply and ask again",
    [CST_STR_SLASH_DIFF] = "git status + diff of the workspace",
    [CST_STR_SLASH_COMPACT] = "summarize the context to save tokens",
    [CST_STR_SLASH_EXPORT] = "write the transcript as Markdown",
    [CST_STR_SLASH_COPY] = "copy the last reply (OSC 52)",
    [CST_STR_SLASH_ATTACH] = "send files (image, PDF, text) or clipboard text with the next message",
    [CST_STR_SLASH_INIT] = "have the agent write AGENTS.md",
    [CST_STR_SLASH_DETAILS] = "expand/collapse all tool output",
    [CST_STR_SLASH_THINKING] = "show Thought blocks expanded or collapsed",
    [CST_STR_SLASH_KEYS] = "keyboard shortcuts (keybinds.json)",
    [CST_STR_SLASH_SKILLS] = "list/install skill packs (SKILL.md)",
    [CST_STR_SLASH_PLUGINS] = "plugins and workspace trust",
    [CST_STR_SLASH_PACKAGES] = "manage .hmpk extension packages",
    [CST_STR_SLASH_MCP] = "MCP servers and their state",
    [CST_STR_SLASH_AGENTS] = "sub-agent roles and this session's runs",
    [CST_STR_SLASH_TASK] = "task controls and jobs",
    [CST_STR_SLASH_SKILL] = "run a task with a skill loaded",
    [CST_STR_SLASH_WEB] = "start the HTTP/SSE API in the background (127.0.0.1:8787)",
    [CST_STR_SLASH_FORGE] = "forge an installable APK from a JSON spec",
    [CST_STR_SLASH_LANG] = "interface language: auto / zh / en",
    [CST_STR_V_WROTE] = "Wrote",
    [CST_STR_V_EDIT_DONE] = "Edit",
    [CST_STR_V_WRITE] = "Write",
    [CST_STR_V_EDIT] = "Edit",
    [CST_STR_V_DELETED] = "Deleted",
    [CST_STR_V_DELETE] = "Delete",
    [CST_STR_V_MOVED] = "Moved",
    [CST_STR_V_MOVE] = "Move",
    [CST_STR_FILE] = "file",
    [CST_STR_SLASH_QUIT] = "quit",
};

static const char *const STR_ZH[CST_STR_COUNT] = {
    [CST_STR_NEW_SESSION] = "新会话",
    [CST_STR_PLAN] = "Plan",
    [CST_STR_BUILD] = "Build",
    [CST_STR_ERR_FAILED_TURN_THREAD] = "错误：无法启动任务线程",
    [CST_STR_NO_API_KEY_FMT] = "尚未配置 %s 的 API 密钥 — 用 /key 输入，或用 /provider 切换",
    [CST_STR_NEW_INSTR_SENT] = "已发送新指令；冲突的排队操作已停止。",
    [CST_STR_SIDE_ASK_INJECTED] = "(旁问结论已注入主对话)",
    [CST_STR_KEY_CONFLICTS_FMT] = "快捷键冲突（排在前面的生效）：\n%s",
    [CST_STR_PASTE_TRUNCATED] = "（粘贴内容超出输入缓冲区，已截断）",

    [CST_STR_TOOL] = "工具",
    [CST_STR_THOUGHT] = "思考",
    [CST_STR_JOB_LABEL] = "后台任务",
    [CST_STR_JOB_DONE] = "已完成",
    [CST_STR_JOB_FAILED] = "失败",
    [CST_STR_JOB_CANCELLED] = "已取消",
    [CST_STR_MORE_LINES_FMT] = "… 还有 %d 行 · /details 展开全部",
    [CST_STR_JOB_MORE_FMT] = "… 其余 %d 字节 · /task 或 /details 查看",

    [CST_STR_INPUT_PLACEHOLDER] = "问点什么吧… 输入 / 查看命令",
    [CST_STR_INPUT_BUSY_HINT] = "Enter 追加指令，Esc 停止当前任务",
    [CST_STR_ESC_CANCEL_SHORT] = "esc",
    [CST_STR_ATTACHING] = "正在附加文件",
    [CST_STR_ESC_CANCEL] = "esc 取消",
    [CST_STR_WORKING] = "处理中",
    [CST_STR_HINT_ROW] = "/ 命令   Tab 模式   Enter 展开卡片",
    [CST_STR_PALETTE_HINT] = "^P 命令面板",
    [CST_STR_IMG_COUNT_FMT] = "%d 张图",
    [CST_STR_CANCELLING] = "正在取消…",

    [CST_STR_CTX] = "上下文",
    [CST_STR_SESSIONS] = "会话",
    [CST_STR_CHANGES] = "改动",
    [CST_STR_NO_CHANGES] = "暂无未提交改动",
    [CST_STR_EMPTY_SESSIONS] = "（暂无 — /new）",
    [CST_STR_MORE_SESSIONS_FMT] = "+%d 更早会话",
    [CST_STR_FILES_MODIFIED_FMT] = "%d 个文件未提交",
    [CST_STR_SIDE_SOLO] = "单机",
    [CST_STR_SIDE_CHAIR] = "主席",
    [CST_STR_SIDE_MEMBER] = "成员",
    [CST_STR_SIDE_OFFLINE] = "离线",
    [CST_STR_SIDE_PEERS_FMT] = ":%d  %d 个同伴",
    [CST_STR_SIDE_LOGIN] = "登录",
    [CST_STR_SEAT] = "协同",
    [CST_STR_K_MODE] = "模式",
    [CST_STR_K_EXPAND] = "展开",
    [CST_STR_K_LANG] = "语言",
    [CST_STR_K_CMDS] = "命令面板",
    [CST_STR_MODE_PLAN_HINT] = "计划",

    [CST_STR_SETTINGS_TITLE] = "设置",
    [CST_STR_SETTINGS_MODEL] = "选择或设置模型",
    [CST_STR_SETTINGS_PROVIDER] = "切换 API 提供商",
    [CST_STR_SETTINGS_KEY] = "输入或替换 API 密钥",
    [CST_STR_SETTINGS_MODE] = "工作模式",
    [CST_STR_SETTINGS_EFFORT] = "推理强度",
    [CST_STR_SETTINGS_APPROVAL] = "审批方式：ask / auto / yolo",
    [CST_STR_SETTINGS_SANDBOX] = "Shell 沙箱状态",
    [CST_STR_SETTINGS_PROTOCOL] = "工具调用协议",
    [CST_STR_SETTINGS_TOOLS] = "启用或禁用工具",
    [CST_STR_SETTINGS_THINKING] = "展开思考块",
    [CST_STR_SETTINGS_MAX_STEPS] = "每轮最大工具步数",
    [CST_STR_SETTINGS_STATUS] = "查看完整会话信息",
    [CST_STR_SETTINGS_LANG] = "界面语言（auto / zh / en）",
    [CST_STR_PALETTE_TITLE] = "命令面板",
    [CST_STR_COMMANDS] = "命令：",
    [CST_STR_KEYS_HEADING] = "按键：",
    [CST_STR_KEYS_HINT_1] = "  Enter 发送 · Esc 停止当前任务 · 连按两次 Ctrl+C 或 Ctrl+D 退出 · Ctrl+P 命令面板",
    [CST_STR_KEYS_HINT_2] = "  鼠标：点击卡片或思考块展开 · 滚轮翻页 · 拖动选中复制（双击选词、三击选行） · /mouse",
    [CST_STR_KEYS_HINT_3] = "  在 settings.json 旁的 keybinds.json 中自定义按键",
    [CST_STR_MOUSE_HINT] = "用法：/mouse [on|off]",
    [CST_STR_USAGE_LANG] = "用法：/lang [auto|zh|en]",
    [CST_STR_LANG_SET_FMT] = "界面语言：%s（已保存）",
    [CST_STR_LANG_ACTIVE_AUTO] = "自动",

    [CST_STR_HOME_TAGLINE] = "编码 · 计划 · 协同",
    [CST_STR_HOME_HINT] = "tab 切换模式   ctrl+p 命令面板",
    [CST_STR_PARL_LOGIN] = "未登录",

    [CST_STR_TIP_0] = "Tab 在 Build 与 Plan（只读）模式之间切换",
    [CST_STR_TIP_1] = "Shift+Tab 循环切换审批方式：ask、auto、yolo",
    [CST_STR_TIP_2] = "Ctrl+P 打开命令面板",
    [CST_STR_TIP_3] = "输入 @ 在消息中引用文件",
    [CST_STR_TIP_4] = "/effort 设置推理强度：none、low、medium、high、xhigh、max",
    [CST_STR_TIP_5] = "/mode general 切换到通用非编码工作模式",
    [CST_STR_TIP_6] = "/model 列出当前 API 密钥可用的模型",
    [CST_STR_TIP_7] = "/undo 撤销上一轮的文件修改",
    [CST_STR_TIP_8] = "/provider 切换提供商；密钥按提供商分别保存",
    [CST_STR_TIP_9] = "点击工具卡片或思考块可展开详情",
    [CST_STR_TIP_10] = "在对话区拖动可选中复制；双击选中单词",

    [CST_STR_SLASH_HELP] = "列出命令和快捷键",
    [CST_STR_SLASH_NEW] = "开始新会话",
    [CST_STR_SLASH_SESSION] = "选择或切换会话",
    [CST_STR_SLASH_RENAME] = "重命名当前会话",
    [CST_STR_SLASH_DELETE] = "删除会话（会先确认）",
    [CST_STR_SLASH_MODEL] = "选择或设置模型",
    [CST_STR_SLASH_PROVIDER] = "切换提供商（需输入其密钥）",
    [CST_STR_SLASH_KEY] = "输入或替换提供商的 API 密钥",
    [CST_STR_SLASH_EXA] = "设置 web_search 的 Exa 神经搜索密钥",
    [CST_STR_SLASH_EFFORT] = "推理强度",
    [CST_STR_SLASH_PROTOCOL] = "选择或设置工具调用协议",
    [CST_STR_SLASH_TOOLS] = "列出或开关工具",
    [CST_STR_SLASH_MODE] = "切换工作模式（动态）",
    [CST_STR_SLASH_PERMISSIONS] = "查看已保存的总是允许规则",
    [CST_STR_SLASH_SANDBOX] = "Shell 沙箱与已标注目录",
    [CST_STR_SLASH_APPROVAL] = "工具审批方式（Shift+Tab）",
    [CST_STR_SLASH_YOLO] = "开关全部自动批准",
    [CST_STR_SLASH_SIDEBAR] = "显示或隐藏侧边栏",
    [CST_STR_SLASH_SIDE_ASK] = "分屏旁问（只读问答，不影响主对话）",
    [CST_STR_SLASH_MOTION] = "侧边栏字符微动效",
    [CST_STR_SLASH_MOUSE] = "开关鼠标支持（拖动选中复制）",
    [CST_STR_SLASH_MAX_STEPS] = "每轮允许的最大工具步数",
    [CST_STR_SLASH_STATUS] = "会话、模型、上下文与设置概览",
    [CST_STR_SLASH_SETTINGS] = "统一运行设置（模型、模式、审批、沙箱…）",
    [CST_STR_SLASH_REALM] = "Realm / 议会状态：申请主席、作为席位加入或停止服务",
    [CST_STR_SLASH_COST] = "Token 用量、缓存命中率与预估费用",
    [CST_STR_SLASH_TODO] = "显示智能体的任务清单",
    [CST_STR_SLASH_UNDO] = "撤销上一轮的文件修改",
    [CST_STR_SLASH_RETRY] = "丢弃上一条回复并重新提问",
    [CST_STR_SLASH_DIFF] = "查看工作区 git 状态与 diff",
    [CST_STR_SLASH_COMPACT] = "压缩上下文以节省 token",
    [CST_STR_SLASH_EXPORT] = "将对话导出为 Markdown",
    [CST_STR_SLASH_COPY] = "复制最后一条回复（OSC 52）",
    [CST_STR_SLASH_ATTACH] = "随下一条消息发送文件（图片、PDF、文本）或剪贴板文本",
    [CST_STR_SLASH_INIT] = "让智能体生成 AGENTS.md",
    [CST_STR_SLASH_DETAILS] = "展开/折叠全部工具输出",
    [CST_STR_SLASH_THINKING] = "展开或折叠思考块",
    [CST_STR_SLASH_KEYS] = "键盘快捷键（keybinds.json）",
    [CST_STR_SLASH_SKILLS] = "列出/安装技能包（SKILL.md）",
    [CST_STR_SLASH_PLUGINS] = "插件与工作区信任管理",
    [CST_STR_SLASH_PACKAGES] = "管理 .hmpk 扩展包",
    [CST_STR_SLASH_MCP] = "MCP 服务器及其状态",
    [CST_STR_SLASH_AGENTS] = "子智能体角色与本会话运行记录",
    [CST_STR_SLASH_TASK] = "任务控制与后台任务",
    [CST_STR_SLASH_SKILL] = "加载指定技能执行一个任务",
    [CST_STR_SLASH_WEB] = "在后台启动 HTTP/SSE API（127.0.0.1:8787）",
    [CST_STR_SLASH_FORGE] = "用 JSON 规格打包可安装的 APK",
    [CST_STR_SLASH_LANG] = "界面语言：auto / zh / en",
    [CST_STR_V_WROTE] = "写入",
    [CST_STR_V_EDIT_DONE] = "编辑",
    [CST_STR_V_WRITE] = "写入",
    [CST_STR_V_EDIT] = "编辑",
    [CST_STR_V_DELETED] = "删除",
    [CST_STR_V_DELETE] = "删除",
    [CST_STR_V_MOVED] = "移动",
    [CST_STR_V_MOVE] = "移动",
    [CST_STR_FILE] = "文件",
    [CST_STR_SLASH_QUIT] = "退出",
};

static int ci_cmp_n(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    unsigned char ca = (unsigned char)a[i];
    unsigned char cb = (unsigned char)b[i];
    int da = tolower(ca), db = tolower(cb);
    if (da != db || ca == 0)
      return da - db;
  }
  return 0;
}

static int ci_cmp_str(const char *a, const char *b) {
  size_t na = strlen(a), nb = strlen(b);
  size_t n = na > nb ? na : nb;
  for (size_t i = 0; i < n; i++) {
    int da = tolower((unsigned char)a[i]);
    int db = tolower((unsigned char)b[i]);
    if (da != db)
      return da - db;
  }
  return 0;
}

static int lang_from_locale(const char *s) {
  if (!s || !s[0])
    return CST_LANG_EN;
  if (ci_cmp_n(s, "zh", 2) == 0)
    return CST_LANG_ZH;
  return CST_LANG_EN;
}

static int resolve_auto(void) {
  const char *vars[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
  for (int i = 0; i < 3; i++) {
    const char *v = getenv(vars[i]);
    /* LC_ALL > LC_MESSAGES > LANG: first non-empty wins; C/C.UTF-8 map to en. */
    if (v && v[0])
      return lang_from_locale(v);
  }
  return CST_LANG_EN;
}

int cst_i18n_set(const char *lang) {
  int m = CST_LANG_AUTO;
  if (lang && lang[0]) {
    if (ci_cmp_str(lang, "auto") == 0)
      m = CST_LANG_AUTO;
    else if (ci_cmp_n(lang, "zh", 2) == 0)
      m = CST_LANG_ZH;
    else if (ci_cmp_n(lang, "en", 2) == 0)
      m = CST_LANG_EN;
    else
      return -1;
  }
  g_mode = m;
  g_active = m == CST_LANG_ZH ? CST_LANG_ZH
             : m == CST_LANG_EN ? CST_LANG_EN
                                : resolve_auto();
  return 0;
}

void cst_i18n_init(const char *saved_lang) {
  const char *env = hermit_getenv("LANG");
  if (env && env[0]) {
    if (cst_i18n_set(env) == 0)
      return;
  }
  cst_i18n_set(saved_lang ? saved_lang : "auto");
}

cst_lang_t cst_i18n_mode(void) { return (cst_lang_t)g_mode; }

int cst_i18n_active(void) { return g_active; }

const char *cst_i18n_lang_code(void) {
  return g_active == CST_LANG_ZH ? "zh-CN" : "en";
}

const char *cst_tr_lang(cst_lang_t lang, cst_str_t id) {
  int idx = (int)id;
  if (idx < 0 || idx >= CST_STR_COUNT)
    return "?";
  if (lang == CST_LANG_AUTO)
    lang = (cst_lang_t)g_active;
  const char *s = lang == CST_LANG_ZH ? STR_ZH[idx] : STR_EN[idx];
  if (!s || !s[0])
    s = STR_EN[idx];
  return s ? s : "?";
}

const char *cst_tr(cst_str_t id) {
  return cst_tr_lang((cst_lang_t)g_active, id);
}

void cst_trf(cst_str_t id, char *buf, size_t size, ...) {
  if (!buf || size == 0)
    return;
  va_list ap;
  va_start(ap, size);
  vsnprintf(buf, size, cst_tr(id), ap);
  va_end(ap);
}
