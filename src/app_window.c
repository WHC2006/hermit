/* The app window (--app): the same engine and the same web/ front end as
 * `hermit --web`, in a native window instead of a browser tab.
 *
 * Why this exists: --web hands the UI to whatever browser the machine has,
 * which is right for a remote session on a phone but wrong as a desktop or
 * Windows application — no icon to double-click, no window of its own, and a
 * closing tab leaves the process running. Android has had the in-process
 * shape all along (app/android: libhermit.so + a WebView). This is that shape
 * for the two desktop platforms:
 *
 *   Linux    WebKitGTK 2 (webkit2gtk-4.1, GTK 3) — what Epiphany and most
 *            GNOME webviews already use, present on any desktop install
 *   Windows  WebView2 (Edge, evergreen on Windows 10 1903+)
 *
 * Both are a system component, not a bundled runtime: the binary stays the
 * release's ~3 MiB, and neither adds a package to `hermit` the CLI. The
 * engine stays a listening loopback server behind the window (cst-webui/1),
 * because it must work on a platform whose webview has no JS bridge of its
 * own; the page cannot tell the difference, and the port never leaves
 * 127.0.0.1.
 *
 * The window is built in C because that is what this project is. WebView2 is
 * a COM API and its header ships with a C interface (CINTERFACE + the Vtbl
 * macros), so no C++ file is needed; neither the build nor the running process
 * needs a C++ runtime. */

#include "cst_app.h"

#include "cst_hermit_glyph.h"
#include "cst_webui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* CST_APP_GUI is set by the build (Makefile / CMake) after a compile-and-link
 * probe for the platform webview: webkit2gtk-4.1 or -4.0 on Linux, the
 * WebView2 SDK header on Windows. A machine that lacks the development headers
 * still builds hermit — the CLI, the TUI and --web are unaffected — and this
 * file then compiles to the stub below, which says what to install. A release
 * binary is built with the probe passing, so the shipped AppImage and
 * hermit.exe do have the window; `hermit --app` on a build without it fails
 * with a message instead of a blank frame. */

#if !defined(CST_APP_GUI)
int cst_app_window_available(void) { return 0; }
int cst_app_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  (void)agent;
  (void)opts;
  fprintf(stderr,
          "hermit --app: this build has no native window.\n"
          "  Linux needs webkit2gtk-4.1 + gtk3 development headers;\n"
          "  Windows needs the WebView2 SDK (scripts/get_webview2.sh).\n"
          "  Meanwhile `hermit --web` serves the same UI for a browser.\n");
  return 1;
}
#else
int cst_app_window_available(void) { return 1; }
#endif

#if defined(CST_APP_GUI) && defined(__linux__) && !defined(_WIN32)
/* ------------------------------------------------------------------ Linux */

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>

typedef struct {
  GtkWidget *win;
  WebKitWebView *view;
  cst_webui_ctx_t *web;
  char url[512];
  /* The engine outlives the window: main() destroys it after the loop. */
  int quit;
} gtk_app_t;

static void app_on_destroy(GtkWidget *w, gpointer ud) {
  (void)w;
  gtk_app_t *a = ud;
  a->quit = 1;
  gtk_main_quit();
}

/* A window that cannot reach the engine must say so, not show a blank page. */
static void app_on_load_failed(WebKitWebView *v, WebKitLoadEvent ev,
                               const char *uri, GError *err, gpointer ud) {
  (void)v;
  (void)uri;
  (void)ud;
  if (ev != WEBKIT_LOAD_FINISHED)
    return;
  fprintf(stderr, "app: the page failed to load: %s\n",
          err ? err->message : "unknown error");
}

/* Links that want a real browser (an OAuth page, a docs site) go there; the
 * window keeps the agent's own UI. */
