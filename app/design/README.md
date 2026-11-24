# app/ — 设计参考（非交付物）

前端本体在 `web/`（`hermit --web` 直接提供）。这里只放**设计来源**与**验收截图**，
用于对照 miuix 的原始外观，不参与构建。

## 为什么不是 miuix 本身

`compose-miuix-ui/miuix` 是 **Compose Multiplatform（Kotlin）** UI 库，不是 App 模板：

- 全仓 `grep -ri "qml|qwidget"` 只有 2 处注释命中，**没有任何 Qt 互操作**；
- 全仓 `find -name '*.h' -o -name '*.so'` 为空，**没有任何原生导出**；
- 它的 UI 基座是 `androidx.compose.foundation.*`。

所以我们复用的是它的**设计令牌**（颜色、字号、圆角、曲率），落成一份 CSS：
`web/miuix-tokens.css`。值逐字节抄自源码，不是肉眼调色。

| 令牌 | 来源 |
|---|---|
| 颜色（浅/暗各 54 个） | `miuix-ui/src/commonMain/kotlin/top/yukonga/miuix/kmp/theme/Colors.kt` 的 `lightColorScheme()` / `darkColorScheme()` |
| 字号（Main 17 / Body2 14 / Footnote2 11 / Title1 32 …） | `theme/TextStyles.kt` |
| 圆角 16px | `CardDefaults.CornerRadius` / `ButtonDefaults.CornerRadius` / `TextFieldDefaults.CornerRadius` |
| 曲率 `superellipse(1.5)` | `miuix-squircle`，用 CSS `corner-shape` 复现（Chromium 157 已支持） |
| 许可证 | Apache-2.0 |

## 截图

| 文件 | 断点 | 主题 |
|---|---|---|
| `screenshot-desktop-dark.png` | 1440×900 | 暗 |
| `screenshot-desktop-light.png` | 1440×900 | 浅 |
| `screenshot-tablet.png` | 768×900 | 暗 |
| `screenshot-phone.png` | 390×900 | 暗 |
| `preview-dark.png` / `preview-light.png` | 组件速览（卡片/按钮/输入框） | 暗 / 浅 |

截图来自真实引擎：`CST_REPLAY_SSE=tests/fixtures/sse/deepseek-native-eos
hermit --web --workspace /tmp/ws`，跑完一轮带工具调用的对话后用
`chromium --headless --screenshot` 抓取。

## 像素校验

| 检查 | 结果 |
|---|---|
| 暗色背景 | `(36,36,36)` = `#242424` ✅ |
| 暗色强调 | `(39,122,247)` = `#277af7` ✅ |
| 浅色背景 | `(255,255,255)` ✅ |
| 浅色强调 | `(52,130,255)` = `#3482ff` ✅ |
| 曲率生效 | 对角首个不透明像素：圆弧 `d=5` → `superellipse(1.5)` `d=3` → `superellipse(2)` `d=2` ✅ |
| 无横向溢出 | 390px 下 `scrollWidth == clientWidth` ✅ |
