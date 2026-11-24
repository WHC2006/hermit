# 端侧微应用锻造（forge）

一份 JSON spec，一个**真实、独立可安装的 Android APK**：自己的包名、自己的
启动器名字、自己的图标、自己的签名。锻造出来的东西不是网页壳、不是容器里的
沙箱页面，而是一个原生 Activity，界面由声明式 DSL 在运行时用平台控件画出来。

```
spec.json ──┐
            ├──► 改名 manifest（原位） ──► 换图标 ──► 塞入 spec 资源
shell.apk ──┘                                            │
                                                         ▼
                        RSA-2048 自签 + APK Signature Scheme v2 ──► 存储（按 hash 命名）
```

## 为什么是 APK，不是"微应用运行时"

每个 forged app 都是**独立安装的包**，不是宿主里的一个页面：

* 桌面图标点开就是它，没有"先开 Hermit 再选应用"；
* 卸载 Hermit 不影响它，卸载它也不影响 Hermit；
* 它没有网络权限要求，没有宿主进程可以崩溃，也没有 JS 沙箱要越狱；
* `am start` 的目标是它自己的包名，别的应用无法伪造一个同名入口。

代价是**外壳固定**：能画什么由 `ForgeRenderer` 的 DSL 决定，不是任意代码。
这是有意的——spec 是数据，来自一个可能不可信的来源，数据坏掉只能画不出来，
不能把应用崩掉。

## 四个入口，一条构建路径

| 入口 | 用法 |
|---|---|
| 命令行 | `hermit --forge --forge-spec app.json [--forge-install[=SERIAL]]` |
| TUI | `/forge build app.json`、`/forge list`、`/forge install <sha>` |
| HTTP / Web UI | `POST /api/forge`（body 就是 spec）、`GET /api/forge`（列表） |
| **工具** | `forge_app(spec)` —— 模型自己锻造，不用人代劳 |
| **技能** | `skill("forge")` —— 汇编进二进制的设计指南 |

### 手机上的一条龙

在**平板/手机自己身上**也能走完整条链路，不需要连电脑：

```
spec  ──►  /api/forge（本进程）  ──►  files/…/.hermit/forge/out/<sha>/app.apk
                                          │
                                          ▼
                         ForgeInstall ──► 系统安装器（ACTION_VIEW + content://）
                                          │
                                          ▼
                                   装上、点开、走秒
```

两处平台缺口补在 JNI 里（`app/android/jni/hermit_jni.c` 的
`nativeForgeSetup`）：

* **外壳模板**。桌面版探 `dist/forge-shell-<abi>.apk`，而 APK 里没有
  `dist/` 目录。`scripts/build_apk.sh` 把模板打进 `assets/forge/forge-shell.apk`，
  `Engine.stageShellTemplate()` 在引擎启动前解到 `filesDir/`，再
  `setenv("HERMIT_FORGE_SHELL", …)` 指过去。没有它 `/api/forge` 只会回
  `ready:false`。
* **装机**。`cst_forge_cli_install()` 在桌面上 fork 一个 `adb`；应用沙箱里
  没有 adb，而且应用**就是**设备侧。所以 C 侧留了一个
  `cst_forge_set_installer()` 回调，Android 注册的实现在
  `ForgeInstall.install()`：把 APK 拷到 `cacheDir/forge-share/`，
  再用 `ACTION_VIEW` + `ForgeFiles`（自己写的极简 FileProvider，
  因为项目没有 Gradle/AndroidX）触发系统安装器。

  `/api/forge/apk?install=1` 的回复里因此多一个 `installer` 字段：
  `adb` 表示装完了，`system` 表示**只是交给了系统安装器**，还要用户在
  弹窗上点确认。页面据此显示「已安装」还是「待确认」——把前者用在后者上
  就是一句会被拆穿的谎。

