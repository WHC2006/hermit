# 打包与分发

四个端，四条产线，都从同一棵树、同一份 `web/` 前端出发：

| 产物 | 命令 | 大小 | 目标 |
|---|---|---|---|
| `dist/Hermit-<ver>-x86_64.AppImage` | `scripts/build_appimage.sh` | 4 MB | Linux x86_64 桌面 |
| `dist/hermit-<ver>-windows-x86_64.zip` | `scripts/package_windows.sh` | 4 MB | Windows x86_64 |
| `dist/hermit-<ver>-linux-<arch>.tar.gz` | `scripts/package_linux.sh` | 3 MB | Linux 静态（三个架构） |
| `dist/hermit-<ver>-arm64-v8a.apk` | `scripts/build_apk.sh` | 1.4 MB | Android arm64-v8a |

AppImage 与 APK 是**单文件双击即用**；Windows 的 zip 与 NSIS 安装包同理（解压或
安装，然后双击菜单项）。Linux 的 tar.gz 是给脚本和服务器用的，静态、无依赖。

每个产物都带 `LICENSE`（MPL-2.0），随二进制一起分发：tar.gz 与 zip 在包根
（Linux 叫 `LICENSE`，Windows 叫 `LICENSE.txt`，同一目录还有
`LICENSE.lazybox`、`LICENSE.WebView2.txt`），NSIS 安装包把它装进
`%LOCALAPPDATA%\Programs\hermit\LICENSE.txt`，AppImage 里是
`usr/share/doc/hermit/LICENSE`，APK 里是 `assets/LICENSE.txt`。

除 TUI 外，每个端都有一个自己的 app 形态：AppImage 的桌面项跑 `--app`
（WebKitGTK 窗口）、Windows 开始菜单跑 `hermit.exe --app`（WebView2 窗口）、
APK 是启动器图标（进程内 WebView）。它们共用同一张路由表和同一份前端。

## AppImage

```sh
make hermit                                    # 静态兜底二进制
cmake -B build-linux-gui && cmake --build build-linux-gui --target cst-agent
                                               # 带窗口的那个（链接系统 WebKitGTK）
APPIMAGETOOL=/path/to/appimagetool \
  scripts/build_appimage.sh                    # → dist/Hermit-<ver>-x86_64.AppImage
```

脚本手工组装 AppDir，然后交给 `appimagetool` 压成 squashfs。

**两个二进制**，因为 `--app` 需要静态 musl 链接不了的 GTK：

| 文件 | 来源 | 作用 |
|---|---|---|
| `usr/bin/hermit-app` | `HERMIT_APP_BIN`（默认找 `build-linux-gui/hermit`、`build/hermit`） | 开窗口 |
| `usr/bin/hermit` | `HERMIT_BIN` / `./hermit` | 静态兜底：TUI、`--web` |

`AppRun` 是个 shell 包装（不是符号链接），启动时先确认系统真有
`libwebkit2gtk-4.x`，有就用 `hermit-app`，没有就退到静态二进制并把 `--app`
翻译成 `--web --web-open`——桌面项按的是 `--app`，用户至少还能看到界面。

装了两个 `.desktop`：`hermit.desktop`（`Exec=hermit --app`，
`Terminal=false`）与 `hermit-tui.desktop`（`Exec=hermit`，`Terminal=true`）。

几个曾经踩过的点：

* **`.DirIcon` 必须是 PNG**。SVG 会打 warning，新版本 appimagetool 直接拒绝。
  有 `rsvg-convert` 就现场转 256×256，否则退回 SVG 加 warning。
* **不能直接写到正在运行的镜像上**。AppImage 从文件本身执行，覆盖写会得到
  `Text file busy`。脚本先写 `<target>.new.<pid>` 再 `mv -f`，rename 是原子的，
  正在跑的进程保留旧 inode。
* **appimagetool 自带的 runtime 下载已经失效**。它去 GitHub 取 type2 runtime，
  那个 URL 现在返回 302 而工具不跟随。先手动下载一次，用
  `APPIMAGE_RUNTIME=/path/to/runtime-x86_64` 传进去（脚本也会找
  `.gen/`、`~/.cache/appimage/`、`/tmp/`）。

验证：

```sh
./dist/Hermit-*-x86_64.AppImage --version          # hermit 1.2.8
./dist/Hermit-*-x86_64.AppImage --web --web-port 0 --workspace /tmp/ws
```

