# 打包与分发

两个产物，两条互不依赖的命令，都从同一棵树、同一份 `web/` 前端出发：

| 产物 | 命令 | 大小 | 目标 |
|---|---|---|---|
| `dist/Hermit-<ver>-x86_64.AppImage` | `scripts/build_appimage.sh` | 2.4 MB | Linux x86_64 桌面 |
| `dist/hermit-<ver>-arm64-v8a.apk` | `scripts/build_apk.sh` | 1.4 MB | Android arm64-v8a |

两者都是**单文件**：AppImage 自带运行时，APK 自带引擎与前端。没有安装器、
没有运行时依赖、不需要 root。

## AppImage

```sh
make hermit                                    # 或已有 ./hermit
APPIMAGETOOL=/path/to/appimagetool \
  scripts/build_appimage.sh                    # → dist/Hermit-<ver>-x86_64.AppImage
```

脚本手工组装 AppDir：`usr/bin/hermit`、指向它的 `AppRun`、`.desktop` 条目、
SVG 图标（`icons/agent-motion/icons/idle.svg`，缺失时退回内联图形）与 AppStream
元数据，然后交给 `appimagetool` 压成 squashfs。

两个曾经踩过的点：

* **`.DirIcon` 必须有**。没有它会打一条 warning，而且更新版本的 appimagetool
  会直接拒绝构建。
* **不能直接写到正在运行的镜像上**。AppImage 从文件本身执行，覆盖写会得到
  `Text file busy`。脚本先写 `<target>.new.<pid>` 再 `mv -f`，rename 是原子的，
  正在跑的进程保留旧 inode。

验证：

```sh
./dist/Hermit-*-x86_64.AppImage --version          # hermit 1.2.6
./dist/Hermit-*-x86_64.AppImage --web --web-port 0 --workspace /tmp/ws
```

前端资源由引擎内嵌，7 个文件都应该 200：`/`、`app.js`、`style.css`、
`miuix-tokens.css`、`model.js`、`render.js`、`api.js`。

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
* 签名用构建树里一次生成的自签 key（`CN=Hermit Debug`）；发布请换成自己的。

## 真机验证记录

联想 TB711FU（arm64-v8a，Android 17 / SDK 37）：

```sh
adb install -r dist/hermit-1.2.6-arm64-v8a.apk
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