前三者都落到 `cst_forge_build_text()`：读外壳、解析 spec、打开存储、载入签名密钥、
构建。差别只在前端——命令行打印 JSON 或装盘，TUI 打印成行，HTTP 回 JSON 并
在侧栏里画出来。

后两者是给**模型**的：

* **`forge_app` 工具**（`src/tools/forge_tool.c`）让模型在一轮对话里把应用
  做出来：参数是工作区相对路径的 spec，回 `built|cached <label> (v<n>, <bytes>)`
  + 包名 + `sha256` + APK 路径 + 安装提示。它刻意**不**做三件事——不安装
  （那是 shell 工具和用户的事）、不改 spec（那是 `write_file`/`edit_file`）、
  不接受工作区外的路径（绝对路径必须落在工作区内，`os_realpath` 之后校验）。
  省略 `spec` 就列出存储里已有的应用。
* **`forge` 技能**（`src/skill_builtin.c`，**编译进二进制**）是 spec 的设计指
  南：锻造循环、字段表、节点表、动作表，以及"最容易踩的坑"。Android 上没有
  checkout，磁盘上找不到技能目录，所以它必须汇编进去；扫描到的同名技能优先，
  用户写的 `forge` 会盖住内置的。

```sh
# 一次性准备外壳模板（需要 aapt2/d8/javac）
sh scripts/build_shell.sh                       # → dist/forge-shell-arm64-v8a.apk

# 锻造
./hermit --forge --forge-spec app.json --forge-json
# {"ok":true,"apk":"~/.hermit/forge/out/<sha>/app.apk",
#  "package":"xyz.whcself.hermit.aefe899c74558f20b08bbc1","label":"Counter",
#  "versionCode":3,"bytes":172395,"sha256":"...","cached":false}

# 装到连着的设备上
./hermit --forge --forge-spec app.json --forge-install
```

外壳模板的查找顺序：`--forge-shell` → `HERMIT_FORGE_SHELL` → 可执行文件同目录
→ 同目录 `/dist` → 上级 `dist/`，每个位置都试 `forge-shell-arm64-v8a.apk` 和
`forge-shell-x86_64.apk`。存储根：`--forge-root` → `HERMIT_FORGE_ROOT` →
`~/.hermit/forge`。

**一个存储 = 一把签名密钥**。换存储根就是换签名，同一个包名会因为签名不同而
装不上去（`INSTALL_FAILED_UPDATE_INCOMPATIBLE`）。这是特性，不是 bug：它保证
"别人伪造不了你的应用"。

## spec

```json
{
  "id": "counter",
  "label": "Counter",
  "versionCode": 3,
  "state": { "count": 0, "name": "", "items": [] },
  "screen": {
    "type": "scroll", "pad": 20, "gap": 14,
    "children": [
      { "type": "text", "text": "Tapped {count} times", "color": "#9aa" },
      { "type": "button", "text": "+1",
        "action": { "do": "set", "key": "count", "value": "1" } },
      { "type": "field", "bind": "name", "hint": "Your name" },
      { "type": "text", "text": "Hello, {name}" }
    ]
  }
}
```

| 键 | 含义 |
|---|---|
| `id` | 1–47 个 `[a-z0-9-]`，决定包名（`xyz.whcself.hermit.` + `a` + 22 位 hex）。**改 id 就是另一个应用。** |
| `label` | 启动器上的名字，1–31 字节（manifest 里是 32 字节定宽槽） |
| `versionCode` | 缺省 1，范围 1–2^31-1 |
| `state` | 初始状态；运行时存在 SharedPreferences 里，重启不丢 |
| `screen` | UI 树 |
| `frozen` | `true` = 脱离母体的独立应用，`false`（缺省）= 母体的热补丁 |

### 节点类型

