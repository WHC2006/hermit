//! FFI surface against `include/cst_agent.h` via `ffi_bridge.c`.
//!
//! Enable with:
//!   HERMIT_CORE_LIB=$PWD/../../libcstcore.a \
//!   HERMIT_CORE_INCLUDE=$PWD/../../include \
//!   cargo build --features engine

#![allow(dead_code)]

use std::sync::{Condvar, Mutex};

#[cfg(not(feature = "engine"))]
pub fn engine_linked() -> bool {
    false
}

#[cfg(feature = "engine")]
pub fn engine_linked() -> bool {
    true
}

/// Shared waiter: UI answers via `consent_answer` / `question_answer`.
#[derive(Default)]
pub struct ConsentGate {
    inner: Mutex<ConsentGateInner>,
    cv: Condvar,
}

#[derive(Default)]
struct ConsentGateInner {
    pending_id: Option<String>,
    pending_tool: String,
    pending_detail: String,
    answer: Option<String>,
    answer_text: String,
    cancel: bool,
}

impl ConsentGate {
    pub fn request(&self, id: &str, tool: &str, detail: &str) -> i32 {
        let mut g = self.inner.lock().unwrap();
        g.pending_id = Some(id.to_string());
        g.pending_tool = tool.to_string();
        g.pending_detail = detail.to_string();
        g.answer = None;
        g.answer_text.clear();
        g.cancel = false;
        loop {
            if g.cancel {
                g.pending_id = None;
                return 0;
            }
            if let Some(ans) = g.answer.take() {
                g.pending_id = None;
                g.answer_text = ans.clone();
                return match ans.as_str() {
                    "once" | "always_tool" | "always_prefix" => {
                        if ans == "once" {
                            1
                        } else if ans == "always_tool" {
                            2
                        } else {
                            3
                        }
                    }
                    _ if !ans.is_empty() && ans != "deny" => 1,
                    _ => 0,
                };
            }
            g = self.cv.wait(g).unwrap();
        }
    }

    pub fn request_text(&self, id: &str, tool: &str, detail: &str) -> Option<String> {
        let code = self.request(id, tool, detail);
        if code == 0 {
            return None;
        }
        let g = self.inner.lock().unwrap();
        if g.answer_text.is_empty() || g.answer_text == "once" {
            Some(String::new())
        } else {
            Some(g.answer_text.clone())
        }
    }

    pub fn answer(&self, id: &str, answer: &str) -> bool {
        let mut g = self.inner.lock().unwrap();
        if g.pending_id.as_deref() != Some(id) {
            return false;
        }
        g.answer = Some(answer.to_string());
        g.answer_text = answer.to_string();
        self.cv.notify_all();
        true
    }

    pub fn cancel(&self) {
        let mut g = self.inner.lock().unwrap();
        g.cancel = true;
        self.cv.notify_all();
    }
}

#[cfg(feature = "engine")]
mod live {
    use super::*;
    use std::ffi::{CStr, CString};
    use std::os::raw::{c_char, c_int, c_void};
    use std::ptr;
    use std::sync::Arc;

    #[repr(C)]
    struct HermitHooks {
        on_assistant: Option<extern "C" fn(*const c_char, usize, *mut c_void)>,
        on_thought: Option<extern "C" fn(*const c_char, usize, *mut c_void)>,
        on_tool: Option<
            extern "C" fn(
                *const c_char,
                *const c_char,
                *const c_char,
                *const c_char,
                *mut c_void,
            ),
        >,
        on_tool_result: Option<
            extern "C" fn(*const c_char, *const c_char, *const c_char, usize, c_int, *mut c_void),
        >,
        on_todo: Option<extern "C" fn(*const c_char, *mut c_void)>,
        on_status: Option<extern "C" fn(*const c_char, *mut c_void)>,
        on_perm: Option<
            extern "C" fn(*const c_char, *const c_char, *const c_char, *mut c_void) -> c_int,
        >,
        on_ask: Option<
            extern "C" fn(
                *const c_char,
                *const c_char,
                *mut c_char,
                usize,
                *mut c_void,
            ) -> c_int,
        >,
        ud: *mut c_void,
    }

