mod engine;
mod ffi;

use engine::{SharedEngine, EngineState};
use std::sync::Mutex;
use tauri::{
    menu::{Menu, MenuItem, PredefinedMenuItem, Submenu},
    Emitter, Manager,
};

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
fn session_rename(
    state: tauri::State<'_, SharedEngine>,
    id: String,
    title: String,
) -> bool {
    engine::rename_session(&state, &id, &title)
}

#[tauri::command]
fn session_delete(state: tauri::State<'_, SharedEngine>, id: String) -> bool {
    engine::delete_session(&state, &id)
}

#[tauri::command]
fn session_pin(state: tauri::State<'_, SharedEngine>, id: String) -> bool {
    engine::pin_session(&state, &id)
}

#[tauri::command]
fn session_set_folder(
    state: tauri::State<'_, SharedEngine>,
    id: String,
    folder: Option<String>,
) -> bool {
    engine::session_set_folder(&state, &id, folder)
}

#[tauri::command]
fn session_compact(state: tauri::State<'_, SharedEngine>) -> String {
    engine::session_compact(&state)
}

#[tauri::command]
fn session_export(state: tauri::State<'_, SharedEngine>) -> String {
    engine::session_export(&state)
}

#[tauri::command]
fn settings_get(state: tauri::State<'_, SharedEngine>) -> engine::Settings {
    engine::settings_get(&state)
}

#[tauri::command]
fn settings_set(
    state: tauri::State<'_, SharedEngine>,
    settings: engine::Settings,
) -> engine::Settings {
    engine::settings_set(&state, settings)
}

#[tauri::command]
fn attach_list(state: tauri::State<'_, SharedEngine>) -> Vec<engine::AttachmentInfo> {
    engine::attach_list(&state)
}

#[tauri::command]
fn attach_file(
    state: tauri::State<'_, SharedEngine>,
    path: String,
) -> Result<engine::AttachmentInfo, String> {
    engine::attach_file(&state, path)
}

#[tauri::command]
fn attach_clear(state: tauri::State<'_, SharedEngine>) {
    engine::attach_clear(&state)
}

#[tauri::command]
fn attach_remove(state: tauri::State<'_, SharedEngine>, id: String) {
    engine::attach_remove(&state, &id)
}

#[tauri::command]
fn providers_list(state: tauri::State<'_, SharedEngine>) -> Vec<engine::ProviderInfo> {
    engine::providers_list(&state)
}

#[tauri::command]
fn providers_use(
    state: tauri::State<'_, SharedEngine>,
    provider: String,
    model: String,
    key: String,
) -> Result<String, String> {
    engine::providers_use(&state, provider, model, key)
}

#[tauri::command]
fn usage_get(state: tauri::State<'_, SharedEngine>) -> engine::UsageInfo {
    engine::usage_get(&state)
}

#[tauri::command]
fn todo_get(state: tauri::State<'_, SharedEngine>) -> String {
    engine::todo_get(&state)
}

#[tauri::command]
fn bash_list(state: tauri::State<'_, SharedEngine>) -> Vec<engine::BashRun> {
    engine::bash_list(&state)
}

#[tauri::command]
fn workspace_files(
    state: tauri::State<'_, SharedEngine>,
    query: String,
) -> Vec<String> {
    engine::workspace_files(&state, query)
}

