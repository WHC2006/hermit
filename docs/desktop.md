# Hermit Desktop

三层界面，同一份引擎、同一份 `web/` 前端：

| 形态 | 入口 | 说明 |
|---|---|---|
| 原生窗口 | `hermit --app` | 独立窗口、自己的图标；Linux 用 WebKitGTK 2，Windows 用 WebView2 |
| 终端 | `hermit` | TUI，全功能，不需要图形环境 |
| 浏览器 | `hermit --web` | 内建 SPA，miuix 设计令牌，无构建步骤 |

Android 是第四种：进程内 WebView，走 JNI 桥而不是 HTTP（见
[packaging.md](packaging.md)）。四者共用 `src/webui.c` 的路由表与 `web/` 下的
前端文件，没有第二套语义。

## `--app`

`hermit --app` 起一个真正的窗口：任务栏/程序坞里是一个应用，标题是 `Hermit`，
关窗即退出。窗口内仍是一个 loopback HTTP 服务（`cst-webui/1`），加载
`http://127.0.0.1:<随机端口>/`——桌面 webview 没有自己的 JS bridge，复用
`--web` 的这套协议比自己再造一套更可靠，页面也分不出区别。端口默认自动选空闲
的（`--web-port 0`），因为 8787 常常已经被用户自己开的 `hermit --web` 占着；
显式给了 `--web-port` 就按给的来。

```sh
hermit --app                          # 窗口，端口自动
hermit --app --workspace ~/proj       # 指定工作区
hermit --app -p "解释这个仓库"        # 开窗后立刻跑一个 turn
hermit --app --web-port 8790          # 固定端口（调试用）
```

窗口只加载 127.0.0.1，外链（OAuth、文档站）走 `xdg-open` / 默认浏览器，
不接管窗口。

### 依赖是一个系统组件，不是打包的运行时

| 平台 | 引擎 | 谁提供 |
|---|---|---|
| Linux | WebKitGTK 2（`webkit2gtk-4.1`，GTK 3） | 发行版（Epiphany、GNOME 的 webview 就是它） |
| Windows | WebView2（Edge） | Windows 10 1903+ 自带，或装 Evergreen Runtime |

不打包浏览器，是为了让发布包保持几 MB 而不是一百多 MB。代价是这台机器上
得有那个组件：没有的话 `--app` 打印一条明确的提示（Linux 建议用 `--web`，
Windows 建议装 Evergreen Runtime），不会留一个永远不刷新的空窗口。

## 构建：探测，不假设

`src/app_window.c` 只有一个文件，但编出来的形态取决于机器：

* `scripts/app_gui.sh` **真正编译并链接**一个两行的 webview 程序，链接成功才算
  有工具链。只看 `pkg-config --exists` 会放过「有头文件没库」的情况（
  `webkit2gtk-4.1` 与 `4.0` 就常这样混），那时链接阶段才炸。
* 探测不到就编成 stub：`--app` 打印该装什么，CLI/TUI/`--web` 完全不受影响。
  静态 musl 发布包（`hermit-<ver>-linux-*.tar.gz`）就是这种，因为它链接不了
  系统的 GLib/GTK。

```sh
# CMake：探测自动跑，配置末尾会说
cmake -S . -B build && cmake --build build
# -- hermit --app: native window enabled

# Make：脚本的输出直接进 CFLAGS/LDLIBS
make hermit
```

CMake 的探测用 `CC=${CMAKE_C_COMPILER}` 去问——交叉编译时问宿主的 `cc` 会把
x86 的 GTK 头塞进一个 PE 目标。

### Windows：`WebView2Loader.dll`

SDK 里的 `WebView2LoaderStatic.lib` 不能用：它是 MSVC 编译的 C++ 对象，链接时
要 `__security_cookie`、`_Init_thread_epoch` 和 `std::nothrow`，MinGW 的 C
运行时一个都没有，而且它的 IID 定义还会和头文件里的
`__declspec(selectany)` 撞车。

所以 `src/app_window.c` 用 `LoadLibrary` 打开 `WebView2Loader.dll`，只取
`CreateCoreWebView2EnvironmentWithOptions` 一个入口。这个 DLL 165 KiB，只
import `KERNEL32`，跟着 `hermit.exe` 一起进 zip 和安装包——「解压即用」仍然
成立。

```sh
scripts/get_webview2.sh   # NuGet 取 SDK 到 third_party/webview2/
```

顺带生成一个 `EventToken.h`（大写）别名：MinGW 只提供小写的
`eventtoken.h`，而 SDK 头按 Windows 的习惯写大写的 include。

### Linux AppImage：两个二进制

AppImage 里放两个可执行文件，`AppRun` 启动时选：

| 文件 | 构建 | 用来 |
|---|---|---|
| `usr/bin/hermit-app` | glibc，链接系统 WebKitGTK | 开窗口 |
| `usr/bin/hermit` | 静态 musl，无依赖 | 兜底：TUI / `--web` |

`AppRun` 先看 `hermit-app` 在不在、系统有没有 `libwebkit2gtk-4.x`。都有就
`exec` 它；没有就退到静态那个，且在没有窗口时把 `--app` 翻译成
`--web --web-open`——桌面项按的是 `--app`，用户至少还能看到界面，而不是一个
不动的进程。

```sh
HERMIT_APP_BIN=build/hermit scripts/build_appimage.sh
# 或让脚本自己找 build-linux-gui/hermit、build/hermit
```

## 安装到应用菜单

```sh
make install-user        # ~/.local/bin/hermit + ~/.local/share/applications/
```

装两个桌面项：

| 文件 | `Exec` | `Terminal` |
|---|---|---|
| `hermit.desktop` | `hermit --app` | `false` |
| `hermit-tui.desktop` | `hermit` | `true` |

`~/.local/share` 和 `/usr/local/share` 本来就在 XDG 搜索路径上，所以
`PREFIX=/usr/local` 与 `make install-user` 走同一段安装逻辑，不需要分支。

Windows 的 NSIS 安装包建一个 `Hermit.lnk`（`--app`），完成页的「启动」按钮
也是它；旧的 `Hermit WebUI.lnk`（`--web --web-open`）在卸载时一并清掉。

## 产品环境变量

`HERMIT_*` 优先，`CST_*` 仍接受（见 `hermit_getenv`）。配置目录 `~/.config/hermit`。
