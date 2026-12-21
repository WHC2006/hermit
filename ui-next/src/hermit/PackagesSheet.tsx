import { useCallback, useEffect, useRef, useState } from "react";
import {
  hermitApi,
  type HermitPackageCommand,
  type HermitPackageInspect,
  type HermitPackageSummary,
  type HermitSkillInfo,
} from "./api";

type PackagesSheetProps = {
  open: boolean;
  onClose: () => void;
  onChanged?: () => Promise<void> | void;
};

function contribSummary(p: HermitPackageSummary): string {
  const c = p.contributes || {};
  const parts: string[] = [];
  if (c.tools?.length) parts.push(`${c.tools.length} 工具`);
  if (c.skills?.length) parts.push(`${c.skills.length} 技能`);
  if (c.hooks?.length) parts.push(`${c.hooks.length} 钩子`);
  if (c.prompts?.length) parts.push(`${c.prompts.length} 提示词`);
  if (c.modes?.length) parts.push(`${c.modes.length} 模式`);
  if (c.commands?.length) parts.push(`${c.commands.length} 命令`);
  return parts.join(" · ");
}

function skillName(s: unknown, i: number): string {
  if (typeof s === "string") {
    const clean = s.replace(/\/+$/, "");
    const cut = clean.lastIndexOf("/");
    return cut >= 0 ? clean.slice(cut + 1) : clean;
  }
  if (s && typeof s === "object") {
    const o = s as { name?: string; path?: string; file?: string };
    return o.name || o.path || `skill-${i + 1}`;
  }
  return `skill-${i + 1}`;
}

function splitArgs(input: string): string[] {
  const out: string[] = [];
  let cur = "";
  let quote = "";
  let has = false;
  for (let i = 0; i < input.length; i++) {
    const ch = input[i];
    if (quote) {
      if (ch === quote) quote = "";
      else cur += ch;
      has = true;
    } else if (ch === '"' || ch === "'") {
      quote = ch;
      has = true;
    } else if (/\s/.test(ch)) {
      if (has) {
        out.push(cur);
        cur = "";
        has = false;
      }
    } else {
      cur += ch;
      has = true;
    }
  }
  if (has) out.push(cur);
  return out;
}

function commandKey(c: HermitPackageCommand): string {
  return `${c.package || ""}\u0000${c.name}`;
}

/** `.hmpk` package manager: upload/drag-drop, permission preview, install,
 *  enable/disable, remove and diagnostics. Scripts never run before install
 *  and explicit confirmation. */