前端资源由引擎内嵌，7 个文件都应该 200：`/`、`app.js`、`style.css`、
`miuix-tokens.css`、`model.js`、`render.js`、`api.js`。

窗口：

```sh
./dist/Hermit-*-x86_64.AppImage --app        # 等价于双击桌面项
```

`AppRun` 会选中 `hermit-app`，出现一个 1180×820 的窗口，日志第一行是
`app: http://127.0.0.1:<随机端口>/`。用 `pgrep -af hermit-app` 能看到它和
`WebKitNetworkProcess` / `WebKitWebProcess` 两个子进程；关掉窗口，进程就没了。

## Windows

```sh
scripts/bootstrap_windows.sh      # 交叉编译 + 打包（含 NSIS 安装包）
```

见 [README-windows.md](README-windows.md) 的应用窗口一节。

## APK

```sh
scripts/build_third_party_android.sh arm64-v8a all   # 一次性：静态 mbedTLS + curl
scripts/build_apk.sh --install                       # 构建 + adb 安装 + 启动
```

### 结构

引擎在**同一个进程**里：`lib/arm64-v8a/libhermit.so` 是 `libcstcore.a` 加上
一层 JNI 桥（`app/android/jni/hermit_jni.c`），`System.loadLibrary("hermit")`
之后 Java 直接调 C。前端仍然是一套 `web/`，但它对引擎说 JS bridge，不说
HTTP。

请求路径只有两条函数：

| JS | Java | C |
|---|---|---|
| `window.Engine.request(m,p,b)` | `nativeRequest` | `cst_webui_request()` |
| `window.Engine.poll()` | `nativePoll` | `cst_webui_poll()` |

`cst_webui_request()` 跑的是**和 `hermit --web` 完全相同的那张路由表**，只是
"连接"从 socket 换成内存里的 `cst_http_reqin_t`，响应收集进一个 buffer
（`src/http_srv.c` 的 mem 模式）。所以桌面和 Android 共用一份 handler、
一份前端，没有第二套语义需要同步。`web/api.js` 检测到 `window.Engine` 就
走原生桥，否则退回 `fetch()` —— 同一个文件，两个宿主。

页面本体也不走网络：`MainActivity` 把 7 个 asset 读进内存，
`shouldInterceptRequest` 用它们回答 `http://hermit.local/`。这个域名不解析，
只是给页面一个 origin（`localStorage` 和 ES module 需要一个）。

之前那版是子进程 + loopback，有三个这个架构没有的失败模式：子进程可能
在打印端口前就死掉（黑屏）、端口可能被抢占、`usesCleartextTraffic` 要为
整个 app 打开。现在这三条都不存在，清单里也没有 cleartext。

### 首次启动没有 API key

引擎**故意允许无 key 启动**——Android 上没有任何控制台可以输入 key，页面是
唯一入口。`cst_agent_config_defaults()` 只从 settings.json / credentials
里填它找得到的，找不到就空着：

1. 引擎启动，`GET /api/state` 里 `key_set:false`；
2. 页面加载后 `GET /api/state` 看到 `key_set:false`，自动弹出
   「提供商与 API key」；
3. 用户选提供商、粘贴 key、保存 → `POST /api/provider` 校验并写进
   `<filesDir>/.config/hermit/credentials`（0600）；
4. 之后所有轮次都用这个 key。

`/api/turn` 在缺 key 时回 400 `{need_key:true}`，所以即使用户先点了发送，
前端也会打开同一个弹窗，而不是显示一个上游 401。

### 构建细节

没有 Gradle：只有一个 Activity、没有第三方库，`aapt2 + javac + d8 + apksigner`
就是全部工具链，整条流水线留在 shell 里、可复现。

* `cmake --target hermit_jni` 产 `libhermit.so`；`llvm-strip --strip-unneeded`
  而不是 `--strip-all`——JNI 符号是动态查的，剥掉就是
  `UnsatisfiedLinkError`。
* `javac --release 11`，不是 `-source 8`：JDK 17+ 在 `-source 8` 下把
  lambda metafactory 藏在 `java.base` 外面，编译直接失败。
* `aapt2` 不接受空的 `mipmap-*` 目录。
* 静态 libcurl 的依赖要走 `CMAKE_SHARED_LINKER_FLAGS`：共享库不吃
  `CMAKE_EXE_LINKER_FLAGS`。