    extern "C" {
        fn hermit_agent_open(
            workspace: *const c_char,
            provider: *const c_char,
            model: *const c_char,
            approval: *const c_char,
            api_key: *const c_char,
            effort: *const c_char,
            err: *mut c_char,
            err_sz: usize,
        ) -> *mut c_void;
        fn hermit_agent_close(agent: *mut c_void);
        fn hermit_agent_turn(
            agent: *mut c_void,
            user_text: *const c_char,
            hooks: *const HermitHooks,
            err: *mut c_char,
            err_sz: usize,
        ) -> c_int;
        fn hermit_agent_cancel(agent: *mut c_void);
        fn hermit_agent_set_workspace(
            agent: *mut c_void,
            path: *const c_char,
            err: *mut c_char,
            err_sz: usize,
        ) -> c_int;
        fn hermit_agent_new_session(
            agent: *mut c_void,
            id_out: *mut c_char,
            id_sz: usize,
        ) -> c_int;
        fn hermit_agent_switch_session(agent: *mut c_void, id: *const c_char) -> c_int;
        fn hermit_agent_session_id(
            agent: *mut c_void,
            out: *mut c_char,
            out_sz: usize,
        ) -> c_int;
        fn hermit_agent_set_plan_mode(agent: *mut c_void, on: c_int) -> c_int;
        fn hermit_agent_set_approval(agent: *mut c_void, approval: *const c_char) -> c_int;
        fn hermit_agent_set_effort(agent: *mut c_void, effort: *const c_char) -> c_int;
        fn hermit_agent_attach_file(
            agent: *mut c_void,
            path: *const c_char,
            err: *mut c_char,
            err_sz: usize,
        ) -> c_int;
        fn hermit_agent_pending_clear(agent: *mut c_void);
        fn hermit_agent_compact(
            agent: *mut c_void,
            err: *mut c_char,
            err_sz: usize,
        ) -> c_int;
        fn hermit_agent_usage(
            agent: *mut c_void,
            prompt: *mut i64,
            out_tokens: *mut i64,
            cost: *mut f64,
            priced: *mut c_int,
        );
        fn hermit_agent_history_json(agent: *mut c_void) -> *mut c_char;
        fn hermit_agent_todo(agent: *mut c_void) -> *mut c_char;
        fn hermit_agent_export_md(agent: *mut c_void, title: *const c_char) -> *mut c_char;
        fn hermit_creds_has(provider: *const c_char) -> c_int;
        fn free(p: *mut c_void);
        fn hermit_store_list(
            workspace: *const c_char,
            ids: *mut [c_char; 128],
            max_ids: c_int,
        ) -> c_int;
        fn hermit_store_info(
            workspace: *const c_char,
            id: *const c_char,
            title: *mut c_char,
            title_sz: usize,
            mtime_ms: *mut i64,
        ) -> c_int;
        fn hermit_store_title_set(
            workspace: *const c_char,
            id: *const c_char,
            title: *const c_char,
        ) -> c_int;
        fn hermit_store_delete(workspace: *const c_char, id: *const c_char) -> c_int;
        fn hermit_creds_save(provider: *const c_char, key: *const c_char) -> c_int;
    }

    pub struct LiveAgent {
        ptr: *mut c_void,
    }

    unsafe impl Send for LiveAgent {}

    impl Drop for LiveAgent {
        fn drop(&mut self) {
            if !self.ptr.is_null() {
                unsafe { hermit_agent_close(self.ptr) };
                self.ptr = ptr::null_mut();
            }
        }
    }

    fn cstr_lossy(buf: &[u8]) -> String {
        CStr::from_bytes_until_nul(buf)
            .ok()
            .map(|c| c.to_string_lossy().into_owned())
            .unwrap_or_default()
    }

