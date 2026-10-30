//! Future FFI surface against `include/cst_agent.h` (AgentCore parity).
//!
//! Enable with:
//!   make -C ../.. libcstcore.a   # or cmake cstcore
//!   HERMIT_CORE_LIB=$PWD/../../libcstcore.a \
//!   HERMIT_CORE_INCLUDE=$PWD/../../include \
//!   cargo build --features engine
//!
//! Mapping (Qt AgentCore → Tauri commands/events):
//!   open / send / cancel     → session_* / send_turn / cancel_turn
//!   hooks.assistant_delta    → hermit://event AssistantDelta
//!   hooks.tool_*             → ToolStart / ToolEnd
//!   hooks.consent (blocking) → Consent event + consent_answer wakes waiter
//!   settings / creds         → settings_get (+ later settings_set)

#![allow(dead_code)]

#[cfg(feature = "engine")]
mod live {
    // Bindings land here (cbindgen or manual extern "C").
}

#[cfg(not(feature = "engine"))]
pub fn engine_linked() -> bool {
    false
}

#[cfg(feature = "engine")]
pub fn engine_linked() -> bool {
    true
}