| `type` | 关键字段 |
|---|---|
| `column` / `row` | `gap`、`pad`、`children` |
| `scroll` | `children`（滚动它的单个子树） |
| `text` | `text`（支持 `{key}` 与 `{key:格式}`）、`size`、`bold`、`mono`、`color`、`bind`、`align`、`letterSpacing` |
| `button` | `text`、`action`、`weight`、`minHeight` |
| `field` | `bind`、`hint`、`input`（`text`/`number`/`password`） |
| `check` | `bind`、`text` |
| `list` | `bind`（数组）、`item`（每行模板） |
| `spacer` | `size` |
| `divider` | — |

每个节点都接受 `color`、`bg`、`pad`（或 `padLeft`/`padTop`/`padRight`/
`padBottom`）、`gap`、`size`、`weight`、`minHeight`。`{key}` 在任何字符串里
都会被状态替换，所以一行文字就能跟着状态走，不需要逻辑。

### 数字格式

`{key:格式}` 把状态里的数字格式化后再显示——DSL 没有字符串函数，这是让
毫秒计数变成 `00:05.3` 的唯一办法：

| 写法 | 结果 |
|---|---|
| `{elapsed:ms}` | `mm:ss.d`，超过一小时是 `h:mm:ss.d` |
| `{elapsed:s}` | 整秒 |
| `{elapsed:d}` | 秒 + 一位小数 |

未知格式原样输出，所以打错一个字符退化成一个数字，而不是一片空白。

`weight` 沿**父容器自己的轴**分配：`row` 里分宽度，`column` 里分高度。
`column` 的子节点默认撑满宽度（这是让一行按键铺满屏幕、让读数右对齐的前提），
`row` 的子节点默认按内容宽度。`align` 只对 `text` 生效，取值
`left`/`center`/`right`。

### 动作

```json
{"do":"set","key":"name","value":"..."}
{"do":"append","key":"items","value":...}
{"do":"toggle","key":"done"}
{"do":"clear","key":"items"}
{"do":"concat","key":"expr","value":"7"}
{"do":"back","key":"expr"}
{"do":"eval","key":"expr","into":"result"}
{"do":"toast","text":"saved"}
{"do":"read","key":"battery","from":"battery"}
{"do":"sensor","key":"accel","sensor":"accelerometer"}
{"do":"vibrate","ms":90}
{"do":"fetch","url":"https://…","key":"body"}
{"do":"open","url":"https://…"}
{"do":"share","text":"..."}
{"do":"lua","key":"sum","code":"return tonumber(state.a) + tonumber(state.b)"}
{"do":"uninstall"}
```

`concat` 是给"一个键一个键敲出来"的字符串用的：计算器的数字键、搜索框的
历史。`value` 缺省时用 `text`（也走 `{key}` 插值）。可选 `replaceIf`
列出几个"当前值"，命中时**替换**而不是追加——计算器的种子值 `"0"` 和求值
失败留下的 `"Error"` 都属于这一类，否则按一次 `(` 会得到 `0(`。

`back` 删掉最后一个字符（退格）。`eval` 对状态里的字符串求算术，结果写回
`into`（缺省就是 `key` 本身）。求值器只认 `+ - * / ( )`、小数和一元正负，
也接受 `× ÷ − ＋` 这些全角写法；除零、两个小数点、括号不匹配都以
`"Error"` 落回状态，不抛到渲染线程上。

`action` 也可以是一个字符串，只用内建的几种。未知的 `type` 和未知的 `do`
都**什么都不画**并且不崩溃——spec 是数据，坏节点不能带崩应用。

### Lua（`lua`）

声明式屏幕表达不了的算计交给真正的 Lua 5.4。状态是唯一通道：进去是
`state` 表，出来是返回值。

```json
{"do":"lua","key":"sum","code":"return tonumber(state.a) + tonumber(state.b)"}
{"do":"lua","into":"label","code":"return ('共 %d 条'):format(#state.items)"}
{"do":"lua","code":"return {total = #state.items * 10, label = '合计'}"}
```

* 带 `key`（或 `into`）——返回值写进这个键；`into` 优先。
* 不带 `key`，返回一张表——**逐键写入状态**，一个动作算多个字段。