    pub fn open(
        workspace: &str,
        provider: &str,
        model: &str,
        approval: &str,
        api_key: &str,
        effort: &str,
    ) -> Result<LiveAgent, String> {
        let ws = CString::new(workspace).map_err(|e| e.to_string())?;
        let prov = CString::new(provider).map_err(|e| e.to_string())?;
        let modl = CString::new(model).map_err(|e| e.to_string())?;
        let appr = CString::new(approval).map_err(|e| e.to_string())?;
        let key = CString::new(api_key).map_err(|e| e.to_string())?;
        let eff = CString::new(effort).map_err(|e| e.to_string())?;
        let mut err = vec![0u8; 512];
        let ptr = unsafe {
            hermit_agent_open(
                ws.as_ptr(),
                prov.as_ptr(),
                modl.as_ptr(),
                appr.as_ptr(),
                key.as_ptr(),
                eff.as_ptr(),
                err.as_mut_ptr() as *mut c_char,
                err.len(),
            )
        };
        if ptr.is_null() {
            return Err(cstr_lossy(&err));
        }
        Ok(LiveAgent { ptr })
    }

    pub fn cancel(agent: &LiveAgent) {
        unsafe { hermit_agent_cancel(agent.ptr) };
    }

    pub fn set_workspace(agent: &LiveAgent, path: &str) -> Result<(), String> {
        let p = CString::new(path).map_err(|e| e.to_string())?;
        let mut err = vec![0u8; 512];
        let rc = unsafe {
            hermit_agent_set_workspace(
                agent.ptr,
                p.as_ptr(),
                err.as_mut_ptr() as *mut c_char,
                err.len(),
            )
        };
        if rc != 0 {
            return Err(cstr_lossy(&err));
        }
        Ok(())
    }

    pub fn set_plan_mode(agent: &LiveAgent, on: bool) -> Result<(), String> {
        let rc = unsafe { hermit_agent_set_plan_mode(agent.ptr, if on { 1 } else { 0 }) };
        if rc != 0 {
            return Err("set_plan_mode failed".into());
        }
        Ok(())
    }

    pub fn set_approval(agent: &LiveAgent, approval: &str) -> Result<(), String> {
        let a = CString::new(approval).map_err(|e| e.to_string())?;
        let rc = unsafe { hermit_agent_set_approval(agent.ptr, a.as_ptr()) };
        if rc != 0 {
            return Err("set_approval failed".into());
        }
        Ok(())
    }

    pub fn set_effort(agent: &LiveAgent, effort: &str) -> Result<(), String> {
        let e = CString::new(effort).map_err(|e| e.to_string())?;
        let rc = unsafe { hermit_agent_set_effort(agent.ptr, e.as_ptr()) };
        if rc != 0 {
            return Err("set_effort failed".into());
        }
        Ok(())
    }

    pub fn attach_file(agent: &LiveAgent, path: &str) -> Result<(), String> {
        let p = CString::new(path).map_err(|e| e.to_string())?;
        let mut err = vec![0u8; 512];
        let rc = unsafe {
            hermit_agent_attach_file(
                agent.ptr,
                p.as_ptr(),
                err.as_mut_ptr() as *mut c_char,
                err.len(),
            )
        };
        if rc != 0 {
            return Err(cstr_lossy(&err));
        }
        Ok(())
    }

    pub fn pending_clear(agent: &LiveAgent) {
        unsafe { hermit_agent_pending_clear(agent.ptr) };
    }

    pub fn compact(agent: &LiveAgent) -> Result<(), String> {
        let mut err = vec![0u8; 512];
        let rc = unsafe {
            hermit_agent_compact(agent.ptr, err.as_mut_ptr() as *mut c_char, err.len())
        };
        if rc != 0 {
            return Err(cstr_lossy(&err));
        }
        Ok(())
    }

    pub struct UsageSnap {
        pub prompt: i64,
        pub out: i64,
        pub cost: f64,
        pub priced: bool,
        pub pct: f64,
    }

    pub fn usage(agent: &LiveAgent) -> Result<UsageSnap, String> {
        let mut prompt = 0i64;
        let mut out = 0i64;
        let mut cost = 0f64;
        let mut priced = 0i32;
        unsafe {
            hermit_agent_usage(agent.ptr, &mut prompt, &mut out, &mut cost, &mut priced);
        }
        let pct = ((prompt + out) as f64 / 128_000.0 * 100.0).min(99.0);
        Ok(UsageSnap {
            prompt,
            out,
            cost,
            priced: priced != 0,
            pct,
        })
    }