static int app_on_decide_policy(WebKitWebView *v, WebKitPolicyDecision *d,
                                WebKitPolicyDecisionType type, gpointer ud) {
  (void)v;
  (void)ud;
  if (type != WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION)
    return FALSE;
  WebKitNavigationAction *act =
      webkit_navigation_policy_decision_get_navigation_action(
          WEBKIT_NAVIGATION_POLICY_DECISION(d));
  WebKitURIRequest *req = webkit_navigation_action_get_request(act);
  const char *uri = req ? webkit_uri_request_get_uri(req) : NULL;
  if (!uri || strncmp(uri, "http://127.0.0.1", 16) == 0 ||
      strncmp(uri, "http://localhost", 16) == 0 ||
      strncmp(uri, "file:", 5) == 0 || strncmp(uri, "about:", 6) == 0)
    return FALSE; /* stay in the window */
  /* gtk_show_uri_on_window is deprecated in GTK 3.22+ and absent from some
   * distro builds; xdg-open is what it calls anyway. */
  char cmd[1200];
  snprintf(cmd, sizeof(cmd), "xdg-open '%s' >/dev/null 2>&1 &", uri);
  if (system(cmd) != 0)
    fprintf(stderr, "app: cannot open %s\n", uri);
  webkit_policy_decision_ignore(d);
  return TRUE;
}

int cst_app_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  gtk_app_t app;
  memset(&app, 0, sizeof(app));

  char err[256] = "";
  app.web = cst_webui_open(agent, opts, err, sizeof(err));
  if (!app.web) {
    fprintf(stderr, "app: %s\n", err[0] ? err : "cannot start the engine");
    return 1;
  }
  if (cst_webui_serve_begin(app.web, opts, app.url, sizeof(app.url), err,
                            sizeof(err)) != 0) {
    fprintf(stderr, "app: %s\n", err[0] ? err : "cannot serve the UI");
    cst_webui_close(app.web);
    return 1;
  }

  if (!gtk_init_check(NULL, NULL)) {
    /* A headless box (CI, ssh) has no display: --web is the honest answer,
     * and saying so beats GTK's "cannot open display" abort. */
    fprintf(stderr,
            "app: no display available; use `hermit --web` and open %s\n",
            app.url);
    cst_webui_serve_end(app.web);
    cst_webui_close(app.web);
    return 1;
  }

  app.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  gtk_window_set_title(GTK_WINDOW(app.win), HERMIT_NAME);
  gtk_window_set_default_size(GTK_WINDOW(app.win), 1180, 820);
  gtk_window_set_icon_name(GTK_WINDOW(app.win), "hermit");
  g_signal_connect(app.win, "destroy", G_CALLBACK(app_on_destroy), &app);

  app.view = WEBKIT_WEB_VIEW(webkit_web_view_new());
  /* The front end is a normal ES module page; the only thing it needs from
   * the view is that local storage works so the theme sticks. */
  WebKitSettings *set = webkit_web_view_get_settings(app.view);
  webkit_settings_set_enable_developer_extras(set, FALSE);
  webkit_settings_set_javascript_can_open_windows_automatically(set, FALSE);
  g_signal_connect(app.view, "load-failed", G_CALLBACK(app_on_load_failed),
                   &app);
  g_signal_connect(app.view, "decide-policy",
                   G_CALLBACK(app_on_decide_policy), &app);

  gtk_container_add(GTK_CONTAINER(app.win), GTK_WIDGET(app.view));
  gtk_widget_show_all(app.win);
  webkit_web_view_load_uri(app.view, app.url);
  fprintf(stderr, "app: %s\n", app.url);
  fflush(stderr);

  gtk_main();

  /* Closing the window stops the engine: the loop has returned, so nothing
   * is left to render and a lingering process would keep the port. */
  fprintf(stderr, "app: window closed\n");
  cst_webui_serve_end(app.web);
  cst_webui_close(app.web);
  return 0;
}

#endif /* Linux */

#if defined(CST_APP_GUI) && defined(_WIN32)
/* ---------------------------------------------------------------- Windows */

