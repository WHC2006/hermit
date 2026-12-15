/* The composer's `/` command table.
 *
 * Composing "第二章 /usr/bin 是什么" must stay a message, so only a slash at
 * position 0 counts, and only while the first word has no space. Everything
 * here is local: a command runs in the page (or calls one cst-webui/1 route);
 * none of them is sent to the model.
 *
 * Kept as data, not as a switch, because the palette draws from it: the
 * catalogue, the composer's hint line and the palette's fuzzy match all read
 * the same array, so a command cannot exist in one place and not the other.
 */

/** @typedef {{name:string, args?:string[], help:string,
 *             run:(ctx:object, arg:string)=>void}} Command */

export function commands() {
  return [
    {
      name: "new",
      help: "新建会话",
      run: (ctx) => ctx.newSession(),
    },
    {
      name: "sessions",
      help: "会话列表",
      run: (ctx) => ctx.openDrawer("rail"),
    },
    {
      name: "rename",
      args: [],
      help: "重命名当前会话",
      run: (ctx) => ctx.renameCurrent(),
    },
    {
      name: "retry",
      help: "重新生成最后一轮",
      run: (ctx) => ctx.retry(),
    },
    {
      name: "edit",
      help: "把最后一句提问放回输入框",
      run: (ctx) => ctx.editLast(),
    },
    {
      name: "stop",
      help: "停止当前一轮",
      run: (ctx) => ctx.cancel(),
    },
    {
      name: "undo",
      help: "撤销最近一次文件写入",
      run: (ctx) => ctx.undo(),
    },
    {
      name: "compact",
      help: "压缩上下文（摘要旧消息）",
      run: (ctx) => ctx.compact(),
    },
    {
      name: "export",
      help: "导出当前会话为 Markdown",
      run: (ctx) => ctx.exportMd(),
    },
    {
      name: "copy",
      help: "复制最后一条回答",
      run: (ctx) => ctx.copyLast(),
    },
    {
      name: "diff",
      args: ["文件"],
      help: "查看工作区改动",
      run: (ctx, arg) => ctx.showDiff(arg),
    },
    {
      name: "model",
      args: [],
      help: "列出并切换模型",
      run: (ctx) => ctx.pickModel(),
    },
    {
      name: "effort",
      args: ["off", "low", "medium", "high", "max"],
      help: "推理强度",
      run: (ctx, arg) => ctx.setEffort(arg),
    },
    {
      name: "provider",
      args: [],
      help: "切换提供商",
      run: (ctx) => ctx.openSetup(""),
    },
    {
      name: "key",
      help: "设置 API key",
      run: (ctx) => ctx.openSetup(""),
    },
    {
      name: "settings",
      help: "运行设置（协议 / 工具集 / 步数）",
      run: (ctx) => ctx.openSettings(),
    },
    {
      name: "permissions",
      help: "查看 / 清除总是允许的规则",
      run: (ctx) => ctx.openPermissions(),
    },
    {
      name: "extensions",
      help: "MCP 服务器、插件与技能",
      run: (ctx) => ctx.openExtensions(),
    },
    {
      name: "workspace",
      help: "切换工作区目录",
      run: (ctx) => ctx.openWorkspace(),
    },
    {
      name: "task",
      args: ["状态", "刷新"],
      help: "后台任务与运行控制（只读 / 暂停 / 委派）",
      run: (ctx) => ctx.openTask(),
    },
    {
      name: "term",
      help: "打开交互终端（真 PTY）",
      run: (ctx) => ctx.openTerm(),
    },
    {
      name: "terminal",
      help: "打开交互终端（真 PTY）",
      run: (ctx) => ctx.openTerm(),
    },
    {
      name: "skills",
      args: [],
      help: "列出技能",
      run: (ctx) => ctx.openExtensions(),
    },
    {
      name: "skill",
      args: ["名字", "任务"],
      help: "用技能开始一轮（只给名字则等下一句）",
      run: (ctx, arg) => ctx.runSkillCmd(arg),
    },
    {
      name: "init",
      help: "让模型写一份 AGENTS.md",
      run: (ctx) => ctx.initWorkspace(),
    },
    {
      name: "approval",
      args: ["ask", "auto", "yolo"],
      help: "审批模式",
      run: (ctx, arg) => ctx.setApproval(arg),
    },
    {
      name: "plan",
      help: "计划模式（只读，不改文件）",
      run: (ctx) => ctx.setConfig({ plan_mode: true }, "计划模式"),
    },
    {
      name: "build",
      help: "退出计划模式",
      run: (ctx) => ctx.setConfig({ plan_mode: false }, "构建模式"),
    },
    {
      name: "mode",
      args: ["coding", "general", "math"],
      help: "工作模式（中途乱切建议 /new）",
      run: (ctx, arg) => ctx.setMode(arg),
    },
    {
      name: "thinking",
      args: ["on", "off"],
      help: "思考过程默认展开",
      run: (ctx, arg) => ctx.setToggle("show_thinking", arg, "思考过程"),
    },
    {
      name: "details",
      args: ["on", "off"],
      help: "工具输出默认展开",
      run: (ctx, arg) => ctx.setDetails(arg),
    },
    {
      name: "theme",
      help: "切换深色 / 浅色",
      run: (ctx) => ctx.toggleTheme(),
    },
    {
      name: "about",
      help: "版本与检查更新",
      run: (ctx) => ctx.openUpdate(),
    },
    {
      name: "help",
      help: "全部命令与快捷键",
      run: (ctx) => ctx.openPalette(),
    },
  ];
}

/** Commands whose name starts with `prefix` (or, failing that, contains it).
 * An exact match comes first: "/skill" must not be completed to "/skills". */
export function matchCommands(all, prefix) {
  const q = prefix.toLowerCase();
  if (!q) return all;
  const exact = all.filter((c) => c.name === q);
  const starts = all.filter((c) => c.name !== q && c.name.startsWith(q));
  const inside = all.filter((c) => !c.name.startsWith(q) && c.name.includes(q));
  return exact.concat(starts, inside);
}

/**
 * What the composer is currently typing as a command, or null when the value
 * is not a command line at all.
 *
 * Returns `{name, arg}` where `name` may be empty (a bare "/" opens the menu).
 * "/usr/bin 是什么" does not match (its first word is not letters only), so a
 * path at the start of a message stays a message.
 */
export function commandPrefix(value) {
  const m = /^\/([a-z]*)(?:\s([\s\S]*))?$/i.exec(value);
  if (!m) return null;
  return { name: m[1].toLowerCase(), arg: m[2] || "" };
}

/**
 * Split a submitted line into a command and its argument.
 * Returns null when the line is a normal message.
 */
export function parseCommand(line, all) {
  const p = commandPrefix(line.trim());
  if (!p || !p.name) return null; /* bare "/" is not a command */
  const cmd = all.find((c) => c.name === p.name);
  return cmd ? { cmd, arg: p.arg.trim() } : { cmd: null, name: p.name };
}
