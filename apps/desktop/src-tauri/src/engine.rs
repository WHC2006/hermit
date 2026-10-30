//! Engine façade: mock by default; with `--features engine` + HERMIT_CORE_LIB
//! this module will grow real FFI around `cst_agent.h` (AgentCore parity).

use serde::{Deserialize, Serialize};
use std::sync::Mutex;
use tauri::{AppHandle, Emitter};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SessionInfo {
    pub id: String,
    pub title: String,
    pub updated_at: i64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "kind")]
pub enum ChatItem {
    #[serde(rename = "user")]
    User { id: String, text: String },
    #[serde(rename = "assistant")]
    Assistant { id: String, text: String },
    #[serde(rename = "thought")]
    Thought { id: String, text: String },
    #[serde(rename = "tool")]
    Tool {
        id: String,
        name: String,
        status: String,
        detail: String,
    },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Settings {
    pub provider: String,
    pub model: String,
    pub approval: String,
    pub workspace: String,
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
    },
    #[serde(rename = "consent")]
    Consent {
        req: ConsentRequest,
    },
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
}

pub struct EngineState {
    pub settings: Settings,
    pub sessions: Vec<SessionInfo>,
    busy: bool,
}

impl Default for EngineState {
    fn default() -> Self {
        let workspace = std::env::current_dir()
            .ok()
            .and_then(|p| p.to_str().map(|s| s.to_string()))
            .unwrap_or_else(|| ".".into());
        Self {
            settings: Settings {
                provider: "deepseek".into(),
                model: "deepseek-flash".into(),
                approval: "auto".into(),
                workspace,
            },
            sessions: vec![SessionInfo {
                id: "welcome".into(),
                title: "Welcome".into(),
                updated_at: chrono_now(),
            }],
            busy: false,
        }
    }
}

fn chrono_now() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as i64)
        .unwrap_or(0)
}

pub type SharedEngine = Mutex<EngineState>;

pub fn list_sessions(state: &SharedEngine) -> Vec<SessionInfo> {
    state.lock().unwrap().sessions.clone()
}

pub fn new_session(state: &SharedEngine) -> SessionInfo {
    let mut g = state.lock().unwrap();
    let s = SessionInfo {
        id: format!("s{}", chrono_now()),
        title: "New session".into(),
        updated_at: chrono_now(),
    };
    g.sessions.insert(0, s.clone());
    s
}

pub fn open_session(_state: &SharedEngine, _id: &str) -> Vec<ChatItem> {
    // Real FFI will replay transcript from cst_agent_store_*.
    Vec::new()
}

pub fn settings_get(state: &SharedEngine) -> Settings {
    state.lock().unwrap().settings.clone()
}

pub async fn send_turn(app: AppHandle, state: &SharedEngine, text: String) {
    {
        let mut g = state.lock().unwrap();
        if g.busy {
            return;
        }
        g.busy = true;
    }

    // Placeholder stream until libcstcore FFI is wired (feature = "engine").
    let _ = app.emit(
        "hermit://event",
        EngineEvent::ThoughtDelta {
            text: "Rust host received turn; FFI bridge pending full AgentCore port."
                .into(),
        },
    );
    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
    let _ = app.emit(
        "hermit://event",
        EngineEvent::AssistantDelta {
            text: format!("Echo (host): {}", text),
        },
    );
    let _ = app.emit("hermit://event", EngineEvent::TurnEnd { ok: true });
    state.lock().unwrap().busy = false;
}

pub fn cancel_turn(state: &SharedEngine) {
    state.lock().unwrap().busy = false;
}

pub fn consent_answer(_id: &str, _answer: &str) {
    // Real path: wake the worker blocked in consent hook.
}