/* WebView2 through its C interface. The SDK header is COM but MIDL also emits
 * the CINTERFACE form (a Vtbl pointer plus ICoreWebView2_* macros), so this
 * stays a .c file: linking a C++ window would drag the C++ runtime into a
 * binary that is otherwise plain C.
 *
 * The loader is loaded with LoadLibrary, not linked. WebView2 ships
 * WebView2LoaderStatic.lib, but it is an MSVC C++ object: it wants
 * __security_cookie, _Init_thread_epoch and std::nothrow, none of which
 * MinGW's C runtime provides, and its IIDs collide with the header's
 * __declspec(selectany) ones. The DLL exports exactly the four functions this
 * file calls, is 165 KiB, and its only import is KERNEL32, so the release zip
 * carries it beside hermit.exe and nothing else changes. */
#define CINTERFACE
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wchar.h>

/* The SDK header is generated by MIDL for MSVC: it defines its IIDs with
 * __declspec(selectany), which gcc reads as "extern, yet initialized" and
 * warns about once per interface. It is vendored, so the file is included as
 * a system header (warnings off) rather than edited. */
#include <WebView2.h>

#define APP_WIN_CLASS L"hermit_app_window"

/* --- the loader, by hand ------------------------------------------------- */

typedef HRESULT(WINAPI *wv2_create_env_fn)(
    PCWSTR browser_executable_folder, PCWSTR user_data_folder,
    ICoreWebView2EnvironmentOptions *options,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *handler);

/* Only one entry point is used. The others (CreateCoreWebView2Environment,
 * CompareBrowserVersions, GetAvailableCoreWebView2BrowserVersionString) are
 * what a version picker would need; the evergreen runtime needs none. */
static wv2_create_env_fn wv2_create_env;

/* Loaded from the executable's own folder first, then from PATH: a zip the
 * user extracted anywhere must work, and an installed copy finds the DLL
 * beside hermit.exe either way. */
static HMODULE wv2_load(void) {
  wchar_t dir[MAX_PATH];
  DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) {
      wcscpy_s(slash + 1, MAX_PATH - (size_t)(slash + 1 - dir),
               L"WebView2Loader.dll");
      HMODULE m = LoadLibraryW(dir);
      if (m)
        return m;
    }
  }
  return LoadLibraryW(L"WebView2Loader.dll");
}

typedef struct app_win app_win_t;

/* The two completion handlers run on the UI thread, from inside
 * CreateCoreWebView2EnvironmentWithOptions / CreateCoreWebView2Controller;
 * they forward to the app struct. */
typedef struct {
  ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler iface;
  app_win_t *app;
} env_handler_t;

typedef struct {
  ICoreWebView2CreateCoreWebView2ControllerCompletedHandler iface;
  app_win_t *app;
} ctl_handler_t;

struct app_win {
  cst_webui_ctx_t *web;
  char url[512];
  HWND hwnd;
  ICoreWebView2Controller *controller;
  ICoreWebView2 *view;
  env_handler_t env_handler;
  ctl_handler_t ctl_handler;
  int failed;
};

/* --- the two COM handlers ------------------------------------------------
 *
 * A hand-written IUnknown: each interface exists only to receive one
 * callback. Both objects are members of the app_win_t on cst_app_run's stack
 * and therefore outlive every callback WebView2 can make, so AddRef/Release
 * only have to satisfy COM's contract, not to free anything — returning 1
 * from both is the honest implementation for an object that lives as long as
 * its window (it also sidesteps the fact that the ref count cannot sit at a
 * fixed offset from an interface pointer whose vtable pointer is field 0).
 *
 * QueryInterface answers IID_IUnknown only: WebView2 asks for the handler it
 * was given, never for anything else. */
static HRESULT STDMETHODCALLTYPE handler_qi(IUnknown *self, REFIID riid,
                                            void **out) {
  if (!out)
    return E_POINTER;
  if (IsEqualIID(riid, &IID_IUnknown)) {
    *out = self;
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE handler_addref(IUnknown *self) {
  (void)self;
  return 1;
}
static ULONG STDMETHODCALLTYPE handler_release(IUnknown *self) {
  (void)self;
  return 1;
}

static HRESULT STDMETHODCALLTYPE env_invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self,
    HRESULT result, ICoreWebView2Environment *env);
static HRESULT STDMETHODCALLTYPE ctl_invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self,
    HRESULT result, ICoreWebView2Controller *ctl);