#[tauri::command]
fn engine_status() -> String {
    engine::engine_status()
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
fn consent_answer(state: tauri::State<'_, SharedEngine>, id: String, answer: String) {
    engine::consent_answer(&state, &id, &answer);
}

#[tauri::command]
fn question_answer(state: tauri::State<'_, SharedEngine>, id: String, answer: String) {
    engine::question_answer(&state, &id, &answer);
}

#[cfg(target_os = "linux")]
fn apply_linux_webview_workarounds() {
    let nvidia = std::path::Path::new("/proc/driver/nvidia/version").exists();
    let wayland = std::env::var_os("WAYLAND_DISPLAY").is_some()
        || std::env::var("XDG_SESSION_TYPE").ok().as_deref() == Some("wayland");
    unsafe {
        if nvidia && std::env::var_os("__NV_DISABLE_EXPLICIT_SYNC").is_none() {
            std::env::set_var("__NV_DISABLE_EXPLICIT_SYNC", "1");
        }
        if nvidia && wayland && std::env::var_os("GDK_BACKEND").is_none() {
            std::env::set_var("GDK_BACKEND", "x11");
        }
        let backend = std::env::var("GDK_BACKEND").unwrap_or_default();
        let on_x11 = backend == "x11" || (!wayland && std::env::var_os("DISPLAY").is_some());
        if nvidia && on_x11 && std::env::var_os("WEBKIT_DISABLE_DMABUF_RENDERER").is_none() {
            std::env::set_var("WEBKIT_DISABLE_DMABUF_RENDERER", "1");
        }
    }
}

fn build_menu(app: &tauri::App) -> tauri::Result<Menu<tauri::Wry>> {
    let new_session = MenuItem::with_id(app, "new_session", "New Session", true, Some("CmdOrCtrl+N"))?;
    let open_ws = MenuItem::with_id(app, "open_workspace", "Open Workspace…", true, Some("CmdOrCtrl+O"))?;
    let settings = MenuItem::with_id(app, "settings", "Settings…", true, Some("CmdOrCtrl+Comma"))?;
    let quit = PredefinedMenuItem::quit(app, Some("Quit Hermit"))?;

    let file = Submenu::with_items(
        app,
        "File",
        true,
        &[&new_session, &open_ws, &PredefinedMenuItem::separator(app)?, &settings, &quit],
    )?;

    let edit = Submenu::with_items(
        app,
        "Edit",
        true,
        &[
            &PredefinedMenuItem::undo(app, None)?,
            &PredefinedMenuItem::redo(app, None)?,
            &PredefinedMenuItem::separator(app)?,
            &PredefinedMenuItem::cut(app, None)?,
            &PredefinedMenuItem::copy(app, None)?,
            &PredefinedMenuItem::paste(app, None)?,
            &PredefinedMenuItem::select_all(app, None)?,
        ],
    )?;

    let view_plan = MenuItem::with_id(app, "view_plan", "Toggle Plan", true, None::<&str>)?;
    let view_bash = MenuItem::with_id(app, "view_bash", "Toggle Background Bash", true, Some("CmdOrCtrl+`"))?;
    let view = Submenu::with_items(app, "View", true, &[&view_plan, &view_bash])?;

    let about = MenuItem::with_id(app, "about", "About Hermit", true, None::<&str>)?;
    let help = Submenu::with_items(app, "Help", true, &[&about])?;

    Menu::with_items(app, &[&file, &edit, &view, &help])
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    #[cfg(target_os = "linux")]
    apply_linux_webview_workarounds();

    tauri::Builder::default()
        .plugin(tauri_plugin_shell::init())
        .plugin(tauri_plugin_dialog::init())
        .manage(Mutex::new(EngineState::default()))
        .invoke_handler(tauri::generate_handler![
            session_list,
            session_new,
            session_open,
            session_rename,
            session_delete,
            session_pin,
            session_set_folder,
            session_compact,
            session_export,
            settings_get,
            settings_set,
            attach_list,
            attach_file,
            attach_clear,
            attach_remove,
            providers_list,
            providers_use,
            usage_get,
            todo_get,
            bash_list,
            workspace_files,
            engine_status,
            send_turn,
            cancel_turn,
            consent_answer,
            question_answer
        ])
        .setup(|app| {
            if let Ok(menu) = build_menu(app) {
                let _ = app.set_menu(menu);
            }
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.set_title("Hermit");
                let _ = w.set_size(tauri::Size::Logical(tauri::LogicalSize {
                    width: 1280.0,
                    height: 840.0,
                }));
                #[cfg(debug_assertions)]
                {
                    let _ = w.navigate(
                        tauri::Url::parse("http://127.0.0.1:1420/").expect("dev url"),
                    );
                }
            }
            Ok(())
        })
        .on_menu_event(|app, event| {
            let id = event.id().as_ref();
            let _ = app.emit("hermit://menu", id);
        })
        .run(tauri::generate_context!())
        .expect("error while running Hermit desktop");
}