返回值的类型会被保留：`return 1+1` 存的是数字 `2`，`return '2'` 存的是字符串。
一张表里全是 `1..n` 的正整数键就是 JSON 数组，否则是对象（数字键写成 `"1"`）。
中文按 `\uXXXX` 转义过 JNI，emoji 走代理对。

沙箱与预算是硬约束，不是约定：

| 约束 | 做法 |
|---|---|
| 无文件 / 无网络 / 无进程 | `os`、`io`、`package`、`debug`、`dofile`、`loadfile`、`require`、`collectgarbage` 在 `luaL_openlibs` 之后被摘成 `nil` |
| 不会卡死 UI | 每 10,000 条 VM 指令减一次预算，200 次（约 200 万条）后报错 |
| 不跨动作留状态 | 每次调用 `luaL_newstate` / `lua_close`，一次性解释器 |
| 出错不崩 | 语法错、运行错、超预算都变成状态里的 `"error: …"`，树继续渲染 |

`string` / `math` / `table` / `utf8` / `coroutine` 都在。`load()` 保留
（环境继承，逃不出去）。

库是 `.so` 不是 dex 的一部分（Lua 是 C）：`third_party/lua/` 的源码 +
`app/shell/jni/forge_lua.c`（引擎）+ `forge_lua_jni.c`（JNI 边），由
CMake 的 `forge_lua` target 编成 `libforge_lua.so`，**打进外壳 APK**，所以
每个锻造出的应用都继承它。外壳没有它能照常跑，`lua` 动作会报
`error: this build has no Lua runtime`。

测试在 `tests/test_forge_lua.c`，跑的是同一个 `forge_lua.c`（JNI 边不参与），
`make check` 里有一条。

### 卸载（`uninstall`）

```json
{"type":"button","text":"删除这个应用","action":{"do":"uninstall"}}
```

调起系统自己的"卸载 X"确认框（`Intent.ACTION_DELETE` +
`package:<包名>`）。Android 没有静默自删的公开 API，也不应该有：用户确认
是整个动作的重点。用户取消就什么都没发生。

Web UI 的锻造面板另有一个「删除」，删的是 **store 里的构建产物**
（`DELETE /api/forge?sha256=…`），与设备上安装的应用无关。被 gc root 钉住的
输出会拒绝删除并说明原因。

### 计时（`tick`）

秒表不是"每帧改一次状态"能写出来的：那会把整棵树重建十次每秒，输入框丢焦点、
整屏闪烁。所以 `tick` 是 spec 顶层的一个独立块：

```json
"tick": {"into":"elapsed", "if":"running", "every":100}
```

* `into` —— 计数的状态键，写进去的是**毫秒**（用 `{elapsed:ms}` 显示）。
* `if` —— 真假值键；为假时时钟停下，**停下的那段时间不计入**。
  前台恢复时把离开的时长一次补上（后台期间秒表确实在走）。
* `every` —— 回调间隔，下限 16ms。
* `total` —— 给了就变成**倒计时**：`into` 存剩余量，归零时清 `if` 并置位
  `done`。没有它倒计时就得在 spec 里做算术，而 DSL 没有算术。

只有文字里带 `{into}` 的 `text` 会被重画，树本身不动——这才是秒表能走一整
分钟而不抖的原因。计时用的步长是 `SystemClock.elapsedRealtime()` 的**实测差值**，
不是假设的 `every`：主线程忙的时候 Handler 会迟到，按固定步长加会越走越慢。

### 设备能力

spec 是数据，不能跑代码——但这不等于应用必须是瞎的。下面每个动作都是一扇
**具名**的门，读写都不阻塞主线程，出错时写一个字符串回状态而不是让应用崩：