/* Not const: the COM header declares lpVtbl as a plain pointer, so a const
 * table would need a cast at every use — and the table is written once, here. */
static ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandlerVtbl env_vtbl =
    {(void *)handler_qi, (void *)handler_addref, (void *)handler_release,
     (void *)env_invoke};
static ICoreWebView2CreateCoreWebView2ControllerCompletedHandlerVtbl ctl_vtbl =
    {(void *)handler_qi, (void *)handler_addref, (void *)handler_release,
     (void *)ctl_invoke};

static void app_resize(app_win_t *a) {
  if (!a->controller || !a->hwnd)
    return;
  RECT rc;
  GetClientRect(a->hwnd, &rc);
  /* A compound literal cannot be a macro argument here: the macro's own
   * parameter list would split it at the commas. */
  RECT bounds;
  bounds.left = 0;
  bounds.top = 0;
  bounds.right = rc.right - rc.left;
  bounds.bottom = rc.bottom - rc.top;
  ICoreWebView2Controller_put_Bounds(a->controller, bounds);
}

static void app_fail(app_win_t *a, const char *msg) {
  a->failed = 1;
  fprintf(stderr, "app: %s\n", msg);
  if (a->hwnd)
    PostMessageW(a->hwnd, WM_CLOSE, 0, 0);
}

/* The controller is ready. Nothing to do but show the page: the front end
 * paints itself. */