export function PackagesSheet({ open, onClose, onChanged }: PackagesSheetProps) {
  const [packages, setPackages] = useState<HermitPackageSummary[]>([]);
  const [loading, setLoading] = useState(false);
  const [busy, setBusy] = useState<string>("");
  const [err, setErr] = useState("");
  const [note, setNote] = useState("");
  const [preview, setPreview] = useState<HermitPackageInspect | null>(null);
  const [drag, setDrag] = useState(false);
  const [commands, setCommands] = useState<HermitPackageCommand[]>([]);
  const [skills, setSkills] = useState<HermitSkillInfo[]>([]);
  const [cmdPick, setCmdPick] = useState("");
  const [cmdArgs, setCmdArgs] = useState("");
  const [cmdBusy, setCmdBusy] = useState(false);
  const [cmdErr, setCmdErr] = useState("");
  const [cmdOut, setCmdOut] = useState("");
  const fileRef = useRef<HTMLInputElement | null>(null);

  const load = useCallback(async () => {
    setLoading(true);
    setErr("");
    try {
      const r = await hermitApi.packages();
      setPackages(r.packages || []);
      try {
        const list = await hermitApi.packageCommands();
        const cmds = list.commands || [];
        setCommands(cmds);
        setCmdPick((prev) => {
          if (prev && cmds.some((c) => commandKey(c) === prev)) return prev;
          return cmds.length ? commandKey(cmds[0]) : "";
        });
      } catch {
        setCommands([]);
        setCmdPick("");
      }
      try {
        const ext = await hermitApi.extensions();
        setSkills(
          (ext.skills || []).filter(
            (x) => x.name && (!x.source || x.source.includes("package")),
          ),
        );
      } catch {
        setSkills([]);
      }
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setLoading(false);
    }
  }, []);

  useEffect(() => {
    if (!open) return;
    setPreview(null);
    setNote("");
    setCmdErr("");
    setCmdOut("");
    setCmdArgs("");
    void load();
  }, [open, load]);

  useEffect(() => {
    if (!open) return;
    const onChangedEvt = () => {
      void load();
    };
    window.addEventListener("hermit:packages-changed", onChangedEvt);
    return () =>
      window.removeEventListener("hermit:packages-changed", onChangedEvt);
  }, [open, load]);

  if (!open) return null;

  const picked =
    commands.find((c) => commandKey(c) === cmdPick) || commands[0] || null;

  const runCommand = async () => {
    if (!picked || cmdBusy) return;
    setCmdBusy(true);
    setCmdErr("");
    setCmdOut("");
    try {
      const args = splitArgs(cmdArgs.trim());
      const out = await hermitApi.runPackageCommand(
        picked.name,
        args,
        picked.package,
      );
      setCmdOut(out.output || "(无输出)");
    } catch (e) {
      setCmdErr(e instanceof Error ? e.message : String(e));
    } finally {
      setCmdBusy(false);
    }
  };

  const pickFile = async (file: File | null | undefined) => {
    if (!file) return;
    setErr("");
    setNote("");
    setBusy("inspect");
    try {
      // The upload endpoint accepts base64 through the same JSON bridge on
      // Android and raw fetch on desktop, so one path works everywhere.
      const info = await hermitApi.inspectPackage(file);
      if (!info || !info.ok || !info.staged || !info.token) {
        setPreview(null);
        setErr("不是有效的 .hmpk 包");
      } else {
        setPreview(info);
      }
    } catch (e) {
      setPreview(null);
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy("");
    }
  };

  const confirmInstall = async () => {
    if (!preview?.token) return;
    setBusy("install");
    setErr("");
    setNote("");
    try {
      await hermitApi.installPackage(preview.token);
      setNote(`已安装 ${preview.id} v${preview.version || ""}`);
      setPreview(null);
      await load();
      await onChanged?.();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy("");
    }
  };

  const mutate = async (
    id: string,
    action: "enable" | "disable" | "remove",
  ) => {
    setBusy(`${action}:${id}`);
    setErr("");
    setNote("");
    try {
      if (action === "remove") await hermitApi.removePackage(id, false);
      else await hermitApi.enablePackage(id, action === "enable");
      setNote(
        action === "remove"
          ? `已卸载 ${id}`
          : action === "enable"
            ? `已启用 ${id}`
            : `已停用 ${id}`,
      );
      await load();
      await onChanged?.();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy("");
    }
  };

  const reloadAll = async () => {
    setBusy("reload");
    setErr("");
    setNote("");
    try {
      await hermitApi.reloadPackages();
      setNote("已重新加载扩展包");
      await load();
      await onChanged?.();
    } catch (e) {
      setErr(e instanceof Error ? e.message : String(e));
    } finally {
      setBusy("");
    }
  };

  const perms = preview?.permissions || [];
  const conflicts = preview?.conflicts || [];
  const pcontrib = contribSummary(preview || { id: "" });

  return (
    <div
      className="setup-layer"
      role="dialog"
      aria-modal="true"
      aria-label="扩展包 .hmpk"
      onClick={(e) => {
        if (e.target === e.currentTarget) onClose();
      }}
    >
      <div className="setup-sheet" tabIndex={-1}>
        <div className="setup-head">
          <div>
            <h2>扩展包 (.hmpk)</h2>
            <p>
              安装前先预览清单与权限；脚本不会在确认前执行。包可提供工具、技能、模式、提示词、钩子和命令。
            </p>
          </div>
          <button
            type="button"
            className="setup-close"
            aria-label="关闭"
            onClick={onClose}
          >
            ×
          </button>
        </div>

        <div className="setup-form">
          <div
            className={`pkg-drop${drag ? " is-drag" : ""}`}
            onDragOver={(e) => {
              e.preventDefault();
              setDrag(true);
            }}
            onDragLeave={() => setDrag(false)}
            onDrop={(e) => {
              e.preventDefault();
              setDrag(false);
              void pickFile(e.dataTransfer.files?.[0]);
            }}
          >
            <div className="pkg-drop__text">
              拖入 <code>.hmpk</code> 文件，或
              <button
                type="button"
                className="setup-inline-btn"
                disabled={busy === "inspect"}
                onClick={() => fileRef.current?.click()}
              >
                {busy === "inspect" ? "校验中…" : "选择文件"}
              </button>
            </div>
            <input
              ref={fileRef}
              type="file"
              accept=".hmpk,application/zip,application/octet-stream"
              style={{ display: "none" }}
              onChange={(e) => {
                const f = e.target.files?.[0];
                e.target.value = "";
                void pickFile(f);
              }}
            />
          </div>

          {preview ? (
            <div className="pkg-preview">
              <div className="setup-section-title">安装预览</div>
              <div className="pkg-preview__title">
                {preview.name || preview.id}{" "}
                <span className="pkg-ver">v{preview.version || "?"}</span>
              </div>
              <div className="pkg-preview__meta">
                {preview.id}
                {preview.author ? ` · ${preview.author}` : ""}
                {preview.license ? ` · ${preview.license}` : ""}
              </div>
              {preview.description ? (
                <div className="setup-hint">{preview.description}</div>
              ) : null}
              {pcontrib ? (
                <div className="setup-hint">包含：{pcontrib}</div>
              ) : null}
              {preview.runtime?.engine ? (
                <div className="setup-hint">
                  运行时：{preview.runtime.engine}
                  {preview.runtime.available === false
                    ? "（当前不可用）"
                    : ""}
                </div>
              ) : null}
              <div className="setup-section-title">权限</div>
              {perms.length ? (
                <ul className="pkg-perms">
                  {perms.map((p) => (
                    <li key={p}>
                      <code>{p}</code>
                    </li>
                  ))}
                </ul>
              ) : (
                <div className="setup-hint">未声明额外权限（默认沙箱）</div>
              )}
              {conflicts.length ? (
                <div className="pkg-conflicts">
                  <strong>冲突：</strong>
                  <ul>
                    {conflicts.map((c) => (
                      <li key={c}>{c}</li>
                    ))}
                  </ul>
                </div>
              ) : null}
              <div className="pkg-actions">
                <button
                  type="button"
                  className="pkg-btn pkg-btn--primary"
                  disabled={busy === "install"}
                  onClick={() => void confirmInstall()}
                >
                  {busy === "install" ? "安装中…" : "确认安装"}
                </button>
                <button
                  type="button"
                  className="pkg-btn"
                  disabled={busy === "install"}
                  onClick={() => setPreview(null)}
                >
                  取消
                </button>
              </div>
            </div>
          ) : null}

          <div className="setup-section-title setup-hint--row">
            <span>已安装</span>
            <button
              type="button"
              className="pkg-btn"
              disabled={busy === "reload"}
              onClick={() => void reloadAll()}
            >
              {busy === "reload" ? "重载中…" : "重载"}
            </button>
          </div>

          {loading && !packages.length ? (
            <div className="setup-loading">读取中…</div>
          ) : packages.length ? (
            <div className="pkg-list">
              {packages.map((p) => {
                const summary = contribSummary(p);
                const error = p.load_error || p.hook_error || p.error || "";
                return (
                  <div className="pkg-item" key={p.id}>
                    <div className="pkg-item__head">
                      <span
                        className={`pkg-dot${p.enabled ? " is-on" : ""}`}
                        aria-hidden
                      />
                      <strong>{p.name || p.id}</strong>
                      <span className="pkg-ver">v{p.version || "?"}</span>
                      <span className="pkg-id">{p.id}</span>
                    </div>
                    {p.description ? (
                      <div className="pkg-item__desc">{p.description}</div>
                    ) : null}
                    <div className="pkg-item__meta">
                      {summary || "无贡献项"}
                      {p.permissions?.length
                        ? ` · 权限 ${p.permissions.length} 项`
                        : ""}
                      {p.enabled ? " · 已启用" : " · 已停用"}
                    </div>
                    {p.contributes?.modes?.length ||
                    p.contributes?.tools?.length ||
                    p.contributes?.skills?.length ||
                    p.contributes?.commands?.length ? (
                      <div className="pkg-item__contrib">
                        {p.contributes?.modes?.map((m) => (
                          <code key={`mode:${m.id}`}>
                            模式 {m.label || m.id}
                          </code>
                        ))}
                        {p.contributes?.tools?.map((t) => (
                          <code key={`tool:${t.name}`}>工具 {t.name}</code>
                        ))}
                        {p.contributes?.skills?.map((sk, i) => (
                          <code key={`skill:${i}`}>
                            技能 {skillName(sk, i)}
                          </code>
                        ))}
                        {p.contributes?.commands?.map((c) => (
                          <code key={`cmd:${c.name}`}>/{c.name}</code>
                        ))}
                      </div>
                    ) : null}
                    {p.permissions?.length ? (
                      <div className="pkg-item__perms">
                        {p.permissions.map((x) => (
                          <code key={x}>{x}</code>
                        ))}
                      </div>
                    ) : null}
                    {error ? (
                      <div className="pkg-item__err" role="alert">
                        {error}
                      </div>
                    ) : null}
                    <div className="pkg-actions">
                      <button
                        type="button"
                        className="pkg-btn"
                        disabled={busy === `enable:${p.id}`}
                        onClick={() =>
                          void mutate(p.id, p.enabled ? "disable" : "enable")
                        }
                      >
                        {p.enabled ? "停用" : "启用"}
                      </button>
                      <button
                        type="button"
                        className="pkg-btn pkg-btn--danger"
                        disabled={busy === `remove:${p.id}`}
                        onClick={() => void mutate(p.id, "remove")}
                      >
                        卸载
                      </button>
                    </div>
                  </div>
                );
              })}
            </div>
          ) : (
            <div className="setup-hint">
              还没有安装扩展包。也可以使用桌面 CLI：
              <code>hermit package install &lt;file.hmpk&gt;</code>
            </div>
          )}

          <div className="setup-section-title">扩展命令</div>
          {commands.length && picked ? (
            <div className="pkg-cmd">
              <div className="pkg-cmd__row">
                <select
                  aria-label="选择扩展命令"
                  value={commandKey(picked)}
                  onChange={(e) => {
                    setCmdPick(e.target.value);
                    setCmdOut("");
                    setCmdErr("");
                  }}
                >
                  {commands.map((c) => (
                    <option key={commandKey(c)} value={commandKey(c)}>
                      {c.package ? `${c.package} / ` : ""}/{c.name}
                    </option>
                  ))}
                </select>
              </div>
              {picked.description ? (
                <div className="setup-hint">{picked.description}</div>
              ) : null}
              <div className="pkg-cmd__row">
                <input
                  type="text"
                  value={cmdArgs}
                  placeholder="参数（空格分隔，支持引号）"
                  aria-label="扩展命令参数"
                  onChange={(e) => setCmdArgs(e.target.value)}
                  onKeyDown={(e) => {
                    if (e.key === "Enter") {
                      e.preventDefault();
                      void runCommand();
                    }
                  }}
                />
                <button
                  type="button"
                  className="pkg-btn pkg-btn--primary"
                  disabled={cmdBusy}
                  onClick={() => void runCommand()}
                >
                  {cmdBusy ? "运行中…" : "运行"}
                </button>
              </div>
              {cmdErr ? (
                <div className="setup-err" role="alert">
                  {cmdErr}
                </div>
              ) : null}
              {cmdOut ? (
                <pre className="pkg-cmd__out" aria-label="命令输出">
                  {cmdOut}
                </pre>
              ) : null}
            </div>
          ) : (
            <div className="setup-hint">没有加载的扩展命令。</div>
          )}

          {skills.length ? (
            <>
              <div className="setup-section-title">已注册技能</div>
              <ul className="pkg-perms pkg-skills">
                {skills.map((sk) => (
                  <li key={`${sk.source || ""}:${sk.name}`}>
                    <code>{sk.name}</code>
                    {sk.source ? (
                      <span className="pkg-item__meta"> {sk.source}</span>
                    ) : null}
                    {sk.desc ? (
                      <div className="pkg-item__desc">{sk.desc}</div>
                    ) : null}
                  </li>
                ))}
              </ul>
            </>
          ) : null}

          {err ? (
            <div className="setup-err" role="alert">
              {err}
            </div>
          ) : null}
          {note ? <div className="setup-warn">{note}</div> : null}
        </div>
      </div>
    </div>
  );
}