| 动作 | 说明 |
|---|---|
| `read` | 一次性读一个设备值到 `key`：`from` 取 `battery`（电量百分比）、`charging`、`network`（`wifi`/`cell`/`ethernet`/`none`）、`model`、`device`、`sdk`、`locale`、`time`（毫秒时间戳）、`uptime`、`screenOn`、`rotation`、`brightness`（百分比） |
| `sensor` | 持续订阅一个传感器到 `key`：`accelerometer`、`gyroscope`、`magnetometer`、`light`、`proximity`、`pressure`、`humidity`、`temperature`、`step`、`gravity`、`rotation`。向量传感器是 `"x,y,z"`，其余是单个数字；没有这个传感器时写 `unavailable`。节流到 1Hz——再快也读不出来，只会让主线程永远不空闲 |
| `vibrate` | 振动 `ms` 毫秒（上限 5 秒） |
| `fetch` | GET 一个 URL，body 写进 `key`（超过 2000 字符截断）；失败写 `error: …`，不保留上一次的旧值 |
| `open` | 用系统浏览器打开 URL |
| `share` | 拉起系统分享面板，`text` 是内容 |

设备权限在**外壳**里声明（`INTERNET`、`VIBRATE`、`ACCESS_NETWORK_STATE`）：
都是安装即授予的普通权限，不需要运行时弹窗，所以每个 forged app 都带着也
没有代价。危险权限（相机、定位、通讯录）故意没有——需要它们的应用需要真正的
运行时授权流程，那不是一份 spec 能表达的东西。

`examples/forge/device-panel.json` 是这些动作的完整例子。

## APK 里到底装了什么

外壳 `app/shell/` 是一个正常的 Android 应用：一个 `ForgeActivity`，把
`assets/forge/spec.json` 读出来交给 `ForgeRenderer`，状态写进
SharedPreferences。锻造时替换四个东西：

| 条目 | 处理 |
|---|---|
| `AndroidManifest.xml` | **原位**改写包名、label、versionCode |
| `res/mipmap/ic_launcher.png` | 由 id 派生的确定性图标（哈希定色相） |
| `assets/forge/spec.json` | spec 原文，逐字节 |
| 其余全部条目 | 原样复制 |

### 原位改 manifest 的两个前提

manifest 是**编译后**的 AXML，字符串池里包名和 label 各占一个**定宽槽**
（48 / 32 字节）。所以改包名是一次字节替换，**大小不变、offset 全部不变**，
不需要重算任何偏移表——这也正是后面的成签名路径能复用的原因。

由此有两条硬性约束，`scripts/build_shell.sh` 在构建末尾断言：

1. 占位符必须**不比槽窄**。短了不会报错，只会让每个 forged app 的名字被截断。
   现在是 42 字符包名（`xyz.whcself.hermit.` + 24 个 `0`）和 31 个点。
2. 包名的每一段**必须以字母开头**。`hermit.` 后面直接接 hash 会以数字开头，
   所以那个前缀 `a` 不是装饰。

槽的宽度是 **UTF-16 单元数**，不是字节数。label 是用户文本，所以
`"计算器"` 占 3 个单元（9 个 UTF-8 字节），`"😀"` 占 2 个（代理对）。
`cst_forge_utf16_units()` 是唯一的度量，spec 校验和写入都用它。

另外三条踩过的坑：

* UTF-16 池**要写 NUL 终止符**，平台读 NUL 不读长度前缀；长度前缀也要一起改。
* `units == old_units` 是允许的（终止符覆盖最后一个单元），只有 `>` 才拒绝。
* **UTF-8 池**（`RES_STRING_POOL_FLAGS & 0x100`）里两个长度前缀含义不同：
  第一个是 UTF-16 单元数，第二个是字节数，非 ASCII 时两者不相等。

这里有一个已经踩穿过的坑：`pool_put` 曾经把 UTF-8 字节直接 `memcpy` 进
UTF-16 槽，并把这 9 个字节当成 9 个单元写进长度前缀。结果是
`aapt2 dump badging` 打出 `application-label:'è®¡ç®å¨'`，启动器上也是这串
乱码。ASCII 在两种编码里恰好相同，所以只有中文会暴露它。现在写入走
`utf16_write()`，读取走 `pool_get_c()`（两种池都产出 UTF-8），非法序列
一律拒绝或落成 U+FFFD，绝不悄悄写坏。