    pub fn new_session(agent: &LiveAgent) -> Result<String, String> {
        let mut buf = vec![0u8; 64];
        let rc = unsafe {
            hermit_agent_new_session(agent.ptr, buf.as_mut_ptr() as *mut c_char, buf.len())
        };
        if rc != 0 {
            return Err("new_session failed".into());
        }
        Ok(cstr_lossy(&buf))
    }

    pub fn switch_session(agent: &LiveAgent, id: &str) -> Result<(), String> {
        let i = CString::new(id).map_err(|e| e.to_string())?;
        let rc = unsafe { hermit_agent_switch_session(agent.ptr, i.as_ptr()) };
        if rc != 0 {
            return Err("switch_session failed".into());
        }
        Ok(())
    }

    pub fn session_history_json(agent: &LiveAgent) -> Result<String, String> {
        let ptr = unsafe { hermit_agent_history_json(agent.ptr) };
        if ptr.is_null() {
            return Ok("[]".into());
        }
        let json = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { free(ptr as *mut c_void) };
        Ok(json)
    }

    pub fn todo_text(agent: &LiveAgent) -> String {
        let ptr = unsafe { hermit_agent_todo(agent.ptr) };
        if ptr.is_null() {
            return String::new();
        }
        let s = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { free(ptr as *mut c_void) };
        s
    }

    pub fn export_md(agent: &LiveAgent, title: &str) -> Result<String, String> {
        let t = CString::new(title).map_err(|e| e.to_string())?;
        let ptr = unsafe { hermit_agent_export_md(agent.ptr, t.as_ptr()) };
        if ptr.is_null() {
            return Err("export failed".into());
        }
        let s = unsafe { CStr::from_ptr(ptr) }
            .to_string_lossy()
            .into_owned();
        unsafe { free(ptr as *mut c_void) };
        Ok(s)
    }

    pub fn creds_has(provider: &str) -> bool {
        let Ok(p) = CString::new(provider) else {
            return false;
        };
        unsafe { hermit_creds_has(p.as_ptr()) != 0 }
    }

    pub struct TurnCallbacks {
        pub on_assistant: Box<dyn FnMut(&str) + Send>,
        pub on_thought: Box<dyn FnMut(&str) + Send>,
        pub on_tool: Box<dyn FnMut(&str, &str, &str, &str) + Send>,
        pub on_tool_result: Box<dyn FnMut(&str, &str, &str, i32) + Send>,
        pub on_todo: Box<dyn FnMut(&str) + Send>,
        pub on_status: Box<dyn FnMut(&str) + Send>,
        pub gate: Arc<ConsentGate>,
        pub question_gate: Arc<ConsentGate>,
        pub emit_consent: Box<dyn FnMut(String, String, String, Option<String>) + Send>,
        pub emit_question: Box<dyn FnMut(String, String, Vec<String>) + Send>,
    }

    struct TurnUd {
        cb: *mut TurnCallbacks,
    }

    unsafe fn cstr(p: *const c_char) -> String {
        if p.is_null() {
            return String::new();
        }
        CStr::from_ptr(p).to_string_lossy().into_owned()
    }

