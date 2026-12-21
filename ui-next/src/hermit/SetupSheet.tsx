import { useEffect, useRef, useState } from "react";
import {
  ApiError,
  hermitApi,
  type HermitMode,
  type HermitModelEntry,
  type HermitModels,
  type HermitProvider,
  type HermitState,
} from "./api";

type SetupSheetProps = {
  open: boolean;
  reason?: string;
  state?: HermitState | null;
  onClose: () => void;
  onSaved: () => Promise<void> | void;
};

/**
 * Provider / API base / model / key setup, plus the run options that are
 * otherwise only on desktop shortcuts (approval, plan/build, mode). Built as
 * an in-page sheet rather than window.prompt: Android WebView has no usable
 * prompt, and a modal that scrolls inside the IME-shrunk viewport is the
 * only shape that stays usable with the soft keyboard open.
 */
export function SetupSheet({
  open,
  reason,
  state,
  onClose,
  onSaved,
}: SetupSheetProps) {
  const [providers, setProviders] = useState<HermitProvider[]>([]);
  const [loading, setLoading] = useState(false);
  const [name, setName] = useState("");
  const [base, setBase] = useState("");
  const [model, setModel] = useState("");
  const [keyDraft, setKeyDraft] = useState("");
  const [showKey, setShowKey] = useState(false);
  const [models, setModels] = useState<HermitModelEntry[]>([]);
  const [modelsBusy, setModelsBusy] = useState(false);
  const [modelsErr, setModelsErr] = useState("");
  const [approval, setApproval] = useState("auto");
  const [mode, setMode] = useState("coding");
  const [modes, setModes] = useState<HermitMode[]>([]);
  const [plan, setPlan] = useState(false);
  const [busy, setBusy] = useState(false);
  const [err, setErr] = useState("");
  const [warning, setWarning] = useState("");
  const orig = useRef({ name: "", base: "", model: "" });
  const busyRef = useRef(false);
  const panelRef = useRef<HTMLDivElement | null>(null);
  const stRef = useRef<HermitState | null | undefined>(state);
  stRef.current = state;

  useEffect(() => {
    if (!open) return;
    let cancelled = false;
    setErr("");
    setWarning("");
    setKeyDraft("");
    setShowKey(false);
    setModels([]);
    setModelsErr("");
    setApproval(state?.approval || "auto");
    setMode(state?.mode || "coding");
    setPlan(!!state?.plan_mode);
    setLoading(true);
    void hermitApi
      .modes()
      .then((list) => {
        if (!cancelled) setModes(Array.isArray(list) ? list : []);
      })
      .catch(() => {
        if (!cancelled) setModes([]);
      });

    const pick = (p: HermitProvider) => {
      const b = (p.api_base || p.default_api_base || "").replace(/\/+$/, "");
      const m = p.model || (p.current ? state?.model || "" : "");
      setName(p.name);
      setBase(b);
      setModel(m);
      orig.current = { name: p.name, base: b, model: m };
    };

    void (async () => {
      try {
        const r = await hermitApi.providers();
        if (cancelled) return;
        const list = r.providers || [];
        setProviders(list);
        const cur = list.find((p) => p.current) || list[0];
        if (cur) pick(cur);
        else setErr("没有可用的提供商，请检查 providers.toml");
      } catch (e) {
        if (!cancelled)
          setErr(e instanceof Error ? e.message : String(e));
      } finally {
        if (!cancelled) setLoading(false);
      }
    })();
    const t = setTimeout(() => panelRef.current?.focus(), 30);
    return () => {
      cancelled = true;
      clearTimeout(t);
    };
    // Only re-read the provider list when the sheet opens. State refreshes
    // must not wipe a half-typed key while the person is editing.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [open]);

  if (!open) return null;

  const selected = providers.find((p) => p.name === name) || null;
  const hasKey = !!selected?.has_key;
  const keyEnv = selected?.key_env || "";
  const baseTrim = base.trim();
  const dirtyForModels =
    !selected?.current ||
    baseTrim !== (orig.current.base || "").replace(/\/+$/, "") ||
    !!keyDraft.trim();
  const hint = hasKey
    ? `已配置${selected?.key_from ? `（来源：${selected.key_from}）` : ""}${
        keyEnv ? `，或设环境变量 ${keyEnv}` : ""
      }`
    : `还没有 key${keyEnv ? `，或设环境变量 ${keyEnv}` : ""}`;

  const chooseProvider = (next: string) => {
    const p = providers.find((x) => x.name === next);
    if (!p) return;
    const b = (p.api_base || p.default_api_base || "").replace(/\/+$/, "");
    const m = p.model || (p.current ? state?.model || "" : "");
    setName(p.name);
    setBase(b);
    setModel(m);
    setKeyDraft("");
    setModels([]);
    setModelsErr("");
    setErr("");
    setWarning("");
    orig.current = { name: p.name, base: b, model: m };
  };

  const fetchModels = async () => {
    if (modelsBusy) return;
    setModelsBusy(true);
    setModelsErr("");
    try {
      /* On Android the JNI request is synchronous; yield once so "拉取中…"
       * paints before a slow /models call blocks the JS thread. */
      await new Promise((r) => setTimeout(r, 20));
      const r = await hermitApi.models(true);
      setModels(r.models || []);
      if (r.error || r.api_error) setModelsErr(r.error || r.api_error || "");
    } catch (e) {
      if (e instanceof ApiError) {
        const b = e.body as HermitModels | null;
        if (b?.models?.length) setModels(b.models);
        setModelsErr(e.message);
      } else {
        setModelsErr(e instanceof Error ? e.message : String(e));
      }
    } finally {
      setModelsBusy(false);
    }
  };

  const submit = async (e?: React.FormEvent) => {
    e?.preventDefault();
    if (busy || loading) return;
    setErr("");
    setWarning("");
    const p = providers.find((x) => x.name === name);
    if (!p) {
      setErr("请选择提供商");
      return;
    }
    const keyTrim = keyDraft.trim();
    if (!keyTrim && !p.has_key) {
      setErr("这个提供商还没有 API key，请填写后再保存");
      return;
    }
    const baseWant = base.trim();
    if (baseWant && !/^https?:\/\//i.test(baseWant)) {
      setErr("API 地址需要以 http:// 或 https:// 开头");
      return;
    }
    if (busyRef.current) return;
    busyRef.current = true;
    setBusy(true);
    let warn = "";
    let savedSomething = false;
    try {
      /* Same as fetchModels: let the button render "保存中…" first. */
      await new Promise((r) => setTimeout(r, 30));
      const o = orig.current;
      const nameChanged = name !== o.name;
      const baseChanged = baseWant !== (o.base || "").replace(/\/+$/, "");
      let nextModel = o.model;
      if (keyTrim || nameChanged || baseChanged) {
        const r = await hermitApi.setProvider(
          name,
          keyTrim || undefined,
          baseChanged ? baseWant : undefined,
        );
        savedSomething = true;
        if (r.warning) warn = r.warning;
        if (r.model) nextModel = r.model;
      }
      const wantModel = model.trim();
      if (wantModel && wantModel !== o.model) {
        await hermitApi.config({ model: wantModel });
        savedSomething = true;
        nextModel = wantModel;
      }
      setProviders((prev) =>
        prev.map((x) =>
          x.name === name
            ? {
                ...x,
                current: true,
                has_key: x.has_key || !!keyTrim,
                api_base: baseWant || x.default_api_base || x.api_base,
                model: nextModel,
              }
            : { ...x, current: false },
        ),
      );
      orig.current = { name, base: baseWant, model: nextModel };
      if (!wantModel && nextModel && nextModel !== model) setModel(nextModel);
      const now = stRef.current;
      if (approval !== (now?.approval || "auto"))
        await hermitApi.config({ approval });
      if (plan !== !!now?.plan_mode)
        await hermitApi.config({ plan_mode: plan });
      if (mode !== (now?.mode || "coding")) {
        try {
          await hermitApi.settings({ mode });
        } catch (ex) {
          if (ex instanceof ApiError && ex.status === 409) {
            warn = warn || "工作模式要在空闲时才能切换；其余设置已保存";
          } else {
            throw ex;
          }
        }
      }
      setWarning(warn);
      await onSaved();
      if (!warn) onClose();
    } catch (ex) {
      if (savedSomething) {
        try {
          await onSaved();
        } catch {
          /* refresh is best-effort here; the error below is what matters */
        }
      }
      if (ex instanceof ApiError && ex.needKey)
        setErr("这个提供商还需要一个 API key");
      else setErr(ex instanceof Error ? ex.message : String(ex));
    } finally {
      busyRef.current = false;
      setBusy(false);
    }
  };

  return (
    <div
      className="setup-layer"
      role="dialog"
      aria-modal="true"
      aria-label="提供商与 API key"
      onMouseDown={(e) => {
        if (e.target === e.currentTarget && !busy) onClose();
      }}
    >
      <div
        className="setup-sheet"
        ref={panelRef}
        tabIndex={-1}
        onKeyDown={(e) => {
          if (e.key === "Escape" && !busy) {
            e.stopPropagation();
            onClose();
          }
        }}
      >
        <header className="setup-head">
          <div>
            <h2>提供商与 API key</h2>
            <p>
              {reason || "配置模型服务地址、模型和密钥；保存在本机配置目录。"}
            </p>
          </div>
          <button
            type="button"
            className="setup-close"
            aria-label="关闭设置"
            disabled={busy}
            onClick={onClose}
          >
            ×
          </button>
        </header>

        {loading ? (
          <div className="setup-loading">读取提供商…</div>
        ) : (
          <form className="setup-form" onSubmit={(e) => void submit(e)}>
            <div className="setup-section-title">模型服务</div>
            <label className="setup-field">
              <span>提供商</span>
              <select
                value={name}
                onChange={(e) => chooseProvider(e.target.value)}
                autoComplete="off"
              >
                {providers.map((p) => (
                  <option key={p.name} value={p.name}>
                    {p.name}
                    {p.has_key ? "" : "（无 key）"}
                    {p.current ? " · 当前" : ""}
                  </option>
                ))}
              </select>
            </label>
            <div className={`setup-hint${hasKey ? " is-ok" : ""}`}>{hint}</div>

            <label className="setup-field">
              <span>API 地址</span>
              <input
                type="text"
                inputMode="url"
                value={base}
                placeholder={
                  selected?.default_api_base || "https://api.example.com/v1"
                }
                autoComplete="off"
                autoCapitalize="off"
                autoCorrect="off"
                spellCheck={false}
                onChange={(e) => setBase(e.target.value)}
              />
            </label>
            <div className="setup-hint setup-hint--row">
              <span className="setup-default">
                默认：{selected?.default_api_base || "—"}
              </span>
              <button
                type="button"
                className="setup-link"
                onClick={() => setBase("")}
              >
                恢复默认
              </button>
            </div>

            <label className="setup-field">
              <span>模型</span>
              <input
                type="text"
                value={model}
                placeholder="留空使用提供商默认模型"
                autoComplete="off"
                autoCapitalize="off"
                autoCorrect="off"
                spellCheck={false}
                onChange={(e) => setModel(e.target.value)}
              />
            </label>
            <div className="setup-hint setup-hint--row">
              <span>
                {dirtyForModels
                  ? "先保存提供商、地址和 key，再拉取模型列表；也可直接手输。"
                  : "点模型名填入，或直接手输。"}
              </span>
              <button
                type="button"
                className="setup-link"
                disabled={modelsBusy || dirtyForModels}
                onClick={() => void fetchModels()}
              >
                {modelsBusy ? "拉取中…" : "拉取模型列表"}
              </button>
            </div>
            {models.length ? (
              <div className="setup-models" role="listbox" aria-label="模型">
                {models.map((m) => (
                  <button
                    key={m.id}
                    type="button"
                    role="option"
                    aria-selected={model === m.id}
                    className={`setup-model${model === m.id ? " is-on" : ""}`}
                    onClick={() => setModel(m.id)}
                  >
                    {m.id}
                  </button>
                ))}
              </div>
            ) : null}
            {modelsErr ? <div className="setup-warn">{modelsErr}</div> : null}

            <label className="setup-field">
              <span>API key</span>
              <span className="setup-keyrow">
                <input
                  type={showKey ? "text" : "password"}
                  value={keyDraft}
                  placeholder={
                    hasKey ? "换了才填（留空保持不变）" : "粘贴 API key"
                  }
                  autoComplete="off"
                  autoCapitalize="off"
                  autoCorrect="off"
                  spellCheck={false}
                  onChange={(e) => setKeyDraft(e.target.value)}
                />
                <button
                  type="button"
                  className="setup-inline-btn"
                  aria-label={showKey ? "隐藏 API key" : "显示 API key"}
                  onClick={() => setShowKey((v) => !v)}
                >
                  {showKey ? "隐藏" : "显示"}
                </button>
              </span>
            </label>

            <div className="setup-section-title">运行选项</div>
            <div className="setup-run-row">
              <label className="setup-field">
                <span>审批</span>
                <select
                  value={approval}
                  onChange={(e) => setApproval(e.target.value)}
                >
                  <option value="ask">每次询问</option>
                  <option value="auto">自动</option>
                  <option value="yolo">完全放行</option>
                </select>
              </label>
              <label className="setup-field">
                <span>模式</span>
                <select
                  value={mode}
                  onChange={(e) => setMode(e.target.value)}
                >
                  {(modes.length
                    ? modes
                    : [
                        { id: "coding", label: "Coding" },
                        { id: "general", label: "General" },
                        { id: "math", label: "Math" },
                      ]
                  ).map((m) => (
                    <option key={m.id} value={m.id}>
                      {m.id}
                      {m.label && m.label !== m.id ? ` — ${m.label}` : ""}
                      {m.source && m.source !== "builtin" && !m.builtin
                        ? " (包)"
                        : ""}
                    </option>
                  ))}
                  {modes.length && !modes.some((m) => m.id === mode) ? (
                    <option value={mode}>{mode}</option>
                  ) : null}
                </select>
              </label>
            </div>
            <label className="setup-check">
              <input
                type="checkbox"
                checked={plan}
                onChange={(e) => setPlan(e.target.checked)}
              />
              <span>Plan 模式（只读规划，不写文件）</span>
            </label>
            <div className="setup-hint">
              换工作形态（含包提供的自定义模式）建议新开会话。
            </div>

            {err ? (
              <div className="setup-err" role="alert">
                {err}
              </div>
            ) : null}
            {warning ? <div className="setup-warn">{warning}</div> : null}

            <div className="setup-actions">
              <button
                type="submit"
                className="setup-save"
                disabled={busy || loading}
              >
                {busy ? "保存中…" : "保存"}
              </button>
              <button
                type="button"
                className="setup-cancel"
                disabled={busy}
                onClick={onClose}
              >
                关闭
              </button>
            </div>
          </form>
        )}
      </div>
    </div>
  );
}
