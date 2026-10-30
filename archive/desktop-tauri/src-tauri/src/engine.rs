//! Engine façade: host mock by default; `--features engine` + HERMIT_CORE_LIB
//! routes turns through libcstcore (AgentCore parity).

use crate::ffi::{self, ConsentGate};
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use tauri::{AppHandle, Emitter};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SessionInfo {
    pub id: String,
    pub title: String,
    pub updated_at: i64,
    #[serde(default)]
    pub pinned: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub folder: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind")]
pub enum ChatItem {
    #[serde(rename = "user")]
    User {
        id: String,
        text: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        ts: Option<i64>,
    },
    #[serde(rename = "assistant")]
    Assistant {
        id: String,
        text: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        ts: Option<i64>,
    },
    #[serde(rename = "thought")]
    Thought {
        id: String,
        text: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        ts: Option<i64>,
    },
    #[serde(rename = "tool")]
    Tool {
        id: String,
        name: String,
        status: String,
        detail: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        output: Option<String>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        exit_code: Option<i32>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        ts: Option<i64>,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Settings {
    pub provider: String,
    pub model: String,
    pub approval: String,
    pub workspace: String,
    #[serde(default)]
    pub plan_mode: bool,
    #[serde(default)]
    pub api_key: String,
    /// low | medium | high | max | "" (off)
    #[serde(default)]
    pub reasoning_effort: String,
    #[serde(default = "default_font")]
    pub font_size: String,
    #[serde(default = "default_lang")]
    pub language: String,
    #[serde(default)]
    pub native_titlebar: bool,
}

fn default_font() -> String {
    "m".into()
}
fn default_lang() -> String {
    "zh".into()
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct BashRun {
    pub id: String,
    pub command: String,
    pub status: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub output: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub exit_code: Option<i32>,
    pub started_at: i64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ended_at: Option<i64>,
}

fn is_shell_tool(name: &str) -> bool {
    let n = name.to_ascii_lowercase();
    n.contains("shell") || n == "bash" || n == "sh" || n == "run_terminal"
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AttachmentInfo {
    pub id: String,
    pub name: String,
    pub path: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ProviderInfo {
    pub name: String,
    pub model: String,
    pub has_key: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub key_from: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct UsageInfo {
    pub prompt: i64,
    pub out: i64,
    pub cost: f64,
    pub priced: bool,
    pub pct: f64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "type")]
pub enum EngineEvent {
    #[serde(rename = "assistant_delta")]
    AssistantDelta { text: String },
    #[serde(rename = "thought_delta")]
    ThoughtDelta { text: String },
    #[serde(rename = "tool_start")]
    ToolStart {
        id: String,
        name: String,
        detail: String,
    },
    #[serde(rename = "tool_end")]
    ToolEnd {
        id: String,
        status: String,
        detail: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        output: Option<String>,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        exit_code: Option<i32>,
    },
    #[serde(rename = "consent")]
    Consent { req: ConsentRequest },
    #[serde(rename = "question")]
    Question { req: QuestionRequest },
    #[serde(rename = "todo")]
    Todo { text: String },
    #[serde(rename = "status")]
    Status { message: String },
    #[serde(rename = "turn_end")]
    TurnEnd { ok: bool },
    #[serde(rename = "error")]
    Error { message: String },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ConsentRequest {
    pub id: String,
    pub tool: String,
    pub detail: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub preview: Option<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct QuestionRequest {
    pub id: String,
    pub question: String,
    pub options: Vec<String>,
}

#[derive(Debug, Clone, Serialize, Deserialize, Default)]
struct SessionMeta {
    #[serde(default)]
    folder: Option<String>,
    #[serde(default)]
    pinned: bool,
}

pub struct EngineState {
    pub settings: Settings,
    pub sessions: Vec<SessionInfo>,
    pub transcripts: HashMap<String, Vec<ChatItem>>,
    pub active_id: Option<String>,
    pub pending: Vec<AttachmentInfo>,
    pub todo: String,
    pub usage: UsageInfo,
    pub bash_runs: Vec<BashRun>,
    session_meta: HashMap<String, SessionMeta>,
    busy: bool,
    cancel: bool,
    pub demo_tools: bool,
    pub consent: Arc<ConsentGate>,
    pub question: Arc<ConsentGate>,
    #[cfg(feature = "engine")]
    live: Option<ffi::LiveAgent>,
}

impl Default for EngineState {
    fn default() -> Self {
        let workspace = std::env::current_dir()
            .ok()
            .and_then(|p| p.to_str().map(|s| s.to_string()))
            .unwrap_or_else(|| ".".into());
        let mut settings = Settings {
            provider: "deepseek".into(),
            model: "deepseek-flash".into(),
            approval: "auto".into(),
            workspace,
            plan_mode: false,
            api_key: String::new(),
            reasoning_effort: "high".into(),
            font_size: "m".into(),
            language: "zh".into(),
            native_titlebar: false,
        };
        if let Some(saved) = load_settings_file() {
            settings = saved;
            if settings.workspace.is_empty() {
                settings.workspace = std::env::current_dir()
                    .ok()
                    .and_then(|p| p.to_str().map(|s| s.to_string()))
                    .unwrap_or_else(|| ".".into());
            }
            if settings.font_size.is_empty() {
                settings.font_size = "m".into();
            }
            if settings.language.is_empty() {
                settings.language = "zh".into();
            }
        }
        let meta = load_session_meta();
        let welcome = SessionInfo {
            id: "welcome".into(),
            title: "Welcome".into(),
            updated_at: chrono_now(),
            pinned: meta.get("welcome").map(|m| m.pinned).unwrap_or(false),
            folder: meta.get("welcome").and_then(|m| m.folder.clone()),
        };
        let mut transcripts = HashMap::new();
        transcripts.insert(welcome.id.clone(), Vec::new());
        Self {
            settings,
            sessions: vec![welcome],
            transcripts,
            active_id: Some("welcome".into()),
            pending: Vec::new(),
            todo: String::new(),
            usage: UsageInfo {
                prompt: 0,
                out: 0,
                cost: 0.0,
                priced: false,
                pct: 0.0,
            },
            bash_runs: Vec::new(),
            session_meta: meta,
            busy: false,
            cancel: false,
            demo_tools: std::env::var("HERMIT_DEMO_TOOLS")
                .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
                .unwrap_or(true),
            consent: Arc::new(ConsentGate::default()),
            question: Arc::new(ConsentGate::default()),
            #[cfg(feature = "engine")]
            live: None,
        }
    }
}

fn chrono_now() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0)
}

fn config_dir() -> PathBuf {
    if let Ok(home) = std::env::var("HOME") {
        PathBuf::from(home).join(".config/hermit")
    } else {
        PathBuf::from(".")
    }
}

fn settings_path() -> PathBuf {
    config_dir().join("desktop-settings.json")
}

fn session_meta_path() -> PathBuf {
    config_dir().join("desktop-session-meta.json")
}

fn load_settings_file() -> Option<Settings> {
    let p = settings_path();
    let raw = std::fs::read_to_string(p).ok()?;
    serde_json::from_str(&raw).ok()
}

fn save_settings_file(s: &Settings) {
    let p = settings_path();
    if let Some(parent) = p.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    if let Ok(raw) = serde_json::to_string_pretty(s) {
        let _ = std::fs::write(p, raw);
    }
}

fn load_session_meta() -> HashMap<String, SessionMeta> {
    let raw = std::fs::read_to_string(session_meta_path()).unwrap_or_default();
    serde_json::from_str(&raw).unwrap_or_default()
}

fn save_session_meta(meta: &HashMap<String, SessionMeta>) {
    let p = session_meta_path();
    if let Some(parent) = p.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    if let Ok(raw) = serde_json::to_string_pretty(meta) {
        let _ = std::fs::write(p, raw);
    }
}

fn apply_meta(sessions: &mut [SessionInfo], meta: &HashMap<String, SessionMeta>) {
    for s in sessions.iter_mut() {
        if let Some(m) = meta.get(&s.id) {
            s.pinned = m.pinned;
            s.folder = m.folder.clone();
        }
    }
}

fn rebuild_bash_from_items(items: &[ChatItem]) -> Vec<BashRun> {
    let mut out = Vec::new();
    for it in items {
        if let ChatItem::Tool {
            id,
            name,
            status,
            detail,
            output,
            exit_code,
            ts,
        } = it
        {
            if !is_shell_tool(name) {
                continue;
            }
            let started = ts.unwrap_or_else(chrono_now);
            out.push(BashRun {
                id: id.clone(),
                command: if detail.is_empty() {
                    name.clone()
                } else {
                    detail.clone()
                },
                status: status.clone(),
                output: output.clone(),
                exit_code: *exit_code,
                started_at: started,
                ended_at: if status == "running" {
                    None
                } else {
                    Some(started)
                },
            });
        }
    }
    out
}

pub type SharedEngine = Mutex<EngineState>;

#[cfg(feature = "engine")]
fn ensure_live(g: &mut EngineState) -> Result<(), String> {
    if g.live.is_some() {
        return Ok(());
    }
    if !ffi::engine_linked() {
        return Err("engine not linked".into());
    }
    let agent = ffi::open(
        &g.settings.workspace,
        &g.settings.provider,
        &g.settings.model,
        &g.settings.approval,
        &g.settings.api_key,
        &g.settings.reasoning_effort,
    )?;
    let _ = ffi::set_plan_mode(&agent, g.settings.plan_mode);
    let _ = ffi::set_approval(&agent, &g.settings.approval);
    let _ = ffi::set_effort(&agent, &g.settings.reasoning_effort);
    g.live = Some(agent);
    Ok(())
}

#[cfg(feature = "engine")]
fn reload_history_into(g: &mut EngineState) {
    let Some(ref live) = g.live else {
        return;
    };
    let Ok(json) = ffi::session_history_json(live) else {
        return;
    };
    let Ok(hist) = serde_json::from_str::<Vec<ChatItem>>(&json) else {
        return;
    };
    if let Some(id) = g.active_id.clone() {
        g.bash_runs = rebuild_bash_from_items(&hist);
        g.transcripts.insert(id, hist);
    }
    let todo = ffi::todo_text(live);
    g.todo = todo;
}

fn emit(app: &AppHandle, ev: EngineEvent) {
    let _ = app.emit("hermit://event", ev);
}

pub fn list_sessions(state: &SharedEngine) -> Vec<SessionInfo> {
    let g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    if ffi::engine_linked() {
        let listed = ffi::store_list(&g.settings.workspace);
        if !listed.is_empty() {
            let pinned: HashMap<_, _> = g
                .sessions
                .iter()
                .map(|s| (s.id.clone(), s.pinned))
                .collect();
            let mut out: Vec<_> = listed
                .into_iter()
                .map(|(id, title, mtime)| {
                    let m = g.session_meta.get(&id);
                    SessionInfo {
                        pinned: m.map(|x| x.pinned).or_else(|| pinned.get(&id).copied()).unwrap_or(false),
                        folder: m.and_then(|x| x.folder.clone()),
                        id,
                        title,
                        updated_at: mtime,
                    }
                })
                .collect();
            apply_meta(&mut out, &g.session_meta);
            return out;
        }
    }
    let mut out = g.sessions.clone();
    apply_meta(&mut out, &g.session_meta);
    out.sort_by(|a, b| {
        b.pinned
            .cmp(&a.pinned)
            .then(b.updated_at.cmp(&a.updated_at))
    });
    out
}

pub fn new_session(state: &SharedEngine) -> SessionInfo {
    let mut g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    {
        let _ = ensure_live(&mut g);
        if let Some(ref live) = g.live {
            if let Ok(id) = ffi::new_session(live) {
                let s = SessionInfo {
                    id: id.clone(),
                    title: "New session".into(),
                    updated_at: chrono_now(),
                    pinned: false,
                    folder: None,
                };
                g.sessions.insert(0, s.clone());
                g.transcripts.insert(id.clone(), Vec::new());
                g.active_id = Some(id);
                g.todo.clear();
                g.bash_runs.clear();
                return s;
            }
        }
    }
    let s = SessionInfo {
        id: format!("s{}", chrono_now()),
        title: "New session".into(),
        updated_at: chrono_now(),
        pinned: false,
        folder: None,
    };
    g.transcripts.insert(s.id.clone(), Vec::new());
    g.active_id = Some(s.id.clone());
    g.todo.clear();
    g.bash_runs.clear();
    g.sessions.insert(0, s.clone());
    s
}

pub fn open_session(state: &SharedEngine, id: &str) -> Vec<ChatItem> {
    let mut g = state.lock().unwrap();
    g.active_id = Some(id.to_string());
    // Fast path: cached transcript — do not open libcstcore yet (startup freeze).
    if let Some(hist) = g.transcripts.get(id).cloned() {
        g.bash_runs = rebuild_bash_from_items(&hist);
        return hist;
    }
    #[cfg(feature = "engine")]
    {
        match ensure_live(&mut g) {
            Ok(()) => {
                if let Some(ref live) = g.live {
                    let _ = ffi::switch_session(live, id);
                }
                reload_history_into(&mut g);
                if let Some(hist) = g.transcripts.get(id).cloned() {
                    g.bash_runs = rebuild_bash_from_items(&hist);
                    return hist;
                }
            }
            Err(e) => {
                eprintln!("hermit: open_session ensure_live: {e}");
            }
        }
    }
    let hist = g.transcripts.get(id).cloned().unwrap_or_default();
    g.bash_runs = rebuild_bash_from_items(&hist);
    hist
}

pub fn rename_session(state: &SharedEngine, id: &str, title: &str) -> bool {
    let mut g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    {
        let ws = g.settings.workspace.clone();
        if ffi::engine_linked() {
            let _ = ffi::store_title_set(&ws, id, title);
        }
    }
    if let Some(s) = g.sessions.iter_mut().find(|s| s.id == id) {
        s.title = title.to_string();
        s.updated_at = chrono_now();
        return true;
    }
    false
}

pub fn delete_session(state: &SharedEngine, id: &str) -> bool {
    let mut g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    {
        let ws = g.settings.workspace.clone();
        if ffi::engine_linked() {
            let _ = ffi::store_delete(&ws, id);
        }
    }
    g.transcripts.remove(id);
    let before = g.sessions.len();
    g.sessions.retain(|s| s.id != id);
    if g.active_id.as_deref() == Some(id) {
        g.active_id = g.sessions.first().map(|s| s.id.clone());
    }
    before != g.sessions.len()
}

pub fn pin_session(state: &SharedEngine, id: &str) -> bool {
    let mut g = state.lock().unwrap();
    let pinned = {
        let entry = g.session_meta.entry(id.to_string()).or_default();
        entry.pinned = !entry.pinned;
        entry.pinned
    };
    if let Some(s) = g.sessions.iter_mut().find(|s| s.id == id) {
        s.pinned = pinned;
    }
    save_session_meta(&g.session_meta);
    true
}

pub fn session_set_folder(state: &SharedEngine, id: &str, folder: Option<String>) -> bool {
    let mut g = state.lock().unwrap();
    if let Some(s) = g.sessions.iter_mut().find(|s| s.id == id) {
        s.folder = folder.clone();
    }
    let entry = g.session_meta.entry(id.to_string()).or_default();
    entry.folder = folder.filter(|f| !f.trim().is_empty());
    save_session_meta(&g.session_meta);
    true
}

pub fn bash_list(state: &SharedEngine) -> Vec<BashRun> {
    state.lock().unwrap().bash_runs.clone()
}

pub fn settings_get(state: &SharedEngine) -> Settings {
    state.lock().unwrap().settings.clone()
}

pub fn settings_set(state: &SharedEngine, next: Settings) -> Settings {
    let mut g = state.lock().unwrap();
    let workspace_changed = g.settings.workspace != next.workspace;
    let model_changed =
        g.settings.model != next.model || g.settings.provider != next.provider;
    let key = next.api_key.clone();
    let provider = next.provider.clone();
    g.settings = next.clone();
    let mut disk = next.clone();
    disk.api_key.clear();
    save_settings_file(&disk);
    #[cfg(feature = "engine")]
    {
        if !key.is_empty() {
            let _ = ffi::creds_save(&provider, &key);
        }
        if workspace_changed || model_changed {
            g.live = None;
        }
        let _ = ensure_live(&mut g);
        if let Some(ref live) = g.live {
            if workspace_changed {
                let _ = ffi::set_workspace(live, &next.workspace);
            }
            let _ = ffi::set_plan_mode(live, next.plan_mode);
            let _ = ffi::set_approval(live, &next.approval);
            let _ = ffi::set_effort(live, &next.reasoning_effort);
        }
    }
    #[cfg(not(feature = "engine"))]
    {
        let _ = (workspace_changed, model_changed, key, provider);
    }
    next
}

pub fn attach_list(state: &SharedEngine) -> Vec<AttachmentInfo> {
    state.lock().unwrap().pending.clone()
}

pub fn attach_file(state: &SharedEngine, path: String) -> Result<AttachmentInfo, String> {
    let p = PathBuf::from(&path);
    if !p.exists() {
        return Err("file not found".into());
    }
    let name = p
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file")
        .to_string();
    let info = AttachmentInfo {
        id: format!("a{}", chrono_now()),
        name,
        path: path.clone(),
    };
    let mut g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    {
        let _ = ensure_live(&mut g);
        if let Some(ref live) = g.live {
            if let Err(e) = ffi::attach_file(live, &path) {
                return Err(e);
            }
        }
    }
    g.pending.push(info.clone());
    Ok(info)
}

pub fn attach_clear(state: &SharedEngine) {
    let mut g = state.lock().unwrap();
    g.pending.clear();
    #[cfg(feature = "engine")]
    if let Some(ref live) = g.live {
        ffi::pending_clear(live);
    }
}

pub fn attach_remove(state: &SharedEngine, id: &str) {
    let mut g = state.lock().unwrap();
    // Engine pending is ordered; rebuild by clear+re-attach remaining.
    g.pending.retain(|a| a.id != id);
    #[cfg(feature = "engine")]
    if let Some(ref live) = g.live {
        ffi::pending_clear(live);
        for a in g.pending.clone() {
            let _ = ffi::attach_file(live, &a.path);
        }
    }
}

pub fn providers_list(state: &SharedEngine) -> Vec<ProviderInfo> {
    let g = state.lock().unwrap();
    #[cfg(feature = "engine")]
    if ffi::engine_linked() {
        if let Ok(list) = ffi::providers_list() {
            if !list.is_empty() {
                return list
                    .into_iter()
                    .map(|p| ProviderInfo {
                        name: p.name,
                        model: p.model,
                        has_key: p.has_key,
                        key_from: p.key_from,
                    })
                    .collect();
            }
        }
    }
    vec![
        ProviderInfo {
            name: "deepseek".into(),
            model: g.settings.model.clone(),
            has_key: !g.settings.api_key.is_empty()
                || std::env::var("DEEPSEEK_API_KEY").is_ok()
                || std::env::var("OPENAI_API_KEY").is_ok(),
            key_from: Some("env/settings".into()),
        },
        ProviderInfo {
            name: "openai".into(),
            model: "gpt-4.1".into(),
            has_key: std::env::var("OPENAI_API_KEY").is_ok(),
            key_from: Some("env".into()),
        },
        ProviderInfo {
            name: "anthropic".into(),
            model: "claude-sonnet-4".into(),
            has_key: std::env::var("ANTHROPIC_API_KEY").is_ok(),
            key_from: Some("env".into()),
        },
    ]
}

pub fn providers_use(
    state: &SharedEngine,
    provider: String,
    model: String,
    key: String,
) -> Result<String, String> {
    let mut g = state.lock().unwrap();
    g.settings.provider = provider.clone();
    g.settings.model = model.clone();
    if !key.is_empty() {
        g.settings.api_key = key.clone();
    }
    #[cfg(feature = "engine")]
    {
        if !key.is_empty() {
            let _ = ffi::creds_save(&provider, &key);
        }
        g.live = None;
    }
    let mut disk = g.settings.clone();
    disk.api_key.clear();
    save_settings_file(&disk);
    Ok(String::new())
}

pub fn todo_get(state: &SharedEngine) -> String {
    #[cfg(feature = "engine")]
    {
        let mut g = state.lock().unwrap();
        if ensure_live(&mut g).is_ok() {
            if let Some(ref live) = g.live {
                g.todo = ffi::todo_text(live);
            }
        }
        return g.todo.clone();
    }
    #[cfg(not(feature = "engine"))]
    {
        state.lock().unwrap().todo.clone()
    }
}

pub fn usage_get(state: &SharedEngine) -> UsageInfo {
    state.lock().unwrap().usage.clone()
}

pub fn workspace_files(state: &SharedEngine, query: String) -> Vec<String> {
    let ws = state.lock().unwrap().settings.workspace.clone();
    let root = PathBuf::from(&ws);
    let q = query.to_lowercase();
    let mut out = Vec::new();
    fn walk(dir: &PathBuf, root: &PathBuf, q: &str, out: &mut Vec<String>, depth: usize) {
        if depth > 4 || out.len() >= 40 {
            return;
        }
        let Ok(rd) = std::fs::read_dir(dir) else {
            return;
        };
        for ent in rd.flatten() {
            let path = ent.path();
            let name = ent.file_name().to_string_lossy().to_string();
            if name.starts_with('.')
                || name == "node_modules"
                || name == "target"
                || name == ".git"
            {
                continue;
            }
            if path.is_dir() {
                walk(&path, root, q, out, depth + 1);
            } else if let Ok(rel) = path.strip_prefix(root) {
                let s = rel.to_string_lossy().replace('\\', "/");
                if q.is_empty() || s.to_lowercase().contains(q) {
                    out.push(s);
                }
            }
            if out.len() >= 40 {
                return;
            }
        }
    }
    walk(&root, &root, &q, &mut out, 0);
    out.sort();
    out.truncate(20);
    out
}

pub fn session_compact(state: &SharedEngine) -> String {
    #[cfg(feature = "engine")]
    {
        let mut g = state.lock().unwrap();
        if ensure_live(&mut g).is_ok() {
            if let Some(ref live) = g.live {
                return match ffi::compact(live) {
                    Ok(()) => {
                        reload_history_into(&mut g);
                        "Session compacted.".into()
                    }
                    Err(e) => format!("Compact failed: {e}"),
                };
            }
        }
    }
    let _ = state;
    "Compacted host transcript markers (mock).".into()
}

pub fn session_export(state: &SharedEngine) -> String {
    #[cfg(feature = "engine")]
    {
        let mut g = state.lock().unwrap();
        let id = g.active_id.clone().unwrap_or_default();
        let title = g
            .sessions
            .iter()
            .find(|s| s.id == id)
            .map(|s| s.title.clone())
            .unwrap_or_else(|| "Session".into());
        if ensure_live(&mut g).is_ok() {
            if let Some(ref live) = g.live {
                if let Ok(md) = ffi::export_md(live, &title) {
                    return md;
                }
            }
        }
        return export_items_md(&title, g.transcripts.get(&id).cloned().unwrap_or_default());
    }
    #[cfg(not(feature = "engine"))]
    {
        let g = state.lock().unwrap();
        let id = g.active_id.clone().unwrap_or_default();
        let title = g
            .sessions
            .iter()
            .find(|s| s.id == id)
            .map(|s| s.title.clone())
            .unwrap_or_else(|| "Session".into());
        export_items_md(&title, g.transcripts.get(&id).cloned().unwrap_or_default())
    }
}

fn export_items_md(title: &str, items: Vec<ChatItem>) -> String {
    let mut md = format!("# {}\n\n", title);
    for it in items {
        match it {
            ChatItem::User { text, .. } => md.push_str(&format!("## User\n\n{text}\n\n")),
            ChatItem::Assistant { text, .. } => {
                md.push_str(&format!("## Hermit\n\n{text}\n\n"))
            }
            ChatItem::Thought { text, .. } => {
                md.push_str(&format!("### Thought\n\n{text}\n\n"))
            }
            ChatItem::Tool {
                name, detail, ..
            } => md.push_str(&format!("### Tool `{name}`\n\n{detail}\n\n")),
        }
    }
    md
}

fn append_user(g: &mut EngineState, text: &str) {
    let id = g.active_id.clone().unwrap_or_else(|| {
        let s = SessionInfo {
            id: format!("s{}", chrono_now()),
            title: "New session".into(),
            updated_at: chrono_now(),
            pinned: false,
            folder: None,
        };
        g.transcripts.insert(s.id.clone(), Vec::new());
        g.active_id = Some(s.id.clone());
        g.sessions.insert(0, s.clone());
        s.id
    });
    let items = g.transcripts.entry(id.clone()).or_default();
    items.push(ChatItem::User {
        id: format!("u{}", chrono_now()),
        text: text.to_string(),
        ts: Some(chrono_now()),
    });
    if let Some(s) = g.sessions.iter_mut().find(|s| s.id == id) {
        if s.title == "New session" || s.title == "Welcome" {
            let t = text.chars().take(48).collect::<String>();
            s.title = if t.is_empty() {
                "New session".into()
            } else {
                t
            };
        }
        s.updated_at = chrono_now();
    }
}

fn append_event_item(g: &mut EngineState, item: ChatItem) {
    if let Some(id) = g.active_id.clone() {
        g.transcripts.entry(id).or_default().push(item);
    }
}

pub async fn send_turn(app: AppHandle, state: &SharedEngine, text: String) {
    {
        let mut g = state.lock().unwrap();
        if g.busy {
            return;
        }
        g.busy = true;
        g.cancel = false;
        append_user(&mut g, &text);
    }

    #[cfg(feature = "engine")]
    {
        if try_live_turn(&app, state, &text).await {
            {
                let mut g = state.lock().unwrap();
                g.busy = false;
            }
            attach_clear(state);
            return;
        }
    }

    host_mock_turn(&app, state, &text).await;
    {
        let mut g = state.lock().unwrap();
        g.busy = false;
    }
    attach_clear(state);
}

#[cfg(feature = "engine")]
async fn try_live_turn(app: &AppHandle, state: &SharedEngine, text: &str) -> bool {
    if !ffi::engine_linked() {
        return false;
    }

    {
        let mut g = state.lock().unwrap();
        if g.live.is_none() {
            match ffi::open(
                &g.settings.workspace,
                &g.settings.provider,
                &g.settings.model,
                &g.settings.approval,
                &g.settings.api_key,
                &g.settings.reasoning_effort,
            ) {
                Ok(agent) => {
                    let _ = ffi::set_plan_mode(&agent, g.settings.plan_mode);
                    let _ = ffi::set_effort(&agent, &g.settings.reasoning_effort);
                    g.live = Some(agent);
                }
                Err(e) => {
                    emit(
                        app,
                        EngineEvent::Error {
                            message: format!("engine open: {e}"),
                        },
                    );
                    emit(app, EngineEvent::TurnEnd { ok: false });
                    return true;
                }
            }
        }
        // Attach pending files before turn.
        if let Some(ref live) = g.live {
            for a in g.pending.clone() {
                let _ = ffi::attach_file(live, &a.path);
            }
        }
    }

    let gate = state.lock().unwrap().consent.clone();
    let qgate = state.lock().unwrap().question.clone();
    let app2 = app.clone();
    let app3 = app.clone();
    let app4 = app.clone();
    let app5 = app.clone();
    let app6 = app.clone();
    let app7 = app.clone();
    let app8 = app.clone();

    let agent = {
        let mut g = state.lock().unwrap();
        g.live.take()
    };
    let Some(agent) = agent else {
        emit(
            app,
            EngineEvent::Error {
                message: "engine agent missing".into(),
            },
        );
        emit(app, EngineEvent::TurnEnd { ok: false });
        return true;
    };

    let text_owned = text.to_string();
    let turn_result = tokio::task::spawn_blocking(move || {
        let cb = ffi::TurnCallbacks {
            on_assistant: Box::new({
                let app = app2;
                move |t: &str| {
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::AssistantDelta {
                            text: t.to_string(),
                        },
                    );
                }
            }),
            on_thought: Box::new({
                let app = app3;
                move |t: &str| {
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::ThoughtDelta {
                            text: t.to_string(),
                        },
                    );
                }
            }),
            on_tool: Box::new({
                let app = app4;
                move |phase: &str, id: &str, name: &str, detail: &str| {
                    let phase_l = phase.to_ascii_lowercase();
                    if phase_l.contains("start")
                        || phase_l == "begin"
                        || phase_l == "call"
                    {
                        let _ = app.emit(
                            "hermit://event",
                            EngineEvent::ToolStart {
                                id: id.to_string(),
                                name: name.to_string(),
                                detail: detail.to_string(),
                            },
                        );
                    } else {
                        let _ = app.emit(
                            "hermit://event",
                            EngineEvent::ToolEnd {
                                id: id.to_string(),
                                status: "ok".into(),
                                detail: detail.to_string(),
                                output: Some(detail.to_string()),
                                exit_code: Some(0),
                            },
                        );
                    }
                }
            }),
            on_tool_result: Box::new({
                let app = app8;
                move |id: &str, name: &str, out: &str, exit: i32| {
                    let status = if exit == 0 { "ok" } else { "error" };
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::ToolEnd {
                            id: id.to_string(),
                            status: status.into(),
                            detail: name.to_string(),
                            output: Some(out.to_string()),
                            exit_code: Some(exit),
                        },
                    );
                }
            }),
            on_todo: Box::new({
                let app = app6;
                move |t: &str| {
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::Todo {
                            text: t.to_string(),
                        },
                    );
                }
            }),
            on_status: Box::new({
                let app = app7;
                move |t: &str| {
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::Status {
                            message: t.to_string(),
                        },
                    );
                }
            }),
            gate,
            question_gate: qgate,
            emit_consent: Box::new({
                let app = app5.clone();
                move |id, tool, detail, preview| {
                    let _ = app.emit(
                        "hermit://event",
                        EngineEvent::Consent {
                            req: ConsentRequest {
                                id,
                                tool,
                                detail,
                                preview,
                            },
                        },
                    );
                }
            }),
            emit_question: Box::new(move |id, question, options| {
                let _ = app5.emit(
                    "hermit://event",
                    EngineEvent::Question {
                        req: QuestionRequest {
                            id,
                            question,
                            options,
                        },
                    },
                );
            }),
        };
        let r = ffi::run_turn(&agent, &text_owned, cb);
        let usage = ffi::usage(&agent).ok();
        (agent, r, usage)
    })
    .await;

    match turn_result {
        Ok((agent, Ok(()), usage)) => {
            let mut g = state.lock().unwrap();
            g.live = Some(agent);
            if let Some(u) = usage {
                g.usage = UsageInfo {
                    prompt: u.prompt,
                    out: u.out,
                    cost: u.cost,
                    priced: u.priced,
                    pct: u.pct,
                };
            }
            reload_history_into(&mut g);
            if !g.todo.is_empty() {
                emit(
                    app,
                    EngineEvent::Todo {
                        text: g.todo.clone(),
                    },
                );
            }
            emit(app, EngineEvent::TurnEnd { ok: true });
        }
        Ok((agent, Err(e), usage)) => {
            let mut g = state.lock().unwrap();
            g.live = Some(agent);
            if let Some(u) = usage {
                g.usage = UsageInfo {
                    prompt: u.prompt,
                    out: u.out,
                    cost: u.cost,
                    priced: u.priced,
                    pct: u.pct,
                };
            }
            reload_history_into(&mut g);
            emit(app, EngineEvent::Error { message: e });
            emit(app, EngineEvent::TurnEnd { ok: false });
        }
        Err(e) => {
            emit(
                app,
                EngineEvent::Error {
                    message: format!("join: {e}"),
                },
            );
            emit(app, EngineEvent::TurnEnd { ok: false });
        }
    }
    true
}

async fn host_mock_turn(app: &AppHandle, state: &SharedEngine, text: &str) {
    emit(
        app,
        EngineEvent::ThoughtDelta {
            text: "Planning a short reply…".into(),
        },
    );
    tokio::time::sleep(std::time::Duration::from_millis(220)).await;
    if state.lock().unwrap().cancel {
        emit(app, EngineEvent::TurnEnd { ok: false });
        return;
    }

    let (approval, demo) = {
        let g = state.lock().unwrap();
        (g.settings.approval.clone(), g.demo_tools)
    };

    if demo {
        let tool_id = format!("t{}", chrono_now());
        let started = chrono_now();
        {
            let mut g = state.lock().unwrap();
            g.bash_runs.push(BashRun {
                id: tool_id.clone(),
                command: "hermit --version".into(),
                status: "running".into(),
                output: None,
                exit_code: None,
                started_at: started,
                ended_at: None,
            });
        }
        emit(
            app,
            EngineEvent::ToolStart {
                id: tool_id.clone(),
                name: "shell".into(),
                detail: "hermit --version".into(),
            },
        );

        if approval == "ask" {
            let consent_id = format!("c{}", chrono_now());
            emit(
                app,
                EngineEvent::Consent {
                    req: ConsentRequest {
                        id: consent_id.clone(),
                        tool: "shell".into(),
                        detail: "hermit --version".into(),
                        preview: Some("$ hermit --version\n".into()),
                    },
                },
            );
            let gate = state.lock().unwrap().consent.clone();
            let ans = tokio::task::spawn_blocking(move || {
                gate.request(&consent_id, "shell", "hermit --version")
            })
            .await
            .unwrap_or(0);
            if ans == 0 || state.lock().unwrap().cancel {
                emit(
                    app,
                    EngineEvent::ToolEnd {
                        id: tool_id,
                        status: "denied".into(),
                        detail: "rejected".into(),
                        output: None,
                        exit_code: None,
                    },
                );
                emit(app, EngineEvent::TurnEnd { ok: false });
                return;
            }
        }

        tokio::time::sleep(std::time::Duration::from_millis(350)).await;
        {
            let mut g = state.lock().unwrap();
            if let Some(b) = g.bash_runs.iter_mut().find(|b| b.id == tool_id) {
                b.status = "ok".into();
                b.output = Some("hermit 1.1.0\n".into());
                b.exit_code = Some(0);
                b.ended_at = Some(chrono_now());
            }
        }
        emit(
            app,
            EngineEvent::ToolEnd {
                id: tool_id,
                status: "ok".into(),
                detail: "hermit 1.1.0".into(),
                output: Some("hermit 1.1.0\n".into()),
                exit_code: Some(0),
            },
        );
        emit(
            app,
            EngineEvent::Todo {
                text: "- [x] Inspect request\n- [ ] Apply change\n- [ ] Verify".into(),
            },
        );
        state.lock().unwrap().todo =
            "- [x] Inspect request\n- [ ] Apply change\n- [ ] Verify".into();
    }

    if text.to_ascii_lowercase().contains("ask") {
        let qid = format!("q{}", chrono_now());
        emit(
            app,
            EngineEvent::Question {
                req: QuestionRequest {
                    id: qid.clone(),
                    question: "Which approach should we take?".into(),
                    options: vec![
                        "Polish first".into(),
                        "Features first".into(),
                        "Skip".into(),
                    ],
                },
            },
        );
        let gate = state.lock().unwrap().question.clone();
        let _ = tokio::task::spawn_blocking(move || gate.request(&qid, "ask_user", ""))
            .await;
    }

    if state.lock().unwrap().cancel {
        emit(app, EngineEvent::TurnEnd { ok: false });
        return;
    }

    let reply = if ffi::engine_linked() {
        format!("Engine linked but open failed earlier. Echo: {text}")
    } else {
        format!(
            "Host demo reply for: **{}**\n\nWire `--features engine` + `HERMIT_CORE_LIB` for a real turn.",
            text.chars().take(120).collect::<String>()
        )
    };

    for ch in reply.chars() {
        if state.lock().unwrap().cancel {
            emit(app, EngineEvent::TurnEnd { ok: false });
            return;
        }
        emit(
            app,
            EngineEvent::AssistantDelta {
                text: ch.to_string(),
            },
        );
        tokio::time::sleep(std::time::Duration::from_millis(8)).await;
    }

    {
        let mut g = state.lock().unwrap();
        g.usage.prompt += 120;
        g.usage.out += reply.len() as i64;
        g.usage.pct = ((g.usage.prompt + g.usage.out) as f64 / 128_000.0 * 100.0).min(99.0);
        append_event_item(
            &mut g,
            ChatItem::Assistant {
                id: format!("a{}", chrono_now()),
                text: reply,
                ts: Some(chrono_now()),
            },
        );
    }
    emit(app, EngineEvent::TurnEnd { ok: true });
}

pub fn cancel_turn(state: &SharedEngine) {
    let mut g = state.lock().unwrap();
    g.cancel = true;
    g.busy = false;
    g.consent.cancel();
    g.question.cancel();
    #[cfg(feature = "engine")]
    if let Some(ref live) = g.live {
        ffi::cancel(live);
    }
}

pub fn consent_answer(state: &SharedEngine, id: &str, answer: &str) {
    let g = state.lock().unwrap();
    let _ = g.consent.answer(id, answer);
}

pub fn question_answer(state: &SharedEngine, id: &str, answer: &str) {
    let g = state.lock().unwrap();
    if answer.is_empty() {
        let _ = g.question.answer(id, "deny");
    } else {
        let _ = g.question.answer(id, answer);
    }
}

pub fn engine_status() -> String {
    if ffi::engine_linked() {
        "engine".into()
    } else {
        "host".into()
    }
}