    extern "C" fn c_assistant(text: *const c_char, len: usize, ud: *mut c_void) {
        if text.is_null() || ud.is_null() {
            return;
        }
        let s = unsafe { std::slice::from_raw_parts(text as *const u8, len) };
        let t = String::from_utf8_lossy(s);
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_assistant)(&t);
    }

    extern "C" fn c_thought(text: *const c_char, len: usize, ud: *mut c_void) {
        if text.is_null() || ud.is_null() {
            return;
        }
        let s = unsafe { std::slice::from_raw_parts(text as *const u8, len) };
        let t = String::from_utf8_lossy(s);
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_thought)(&t);
    }

    extern "C" fn c_tool(
        phase: *const c_char,
        id: *const c_char,
        name: *const c_char,
        detail: *const c_char,
        ud: *mut c_void,
    ) {
        if ud.is_null() {
            return;
        }
        let phase = unsafe { cstr(phase) };
        let id = unsafe { cstr(id) };
        let name = unsafe { cstr(name) };
        let detail = unsafe { cstr(detail) };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_tool)(&phase, &id, &name, &detail);
    }

    extern "C" fn c_tool_result(
        id: *const c_char,
        name: *const c_char,
        out: *const c_char,
        len: usize,
        exit: c_int,
        ud: *mut c_void,
    ) {
        if ud.is_null() {
            return;
        }
        let id = unsafe { cstr(id) };
        let name = unsafe { cstr(name) };
        let out = if out.is_null() {
            String::new()
        } else {
            let s = unsafe { std::slice::from_raw_parts(out as *const u8, len) };
            String::from_utf8_lossy(s).into_owned()
        };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_tool_result)(&id, &name, &out, exit);
    }

    extern "C" fn c_todo(text: *const c_char, ud: *mut c_void) {
        if ud.is_null() {
            return;
        }
        let t = unsafe { cstr(text) };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_todo)(&t);
    }

    extern "C" fn c_status(text: *const c_char, ud: *mut c_void) {
        if ud.is_null() {
            return;
        }
        let t = unsafe { cstr(text) };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        (cb.on_status)(&t);
    }

    extern "C" fn c_perm(
        tool: *const c_char,
        detail: *const c_char,
        preview: *const c_char,
        ud: *mut c_void,
    ) -> c_int {
        if ud.is_null() {
            return 0;
        }
        let tool = unsafe { cstr(tool) };
        let detail = unsafe { cstr(detail) };
        let preview = if preview.is_null() {
            None
        } else {
            Some(unsafe { cstr(preview) })
        };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        let id = format!(
            "c{}",
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_millis())
                .unwrap_or(0)
        );
        (cb.emit_consent)(id.clone(), tool.clone(), detail.clone(), preview);
        cb.gate.request(&id, &tool, &detail)
    }

    extern "C" fn c_ask(
        question: *const c_char,
        options: *const c_char,
        ans: *mut c_char,
        ans_sz: usize,
        ud: *mut c_void,
    ) -> c_int {
        if ud.is_null() || ans.is_null() || ans_sz == 0 {
            return -1;
        }
        let question = unsafe { cstr(question) };
        let options_raw = unsafe { cstr(options) };
        let opts: Vec<String> = if options_raw.is_empty() {
            Vec::new()
        } else if options_raw.trim_start().starts_with('[') {
            serde_json::from_str(&options_raw).unwrap_or_default()
        } else {
            options_raw
                .split(|c| c == '\n' || c == '|')
                .map(|s| s.trim().to_string())
                .filter(|s| !s.is_empty())
                .collect()
        };
        let turn = unsafe { &mut *(ud as *mut TurnUd) };
        let cb = unsafe { &mut *turn.cb };
        let id = format!(
            "q{}",
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_millis())
                .unwrap_or(0)
        );
        (cb.emit_question)(id.clone(), question.clone(), opts);
        match cb.question_gate.request_text(&id, "ask_user", &question) {
            None => -1,
            Some(text) => {
                let bytes = text.as_bytes();
                let n = bytes.len().min(ans_sz - 1);
                unsafe {
                    std::ptr::copy_nonoverlapping(bytes.as_ptr(), ans as *mut u8, n);
                    *ans.add(n) = 0;
                }
                0
            }
        }
    }

    pub fn run_turn(agent: &LiveAgent, text: &str, mut cb: TurnCallbacks) -> Result<(), String> {
        let prompt = CString::new(text).map_err(|e| e.to_string())?;
        let mut err = vec![0u8; 1024];
        let mut turn_ud = TurnUd {
            cb: &mut cb as *mut TurnCallbacks,
        };
        let hooks = HermitHooks {
            on_assistant: Some(c_assistant),
            on_thought: Some(c_thought),
            on_tool: Some(c_tool),
            on_tool_result: Some(c_tool_result),
            on_todo: Some(c_todo),
            on_status: Some(c_status),
            on_perm: Some(c_perm),
            on_ask: Some(c_ask),
            ud: &mut turn_ud as *mut TurnUd as *mut c_void,
        };
        let rc = unsafe {
            hermit_agent_turn(
                agent.ptr,
                prompt.as_ptr(),
                &hooks,
                err.as_mut_ptr() as *mut c_char,
                err.len(),
            )
        };
        if rc != 0 {
            return Err(cstr_lossy(&err));
        }
        Ok(())
    }

    pub fn store_list(workspace: &str) -> Vec<(String, String, i64)> {
        let Ok(ws) = CString::new(workspace) else {
            return Vec::new();
        };
        let mut ids = [[0i8; 128]; 200];
        let n = unsafe { hermit_store_list(ws.as_ptr(), ids.as_mut_ptr(), 200) };
        if n <= 0 {
            return Vec::new();
        }
        let mut out = Vec::new();
        for i in 0..(n as usize) {
            let id = unsafe { CStr::from_ptr(ids[i].as_ptr()) }
                .to_string_lossy()
                .into_owned();
            if id.is_empty() {
                continue;
            }
            let Ok(id_c) = CString::new(id.as_str()) else {
                continue;
            };
            let mut title_buf = vec![0u8; 128];
            let mut mtime: i64 = 0;
            let rc = unsafe {
                hermit_store_info(
                    ws.as_ptr(),
                    id_c.as_ptr(),
                    title_buf.as_mut_ptr() as *mut c_char,
                    title_buf.len(),
                    &mut mtime,
                )
            };
            let title = if rc == 0 {
                cstr_lossy(&title_buf)
            } else {
                id.clone()
            };
            out.push((id, title, mtime));
        }
        out
    }

    pub fn store_title_set(workspace: &str, id: &str, title: &str) -> bool {
        let Ok(ws) = CString::new(workspace) else {
            return false;
        };
        let Ok(i) = CString::new(id) else {
            return false;
        };
        let Ok(t) = CString::new(title) else {
            return false;
        };
        unsafe { hermit_store_title_set(ws.as_ptr(), i.as_ptr(), t.as_ptr()) == 0 }
    }

    pub fn store_delete(workspace: &str, id: &str) -> bool {
        let Ok(ws) = CString::new(workspace) else {
            return false;
        };
        let Ok(i) = CString::new(id) else {
            return false;
        };
        unsafe { hermit_store_delete(ws.as_ptr(), i.as_ptr()) == 0 }
    }

    pub fn creds_save(provider: &str, key: &str) -> bool {
        let Ok(p) = CString::new(provider) else {
            return false;
        };
        let Ok(k) = CString::new(key) else {
            return false;
        };
        unsafe { hermit_creds_save(p.as_ptr(), k.as_ptr()) == 0 }
    }

    pub struct ProviderSnap {
        pub name: String,
        pub model: String,
        pub has_key: bool,
        pub key_from: Option<String>,
    }

    pub fn providers_list() -> Result<Vec<ProviderSnap>, String> {
        let presets = [
            ("deepseek", "deepseek-flash"),
            ("openai", "gpt-4.1"),
            ("anthropic", "claude-sonnet-4"),
        ];
        Ok(presets
            .into_iter()
            .map(|(name, model)| {
                let has = creds_has(name)
                    || std::env::var(format!("{}_API_KEY", name.to_ascii_uppercase())).is_ok()
                    || (name == "openai" && std::env::var("OPENAI_API_KEY").is_ok())
                    || (name == "deepseek"
                        && (std::env::var("DEEPSEEK_API_KEY").is_ok()
                            || std::env::var("OPENAI_API_KEY").is_ok()));
                ProviderSnap {
                    name: name.into(),
                    model: model.into(),
                    has_key: has,
                    key_from: if has { Some("creds/env".into()) } else { None },
                }
            })
            .collect())
    }
}

#[cfg(feature = "engine")]
pub use live::*;