* 签名密钥由 secret `SHA_512_KEY` 确定性派生：release 工作流把它写到
  `$RUNNER_TEMP/sha512.key`，经 `HERMIT_SIGNING_SEED_FILE` 交给
  `scripts/android_signing_key.py`，得到固定的 RSA-2048 私钥（PKCS#8 DER）与
  自签证书（`CN=Hermit`，有效期 2026-01-01 至 2049-12-31），再用
  `apksigner sign --key/--cert` 签 APK。同一 secret 在每台机器、每次 CI 上都得到
  同一张证书，本地也可以复现：
  `python3 scripts/android_signing_key.py --seed-file <file> --out-dir DIR`。
  优先级：`--debug`（构建树里一次性的 `CN=Hermit Debug` key）→
  `HERMIT_SIGNING_SEED` / `HERMIT_SIGNING_SEED_FILE` →
  `HERMIT_KEYSTORE`（CI 的 `ANDROID_KEYSTORE_B64`，`.jks` 的 base64，可选
  `ANDROID_KEYSTORE_PASS`）→ 仓库里公开的测试 key
  `app/android/hermit-release.jks`（别名 `hermit`，口令 `hermit-release`）。
  有 `SHA_512_KEY` 时它就是发布签名身份，因此 protected 环境里别让 secret 泄露。
* 1.4.1 及更早的 APK 是每次构建现生成 key 签的（证书各不相同），与这把固定
  key 不匹配，所以换到 1.4.2 起第一次安装要先卸载旧版：`adb uninstall xyz.whcself.hermit`。

## 真机验证记录

联想 TB711FU（arm64-v8a，Android 17 / SDK 37）：

```sh
adb install -r dist/hermit-1.2.8-arm64-v8a.apk
adb logcat -s Hermit:I
```

* WebView 加载成功，标题 `(未命名) — Hermit`。
* 配置弹窗列出 8 个提供商、模型与 key 输入框；选 deepseek 填 key 保存后
  `/api/state` 变成 `key_set:true, key_from:"saved"`。
* **46 轮真实对话全部通过**（真 deepseek key，含 6 轮 shell 工具轮），
  零页面错误；context 从 6.0k 长到 17k / 1.00M，单轮 ¥0.0004–¥0.0071。
* 进程内 `cst_webui_request()` 在 bionic 上正常：`/api/state` 返回真实
  workspace、session、provider。
* shell 工具在设备上能跑（`uname -a` 返回 `Linux localhost 6.6.118-
  android15-… aarch64 Toybox`）。
* 界面按 miuix 复核后修了四处真实缺陷：状态栏遮挡（edge-to-edge 下缺
  safe-area）、触摸目标只有 30–32px、最小字号被系统 0.85 缩放压到 9.35px、
  会话时间显示成「20758 天前」（秒被当成毫秒）。
* 横竖屏都对：竖屏（853px）会话栏收成抽屉，横屏（1280px）恢复三栏
  `264px 716px 300px`。

| 首启配置弹窗 | 一轮真实对话 |
|---|---|
| ![API key 弹窗](img/android-setup.png) | ![对话](img/android-turn.png) |

`tools/cdp_probe.py` / `cdp_setup.py` / `cdp_turn.py` 是这次用的检查工具：
通过 WebView 的 devtools 端口（`adb forward tcp:9333
localabstract:webview_devtools_remote_<pid>`）注入 JS，读 DOM、填表单、发消息，
不需要 root 也不需要 `run-as`。

另外三个是为这次真机验证新加的：`cdp_soak.py`（连发 N 轮并逐轮记录
回答、状态、上下文、页面异常，`--tool` 走工具轮）、`cdp_audit.py`（量
布局：触控目标尺寸、小于 12px 的文字、横向溢出、安全区）、`shot_ascii.py`
（没有图像查看器时用字符画检查截图的整体结构）。

`vp_probe.py` 是量软键盘的那一个：它打印 `innerHeight`、`visualViewport`
的 top/height、`.app` 的盒子、composer 的底边，键盘开/关各一次，用来区分
"窗口被缩小"和"内容被平移"。注意 `VisualViewport` 只在真实 IME 弹出时才变，
用 CDP 调 `focus()` 不会触发——必须 `adb shell input tap` 点输入框。