### 签名

`src/forge/rsa.c` 自己实现整条链：RSA-2048 密钥生成、PKCS#1 v1.5、自签 X.509、
APK Signature Scheme v2 块。没有 openssl，没有 libcrypto，设备上也能跑。

签名验证：

```sh
apksigner verify --verbose --print-certs app.apk
# Verifies
# Verified using v2 scheme (APK Signature Scheme v2): true
# Signer #1 certificate DN: O=hermit, CN=cst-forge
# Signer #1 key algorithm: RSA, 2048 bits
zipalign -c -p 4 app.apk
```

签名块里的 APK 必须在 **4 字节对齐**位置结束，所以 ZIP writer 在最后一个条目
的局部头 extra 字段里补 `0xd935` 填充，并在 CD 里同步同样的长度——`zipalign`
看到的就是它想要的东西。

## 存储

`~/.hermit/forge/` 是一个内容寻址的存储，用法像 Nix：

```
blobs/<sha256>          不可变的输入与中间结果
drv/<sha256>.json       推导记录：输入 + recipe + 结果
out/<sha256>/app.apk    一个成品，旁边有 spec.json 和 meta.json
gc_roots/<name>         钉住某个 out/ 的引用
slots/slot_a|b          自更新载荷槽
state.json              哪个槽是活的、崩溃计数、上次错误
keys/                   签名密钥
```

`out/<sha256>` 里的 `<sha256>` 是**推导地址**（外壳 + spec + 包名 + 签名公钥），
不是 APK 文件的哈希——它必须在归档存在之前就能算出来，这样"已经构建过"这一问
才能不碰签名器就回答。

所有写入都是**同目录 temp + fsync + rename**：一个正在启动的 forged app 永远
不会读到半个槽。

### A/B 槽与回滚

`slots/` 有两个槽，`state.json` 说哪个是活的。提交写**不活跃**的那个，再原子
切换指针——这就是自更新不会 bricks 的原因。`cst_forge_slot_rollback()` 把指针
翻回去并记下原因（崩溃看门狗的整个动作）。

## HTTP / Web UI

```sh
GET  /api/forge                          # {shell, ready, root, apps:[{sha256,id,label,versionCode,bytes}]}
POST /api/forge                          # body = spec 本身，回 {ok,apk,package,label,...,cached}
GET  /api/forge/apk?sha256=<64 hex>      # APK 字节（application/vnd.android.package-archive）
GET  /api/forge/apk?sha256=<...>&install=1   # adb install，回 {ok}
```

对应的模型可见工具是 `forge_app`，参数 `spec`（工作区相对路径；省略则列出
存储里已有的应用）。它的输出是给人看的两行，不是 JSON——模型下一步要做的是
"装上去试试"，而不是解析字段：

```
built 计算器 (v3, 180586 bytes)
package xyz.whcself.hermit.a177b61e7913aceaedc9d93 · sha256 690ffd47… · apk /tmp/frc/out/690ffd47…/app.apk
install: adb install -r <apk>   (or POST /api/forge/apk?sha256=…&install=1)
```

错误分支各自给可操作的一句话：没有外壳模板 → 说 `scripts/build_shell.sh`；
spec 读不到 → 说路径；spec 被拒 → 原样转述校验器的话。

`sha256` 必须先通过 64 位小写十六进制校验才会被拼进路径，所以请求到不了
`out/` 以外。`install=1`/`auto`/`default` 表示"唯一连着的那台设备"——浏览器
不知道 serial 长什么样；给具体 serial 就用它。

Web UI 的右侧面板多一栏「应用锻造」：列出已经锻造过的应用、一键安装、
「锻造一个应用…」打开 spec 编辑器（草稿存在 localStorage）。服务器找不到外壳
模板时这一栏隐藏，而不是给一个按不动的按钮。

