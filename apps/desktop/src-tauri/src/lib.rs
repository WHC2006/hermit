mod engine;
mod ffi;

use engine::{SharedEngine, EngineState};
use std::sync::Mutex;
use tauri::Manager;

#[tauri::command]
fn session_list(state: tauri::State<'_, SharedEngine>) -> Vec<engine::SessionInfo> {
    engine::list_sessions(&state)
}

#[tauri::command]
fn session_new(state: tauri::State<'_, SharedEngine>) -> engine::SessionInfo {
    engine::new_session(&state)
}

#[tauri::command]
fn session_open(
    state: tauri::State<'_, SharedEngine>,
    id: String,
) -> Vec<engine::ChatItem> {
    engine::open_session(&state, &id)
}

#[tauri::command]
fn settings_get(state: tauri::State<'_, SharedEngine>) -> engine::Settings {
    engine::settings_get(&state)
}

#[tauri::command]
async fn send_turn(
    app: tauri::AppHandle,
    state: tauri::State<'_, SharedEngine>,
    text: String,
) -> Result<(), String> {
    engine::send_turn(app, &state, text).await;
    Ok(())
}

#[tauri::command]
fn cancel_turn(state: tauri::State<'_, SharedEngine>) {
    engine::cancel_turn(&state);
}

#[tauri::command]
fn consent_answer(id: String, answer: String) {
    engine::consent_answer(&id, &answer);
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    tauri::Builder::default()
        .plugin(tauri_plugin_shell::init())
        .manage(Mutex::new(EngineState::default()))
        .invoke_handler(tauri::generate_handler![
            session_list,
            session_new,
            session_open,
            settings_get,
            send_turn,
            cancel_turn,
            consent_answer
        ])
        .setup(|app| {
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.set_title("Hermit");
            }
            Ok(())
        })
        .run(tauri::generate_context!())
        .expect("error while running Hermit desktop");
}
