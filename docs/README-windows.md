# Hermit on Windows

原生 Windows 版：一个静态链接的 `hermit.exe`（UCRT，内嵌 UTF-8 清单）加一个
`lazybox.exe`（MIT 的多调用 shell）作为 shell，不需要管理员权限。唯一的额外 DLL 是
`WebView2Loader.dll`（165 KiB），只有 `hermit --app` 开窗口时用它。

## 应用窗口

双击开始菜单里的 **Hermit**，或者 `hermit --app`，就是一个自己的窗口：不经过浏览器，
任务栏里是 Hermit 这个应用，关掉窗口进程就退出。

```bat
hermit --app
hermit --app --workspace C:\code\my-project
hermit --app -p "看看这个仓库的结构"
```

窗口用的是系统的 WebView2（Edge 引擎，Windows 10 1903+ 自带）。没装 Evergreen
Runtime 的机器会得到一条提示并建议用 `hermit --web`，而不是一个空白窗口。窗口自己的
数据（登录态、localStorage）放在 `%LOCALAPPDATA%\hermit\webview2`，卸载时一并删掉。

终端界面仍然是 `hermit`，浏览器界面仍然是 `hermit --web`，三个入口共用同一个引擎和
同一份前端。

## 安装

### 安装包

从 [Release](https://github.com/WHC2006/hermit/releases) 下载
`hermit-VERSION-windows-x86_64-setup.exe` 运行即可：按当前用户安装到
`%LOCALAPPDATA%\Programs\hermit`（不需要管理员），把这个目录加进**用户** PATH，
开始菜单里放一个 **Hermit**（在用户目录启动 `hermit --app`，即上面的应用窗口）。
系统低于 Windows 10 1903 时安装包会直接拒绝。

卸载：设置 → 应用 → Hermit，或运行安装目录里的 `uninstall.exe`；会去掉 PATH 里的这一项。
API key 和设置在 `%APPDATA%\hermit`（无此目录时回退到旧的 `%APPDATA%\cst-agent`），卸载时保留。
安装包装的文件和 zip 一样，所以之后也能用 `hermit-update` 升级，或者重新运行新版安装包覆盖。
从旧版安装升级时，安装脚本会删掉遗留的 `cst-agent.exe` 与 `cst-agent-update.cmd`。

### PowerShell 脚本

在 PowerShell 里（Windows PowerShell 5.1 或 PowerShell 7 都行）：

```powershell
irm https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/install_windows.ps1 | iex
```

脚本从 GitHub Release 下载 `hermit-VERSION-windows-x86_64.zip`，校验 `.sha256`，
装到 `%LOCALAPPDATA%\Programs\hermit`，并把这个目录加进**用户** PATH。装完新开一个终端：

```bat
cd C:\code\my-project
hermit
```

首次启动会让你选 provider 并输入 API key（遮罩输入，按 provider 保存）。

以后升级：

```bat
hermit-update                 :: 最新版
hermit-update -Version 1.2.8  :: 指定版本
```

正在运行的 `hermit.exe` 不会挡住升级：旧文件会先改名为 `.old`，下次升级时删掉。

安装脚本的参数（下载后用 `powershell -ExecutionPolicy Bypass -File install_windows.ps1 ...` 运行）：

| 参数 | 环境变量 | 作用 |
|---|---|---|
| `-Version 1.2.8` | `HERMIT_VERSION` / `CST_VERSION` | 指定版本，默认最新 |
| `-Prefix D:\tools\hermit` | `HERMIT_PREFIX` / `CST_PREFIX` | 安装目录 |
| `-Zip FILE` | | 用本地 zip，不联网 |
| `-NoPath` | | 不改用户 PATH |
| | `HERMIT_REPO` / `CST_REPO` | 换仓库 `owner/name`（默认 `WHC2006/hermit`） |
| | `HERMIT_GITEA` / `CST_GITEA` | 改从 Gitea/Forgejo 镜像下载 |

不想用脚本的话，把 zip 解压到任意目录直接运行 `hermit.exe` 也可以。

## 系统要求

- Windows 10 1903（build 18362）及以上、Windows 11、Windows Server 2022 / 2025。
  更老的系统不认清单里的 `activeCodePage=UTF-8`，安装脚本会直接拒绝。
- `--app` 的窗口需要 WebView2 Runtime：Windows 11 和近年的 Windows 10 自带，否则装一次
  [Evergreen Runtime](https://developer.microsoft.com/microsoft-edge/webview2/)。TUI 和
  `--web` 不需要它。
- x86_64。Windows 10 1903 起系统自带 UCRT，无需另装运行库。
- 终端：Windows Terminal 或传统控制台（conhost）都行。

## 发行包内容

```
windows-x86_64/
  hermit.exe             # 静态链接：curl（Schannel）、ncurses 6.6、winpthreads
  WebView2Loader.dll     # 只有 --app 用；运行时的 WebView2 由系统提供
  LICENSE.WebView2.txt
  lazybox.exe            # MIT 多调用 shell，run_shell 用它的 sh
  LICENSE.lazybox
  README.md              # 本文件
  VERSION
  hermit-update.cmd      # 调用旁边的 install_windows.ps1 升级本目录
  install_windows.ps1
```

## 文件位置

| 内容 | 位置 |
|---|---|
| API key（每个 provider 一个） | `%APPDATA%\hermit\credentials`，只有当前用户可读，并带“禁止向上读”标签（沙箱内读不到） |
| 上次的 provider、模型、推理强度、确认模式 | `%APPDATA%\hermit\settings.json` |
| 沙箱打过标签的目录 | `%APPDATA%\hermit\sandbox-labels` |
| 会话、撤销快照、导出 | `<工作区>\.agent\` |

设置了绝对路径的 `XDG_CONFIG_HOME` 时用 `%XDG_CONFIG_HOME%\hermit`。
旧版留在 `%APPDATA%\cst-agent` 的密钥和设置，在 `hermit` 目录尚不存在时会被继续读取。

## 编码：全部 UTF-8

- exe 内嵌 `activeCodePage=UTF-8` 清单：进程的 ANSI 代码页就是 65001，命令行参数、
  环境变量、文件名都以 UTF-8 进出；内部所有路径在系统调用边界转成 UTF-16（`*W` API）。
- 控制台输入输出代码页在启动时设为 65001，退出时恢复。
- 文件按字节读写，不做换行转换。`read_file` 给模型看的是去掉 `\r` 的文本；`edit_file`、
  `apply_patch`、`write_file` 会保持原文件的 CRLF 换行和 UTF-8 BOM。
- 子进程输出：先按 UTF-8 解码；不是合法 UTF-8 时依次尝试控制台代码页、系统 OEM / ANSI
  代码页（比如中文系统的 936），转成 UTF-8 再交给模型。
- 中文用户名、中文工作区路径（`C:\Users\测试\项目`）都已在中英文系统上测过。

## 终端界面（TUI）

用的是打过补丁的 ncurses 6.6 Windows 控制台驱动（补丁在
`scripts/patches/ncurses-6.6-win32-console.patch`）：

- 中文按两列宽显示，光标位置正确；粘贴多行不会直接发送。
- 鼠标：点击、拖选复制（写入 Windows 剪贴板）、滚轮滚动；`/mouse` 关闭。
- `/copy` 和拖选复制走 Win32 剪贴板 API，不依赖终端的 OSC 52。
- 控制台是点阵字体时（显示不了中文，会变成 `?`），启动时自动换成同字号的 Consolas
  （中文系统换成新宋体），退出时换回去。
- 传统控制台不做字形回退：当前字体缺 logo 用的方块字符时（比如中文系统默认的新宋体），
  首页改用文字 logo。

## Shell 沙箱：Low 完整性级别

`auto` 确认模式下，`run_shell` 在 Low 完整性级别的受限令牌里运行（界面显示 `auto · lowil`）：

- 子进程的令牌去掉了管理员组和特权，完整性级别为 Low（S-1-16-4096），放进 Job Object，
  超时或按 Esc 时整个进程树一起结束。
- Low 进程只能写标为 Low 的位置。第一次在某个工作区跑沙箱命令时，Hermit 给工作区
  加上可继承的 Low 标签（`S:(ML;OICI;NW;;;LW)`），并在输出里提示一次；
  记录写进 `sandbox-labels`。沙箱的临时目录是 `%TEMP%\hermit-sandbox`（同样标为 Low），
  子进程的 `TEMP` / `TMP` 指向这里。
- 不会给盘符根目录、用户目录本身、`%APPDATA%`、`%LOCALAPPDATA%`、`%TEMP%` 本身，
  以及 Windows、Program Files、ProgramData 下面的目录打标签：在这些地方启动时，命令不会运行，
  界面会问是否在沙箱外重跑。请在项目目录里启动。
- `/sandbox` 列出打过标签的目录；`/sandbox reset-labels` 恢复它们原来的标签。
- 沙箱里可以读、执行用户能访问的文件（凭据文件除外），**不限制联网**：`curl`、`git pull`、
  `npm install` 等联网命令在 `auto` 模式下也直接在沙箱里运行。
- 命令像是被拦了（`Access is denied`、`拒绝访问`、`Permission denied` 等）时，会问
  “Rerun outside the sandbox?”：`y` 在沙箱外重跑一次，`p` 保存命令前缀规则并重跑，`n` 保留结果。
- MSYS2 / Cygwin 的程序（包括 Git for Windows 自带的 `usr\bin` 工具）在 Low 级别下无法初始化
  （`0xc0000142`），同样会触发上面的重跑询问。Git for Windows 的 `git.exe` 本身不受影响。
- `CST_SANDBOX=off` 关闭沙箱（`auto` 退回只读白名单规则）；`CST_SANDBOX=lowil` 只用 Low IL。

它防的是误操作写坏工作区以外的文件，不是对抗恶意程序的安全边界。

## 从源码构建

两种方式产物一样：`dist/windows-x86_64/` 和 `dist/hermit-VERSION-windows-x86_64.zip`；
装了 `makensis`（NSIS）时还有安装包 `dist/hermit-VERSION-windows-x86_64-setup.exe`
（脚本在 `scripts/windows/hermit.nsi`）。
第三方依赖（curl、ncurses）都按固定版本从源码编译、静态链接，shell 的 lazybox（MIT）
同理由 `scripts/build_third_party_mingw.sh lazybox` 从源码构建。它按 lazybox 的 **full
profile** 编译（446 个注册名，和上游 `make check` 跑的是同一个预设），所以 Windows 侧
的 `run_shell` 不是裁剪过的子集：除了 `sh` 语法，文本（`cat head tail wc sort uniq cut
tr sed awk diff`）、查找（`grep find xargs which`）、文件（`cp mv rm ln stat readlink
mktemp`）、归档（`tar gzip gunzip zcat cpio`）、哈希（`sha256sum md5sum`）、进程（`ps
kill pgrep pkill timeout nohup`）、环境（`env id whoami uname date hostname`）、磁盘
（`dd df du blkid`）和网络（`wget nc ping`）都在（`awk` 是实用子集：没有数组和自定义
函数；`gzip`/`tar -z` 用自带的 DEFLATE，可与 GNU gzip 互相读写）。WebView2 SDK
（只用到头文件和 `WebView2Loader.dll`）由 `scripts/get_webview2.sh` 从 NuGet 取，
`bootstrap_windows.sh` 会自动调用。

### 在 Linux 上交叉编译

```bash
git clone https://github.com/WHC2006/hermit.git
cd Hermit
scripts/bootstrap_windows.sh
```

NixOS / 有 Nix 时自动进 `shell-win.nix`（`pkgsCross.ucrt64`，带 NSIS）；否则需要 UCRT 版的
mingw-w64 gcc（带 winpthreads）、cmake、ninja、git、perl。工具前缀由 `MINGW_HOST` 指定，默认
`x86_64-w64-mingw32`；Debian trixie 起的 `gcc-mingw-w64-ucrt64` 是 `x86_64-w64-mingw32ucrt`：

```bash
sudo apt install gcc-mingw-w64-ucrt64 binutils-mingw-w64-ucrt64 nsis cmake ninja-build perl
MINGW_HOST=x86_64-w64-mingw32ucrt scripts/bootstrap_windows.sh
```

`CST_WIN_CFLAGS` 给 `hermit.exe` 追加编译选项（CI 用 `-Wall -Wextra -Werror`）。

### 在 Windows 上用 MSYS2 原生编译

装好 [MSYS2](https://www.msys2.org/) 后，打开 **MSYS2 UCRT64** 终端（不是 MINGW64：
MINGW64 链接 msvcrt，UTF-8 清单不起作用）：

```bash
pacman -S --needed git
git clone https://github.com/WHC2006/hermit.git
cd Hermit
scripts/bootstrap_msys2.sh
```

脚本会用 pacman 装 UCRT64 的 gcc / cmake / ninja，编译依赖和 `hermit.exe`，跑 ctest
（`CST_SKIP_TESTS=1` 跳过），再打包。

### 测试

`scripts/win_test.sh` 在本机 QEMU 里的 Windows Server 虚拟机（英文 / 中文系统，管理员 /
普通用户 / 中文用户名）上交叉编译后跑全部测试；虚拟机的创建和控制见 `scripts/winvm/`。

### 发布

CI：推 `main` 或 `v*` tag 且 `windows` 任务成功后，自动把 zip、安装包和各自的 `.sha256` 发到
GitHub Release `vVERSION`（版本来自 `include/cst_version.h`；同名资源替换）。仓库 Secrets
可设 `RELEASE_TOKEN`（`write:repository`），没有则用 Actions 自带 token。

本地：

```bash
scripts/bootstrap_windows.sh
GITEA_TOKEN=... scripts/release.sh dist/hermit-*-windows-x86_64.zip dist/hermit-*-windows-x86_64-setup.exe
```

创建（或复用）`vVERSION` Release，上传给出的文件和旁边的 `.sha256`。token 只从环境变量读取，经 stdin
交给 curl，不会出现在命令行参数、磁盘或输出里。发版前先 bump `cst_version.h`；推
`vX.Y.Z` tag 时必须与头文件一致。

## 已知限制

- 英文等非中文系统的传统控制台默认用 Consolas，它没有中文字形，中文会显示成方框（列宽仍然正确）。
  用 Windows Terminal，或在控制台“属性 → 字体”里选新宋体等中文字体即可。
- 传统控制台里输入表情符号（BMP 以外的字符）可能显示不对；中文输入没问题。
- 通过 SSH / ConPTY 远程运行时，鼠标事件不会转发过来，键盘操作不受影响。
- 很大的工作区第一次打标签要等一会儿（标签要继承到每个文件）。
- 只有 x86_64 发行包。