static HRESULT STDMETHODCALLTYPE ctl_invoke(
    ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *self,
    HRESULT result, ICoreWebView2Controller *ctl) {
  ctl_handler_t *h = (ctl_handler_t *)self;
  app_win_t *a = h->app;
  if (FAILED(result) || !ctl) {
    app_fail(a, "WebView2 could not create its controller");
    return S_OK;
  }
  a->controller = ctl;
  ICoreWebView2Controller_AddRef(ctl);
  if (FAILED(ICoreWebView2Controller_get_CoreWebView2(ctl, &a->view)) ||
      !a->view) {
    app_fail(a, "WebView2 gave no ICoreWebView2");
    return S_OK;
  }

  /* The window is the UI's only frame: the page's own chrome is the chrome. */
  ICoreWebView2Controller_put_IsVisible(ctl, TRUE);
  app_resize(a);

  wchar_t wurl[600];
  MultiByteToWideChar(CP_UTF8, 0, a->url, -1, wurl,
                      (int)(sizeof(wurl) / sizeof(wchar_t)));
  ICoreWebView2_Navigate(a->view, wurl);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE env_invoke(
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *self,
    HRESULT result, ICoreWebView2Environment *env) {
  env_handler_t *h = (env_handler_t *)self;
  app_win_t *a = h->app;
  if (FAILED(result) || !env) {
    /* No Edge WebView2 runtime: the one dependency this window has, and the
     * message should say so instead of showing a frame that never fills. */
    app_fail(a,
             "WebView2 is not available on this machine.\n"
             "  Install the Evergreen WebView2 Runtime from Microsoft (it "
             "ships with\n"
             "  Windows 11 and recent Windows 10), or use `hermit --web`.");
    return S_OK;
  }
  HRESULT hr = ICoreWebView2Environment_CreateCoreWebView2Controller(
      env, a->hwnd, (ICoreWebView2CreateCoreWebView2ControllerCompletedHandler
                          *)&a->ctl_handler);
  if (FAILED(hr))
    app_fail(a, "WebView2 could not create a controller for this window");
  return S_OK;
}

/* --- the window --------------------------------------------------------- */

static LRESULT CALLBACK app_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  app_win_t *a = (app_win_t *)GetWindowLongPtrW(h, GWLP_USERDATA);
  switch (msg) {
  case WM_SIZE:
    if (a)
      app_resize(a);
    return 0;
  case WM_DESTROY:
    PostQuitMessage(0);
    return 0;
  case WM_CLOSE:
    DestroyWindow(h);
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

int cst_app_run(cst_agent_t *agent, const cst_webui_opts_t *opts) {
  app_win_t app;
  memset(&app, 0, sizeof(app));
  app.env_handler.app = &app;
  app.env_handler.iface.lpVtbl = &env_vtbl;
  app.ctl_handler.app = &app;
  app.ctl_handler.iface.lpVtbl = &ctl_vtbl;

  char err[256] = "";
  app.web = cst_webui_open(agent, opts, err, sizeof(err));
  if (!app.web) {
    fprintf(stderr, "app: %s\n", err[0] ? err : "cannot start the engine");
    return 1;
  }
  if (cst_webui_serve_begin(app.web, opts, app.url, sizeof(app.url), err,
                            sizeof(err)) != 0) {
    fprintf(stderr, "app: %s\n", err[0] ? err : "cannot serve the UI");
    cst_webui_close(app.web);
    return 1;
  }

  /* Why the loader comes first: without it there is no window at all, and a
   * message about a missing DLL is more useful than one about COM. */
  HMODULE loader = wv2_load();
  FARPROC fn = loader ? GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions") : NULL;
  if (!fn) {
    fprintf(stderr,
            "app: WebView2Loader.dll is missing.\n"
            "  It ships next to hermit.exe in the release zip; keep the two "
            "together,\n"
            "  or use `hermit --web`.\n");
    cst_webui_serve_end(app.web);
    cst_webui_close(app.web);
    return 1;
  }
  wv2_create_env = (wv2_create_env_fn)(void *)fn;

  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (FAILED(hr)) {
    fprintf(stderr, "app: COM would not start (0x%08lx)\n", (unsigned long)hr);
    cst_webui_serve_end(app.web);
    cst_webui_close(app.web);
    return 1;
  }

  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = app_wndproc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  wc.lpszClassName = APP_WIN_CLASS;
  wc.hIcon = LoadIconW(inst, L"IDI_APPLICATION");
  RegisterClassExW(&wc);

  wchar_t title[128];
  MultiByteToWideChar(CP_UTF8, 0, HERMIT_NAME, -1, title,
                      (int)(sizeof(title) / sizeof(wchar_t)));
  app.hwnd = CreateWindowExW(0, APP_WIN_CLASS, title, WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1180, 820, NULL,
                             NULL, inst, NULL);
  if (!app.hwnd) {
    fprintf(stderr, "app: cannot create the window (error %lu)\n",
            (unsigned long)GetLastError());
    CoUninitialize();
    cst_webui_serve_end(app.web);
    cst_webui_close(app.web);
    return 1;
  }
  SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, (LONG_PTR)&app);
  ShowWindow(app.hwnd, SW_SHOWNORMAL);

  /* Keep the profile beside the executable's config, not in Edge's default
   * per-user cache: an app that leaves nothing to find is easier to trust
   * and easier to delete. The path is UTF-16, as WebView2 wants. */
  wchar_t data_dir[MAX_PATH];
  if (SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, data_dir) == S_OK) {
    wcscat_s(data_dir, MAX_PATH, L"\\hermit\\webview2");
    SHCreateDirectoryExW(NULL, data_dir, NULL);
  } else {
    data_dir[0] = 0;
  }

  hr = wv2_create_env(
      NULL, data_dir[0] ? data_dir : NULL, NULL,
      (ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *)&app
          .env_handler);
  if (FAILED(hr)) {
    char msg[256];
    snprintf(msg, sizeof(msg),
             "WebView2 is not available (0x%08lx). Install the Evergreen "
             "WebView2 Runtime, or use `hermit --web`.",
             (unsigned long)hr);
    app_fail(&app, msg);
  }

  fprintf(stderr, "app: %s\n", app.url);
  fflush(stderr);

  MSG m;
  while (GetMessageW(&m, NULL, 0, 0) > 0) {
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }

  fprintf(stderr, "app: window closed\n");
  if (app.view)
    ICoreWebView2_Release(app.view);
  if (app.controller)
    ICoreWebView2Controller_Release(app.controller);
  CoUninitialize();
  cst_webui_serve_end(app.web);
  cst_webui_close(app.web);
  return app.failed ? 1 : 0;
}

#endif /* Windows */