## 测试与验证

```sh
make tests/test_forge && ./tests/test_forge
```

覆盖：SHA-256/CRC/Adler 已知向量、流式与一次性一致、ZIP 往返逐字节一致、
包名合法性（每段字母开头）、spec 校验（非法 id / 超长 label / 非 JSON）、
RSA e=65537 与 `(m^e)^d == m`、同种子同密钥、存储内容寻址、A/B 槽两次提交
交替 + 回滚读到上一个好载荷、整条构建（APK 能解析、包名/label/versionCode 都
改到了、spec 资源逐字节相同、图标在 manifest 指的位置、二次构建走缓存）、
两个 id → 两个包名。

没有外壳模板时端到端那一段打印一行提示并跳过，而不是失败——CI 里不装
Android SDK 也能跑。

真机验证（联想 TB711FU，Android 17 / SDK 37）：

```sh
SH=$(./hermit --forge --forge-spec /tmp/demo.json --forge-json | sed 's/.*"apk":"//;s/".*//')
adb install -r "$SH"
adb shell am start -n xyz.whcself.hermit.aefe899c74558f20b08bbc1/xyz.whcself.hermit.shell.ForgeActivity
adb shell uiautomator dump /sdcard/ui.xml && adb shell cat /sdcard/ui.xml | grep text=
```

`Counter` / `Tapped 0 times` / `+1` / `Reset` 都在树上；点 `+1` 之后
`Tapped 1 times`，状态跨重启保留。

同一台设备上 1.2.0 的复核（全屏 + 内置技能 + `forge_app` 工具）：

```sh
# 全屏：两个 activity 都藏起系统栏，窗口帧是整块屏幕
adb shell dumpsys window | grep -E 'InsetsSource.*(statusBars|navigationBars)'
#   InsetsSource ... type=statusBars   ... visible=false
#   InsetsSource ... type=navigationBars ... visible=false

# 计算器 spec 锻造成 apk 并装上去，按 dump 出来的按钮中心点击
adb shell uiautomator dump /sdcard/x.xml && adb shell cat /sdcard/x.xml | grep TextView
#   9×9= → 81        (2+3)×4= → 20        1÷0= → Error        100 → 100
```

四个算术用例都过；`replaceIf` 的种子替换（`"0"` / `"Error"`）也确认了——按
`7` 得到 `7` 而不是 `07`。

## 已知边界

- **DSL 不是通用 UI 框架**：没有自定义绘制、没有动画、没有后台任务。
  要这些就得写真正的代码，那就不是"即时锻造"了。
- **设备能力是白名单**：`read`/`sensor`/`fetch`/`vibrate`/`open`/`share`
  是全部的门。危险权限（相机、定位、通讯录、短信）需要运行时授权弹窗，
  那不是一份 spec 能表达的东西，所以故意没有——想要这些的应用，应该写
  真正的代码而不是锻造。
- **`fetch` 只会 GET**：没有 header、没有 body、没有 POST，spec 无法签名或
  授权任何东西。
- **外壳模板必须外部构建**：`scripts/build_shell.sh` 需要 aapt2/d8/javac。
  引擎自己不编译 Java，也不打包 dex。Android 版把这个模板打进
  `assets/forge/forge-shell.apk`（见上文「手机上的一条龙」）。
- **一个存储一把密钥，没有密钥轮换**：换密钥等于换开发者身份，已装的应用会
  拒绝升级。这是 Android 的规则，不是我们的。
- **v1 签名没有**：只有 v2。`minSdk` 低于 24 的设备装不上，外壳是 API 24。
- **图标是生成的不是设计的**：哈希定色相，形状固定。想要自己的图标就把
  `cst_forge_icon_png` 换成读 PNG 的路径。
- **`assets/forge/spec.json` 是明文**：拆开 APK 就能看到、可以改。它不是
  安全边界，改动只会让应用画得不一样（重签名必须换密钥，装不上去）。
