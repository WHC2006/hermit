# Hermit

Hermit is a coding agent written in C11 and shipped as one static binary: model
transport, tools, sessions, sandbox, web server and APK builder all live in the
same process — no daemon, no Node/Python/JVM. The same engine drives four front
ends (TUI, browser UI over HTTP/SSE, native desktop window, Android app), and
what it does is constrained rather than promised: shell calls and file writes run
under Landlock/seccomp, Seatbelt or a low-integrity token; edits are checked by
the language server that owns the file before the tool returns; sessions survive
a refresh; and the math kernel answers only what it can verify. It can also
compile a declarative JSON screen spec into a signed, installable APK.

## Install

Releases: <https://github.com/WHC2006/hermit/releases> — seven packages, each
with a `.sha256` sidecar.

| Target | One command | Installs to |
|---|---|---|
| Linux x86_64 / x86 / aarch64 | `curl -fsSL https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/install_linux.sh \| bash` | `~/.local/bin/hermit` |
| Linux or macOS, from source | `curl -fsSL https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/bootstrap_linux.sh \| bash -s -- --source` | `~/.local/bin/hermit` |
| Windows (PowerShell 5.1+) | `irm https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/install_windows.ps1 \| iex` | `%LOCALAPPDATA%\Programs\hermit\hermit.exe` |
| Termux | `curl -fsSL https://raw.githubusercontent.com/WHC2006/hermit/main/scripts/bootstrap_termux.sh \| bash` | `$PREFIX/bin/hermit` |
| AppImage | download `Hermit-<ver>-x86_64.AppImage`, `chmod +x`, run it | one file, any directory |
| Android | download `hermit-<ver>-arm64-v8a.apk`, open it (or `adb install`) | launcher icon |

`install_linux.sh` takes the prebuilt static musl tarball for the host and
verifies its checksum — no compiler, no git, no checkout. `--prefix DIR`,
`--version VER`, `HERMIT_PREFIX` and `HERMIT_VERSION` override the defaults;
`HERMIT_GITEA=https://your.mirror` downloads from a Gitea/Forgejo mirror.

Installed layout (Linux/Windows): the `hermit` binary plus a `hermit-update`
helper next to it, which reruns the installer for that prefix. Configuration
and provider keys live in `~/.config/hermit/` (`%APPDATA%\hermit` on Windows);
sessions live in `<workspace>/.agent/sessions/`. Linux installs also carry
`share/doc/hermit/{LICENSE,README.md,VERSION}` and
`share/hermit/hermit-icons.ttf`.

The binary reports a newer release when one is published: the version chip and
`GET /api/update` ask GitHub's `releases/latest`. Nothing is downloaded or
replaced by that check.

## Usage

```bash
hermit                        # TUI (asks for provider and key on first run)
hermit --web                  # browser UI on 127.0.0.1:8787
hermit --app                  # native window (needs WebKitGTK / WebView2)
hermit --headless -p 'fix the build'   # one prompt, output to stdout
hermit -M math                # derivation mode: steps to derivation.md, checked by calc
```

The TUI interface language follows the OS locale by default. Switch it live with
`/lang` (`auto`, `zh`, `en`), persist it in `settings.json` (`"lang"`), or set
`HERMIT_LANG` (`auto`, `zh`, `en`). Model prompts and tool outputs stay unchanged.

`/mode` (or `-M`) switches the whole system prompt shape. Prefer a new session when
the work shape changes; flipping coding/general/math mid-task scrambles tools and
principles for the next turn.

Useful flags:

| Flag | Meaning |
|---|---|
| `-P, --provider` | `minimax` (default), `deepseek`, `kimi`, `kimi-code`, `openai`, `anthropic`, `gemini` (native), `gemini-openai`, `teamorouter`, `tokenhub`, `workbuddy` |
| `-m, --model` | model name for the provider |
| `-A, --approval` | `ask`, `auto` (default), `yolo` |
| `-w, --workspace` | project directory (default: current) |
| `-c` / `-N` / `-R ID` | continue last session / new / resume by id |
| `-r, --protocol` | `native-eos`, `native-inc`, `ctl`, `ctl-heredoc`, `xml` |
| `--web-port`, `--web-host`, `--web-token` | web server bind and auth |

Config and keys live in `~/.config/hermit/`. Release archives unpack to a single
`hermit` binary plus `LICENSE`.

Forging an app from a spec:

```bash
scripts/build_shell.sh                 # shell template, once
hermit --forge --forge-shell dist/forge-shell-arm64-v8a.apk \
       --forge-spec examples/forge/lua-demo.json --forge-install
hermit --forge-list
```

## Extension packages (`.hmpk`)

Hermit 1.5.0 adds `.hmpk` extension packages: one ZIP carrying a `hmpk.json`
manifest plus tools, skills, lifecycle hooks, prompt sections, modes, commands
and settings backed by an embedded sandboxed Lua 5.4 runtime (or another
registered script engine adapter). The same core package manager serves the
CLI, TUI, WebUI and Android app; opening a `.hmpk` on Android or uploading it
in the WebUI validates it and shows a permission/conflict preview before
anything is installed.

```bash
hermit package build examples/packages/hello -o hello.hmpk
hermit package inspect hello.hmpk
hermit package install hello.hmpk --yes --sha256 <hex>
hermit package modes
hermit package run hello world
```

The complete format specification — archive layout, manifest schema,
permission scopes, contribution contracts, Lua host API, install lifecycle and
CLI/TUI/WebUI/Android entry points — is in
[docs/hmpk.md](docs/hmpk.md), with a machine-readable JSON Schema in
[docs/hmpk.schema.json](docs/hmpk.schema.json). A minimal reference package is
in [examples/packages/hello/](examples/packages/hello/).

## Build

```bash
make -j$(nproc)      # hermit + libcstcore.a
make check           # 58 test binaries + 311 math cases
make asan            # ASan + UBSan rebuild, then check
make install-user    # install into ~/.local
```

CMake works too: `cmake -B build && cmake --build build && ctest --test-dir build`.

Cross builds: `scripts/package_linux.sh x86_64|x86|aarch64`,
`scripts/ci_windows_cross.sh`, `scripts/build_appimage.sh`,
`scripts/build_apk.sh [--install]`, `scripts/build_android.sh`.

## What it is

- **One process, one binary.** Model transport, tools, sessions, permissions,
  sandbox, web server and APK builder are all in `hermit`; no daemon, no plugin
  host, no Node/Python/JVM.
- **Sandboxed execution.** `run_shell` and file writes are constrained by
  Landlock or seccomp (Linux), Seatbelt (macOS), a low-integrity token
  (Windows). If the capability probe fails, the status bar says `auto · rules`
  instead of pretending.
- **29 built-in tools**, declared in one static table with a permission class
  each (`READ`/`WRITE`/`SHELL`/`NET`/`ASK`/`META`) that drives confirmation,
  `/undo` snapshots and concurrency. Sub-agents, jobs, skills and MCP tools are
  registered at run time.
- **Edits check themselves.** After `write_file`/`edit_file`, the language server
  that owns the file (clangd, gopls, pylsp, rust-analyzer, …) is asked once and
  its diagnostics are appended to the tool result, so a typo is seen without a
  separate build round. The `lsp` tool exposes the same server for `hover`,
  `definition` and `symbols`; no server installed means one plain line, not a
  hang (`HERMIT_LSP=0` switches it off).
- **Sessions that survive.** Snapshot + event stream (`cst-webui/1`) so a
  refresh or reconnect resumes where it was; compaction keeps a structured
  summary and full tool output stays readable through `evidence_read`.
- **Math that refuses.** Exact rationals, symbolic differentiation, equation
  solving and definite integrals, verified by differentiating or substituting
  back; undecidable input returns "not supported".
- **Four front ends**, same engine: TUI, `--web` (HTTP/SSE), `--app` window,
  Android app (JNI bridge, no ports, no child processes).
- **Forge.** A JSON screen tree plus a prebuilt shell becomes an APK: package
  name, icon, v2 signature, embedded Lua 5.4.7 (state in, state out, no `os`,
  `io`, `package`, `debug`, `require`).
- **Multi-machine collaboration.** Realm/parliament syncs context across hosts
  with password-derived keys and revision ordering.

Provider presets cover the OpenAI-compatible endpoints of MiniMax, DeepSeek,
Kimi, OpenAI, Gemini, TeamoRouter, Tencent TokenHub and WorkBuddy's exported
API (`workbuddy`, `https://www.workbuddy.cn/v2`). For `workbuddy`, the key is
a personal API key (`ck_<id>.<secret>`) read from `WORKBUDDY_KEY` — including
`export WORKBUDDY_KEY=...` in `~/.bashrc` when Hermit runs outside an
interactive shell — or saved via `/key`. Its model list is probed live from
`{origin}/v3/config` (cached in `<config>/models-cache/workbuddy.json`) and
falls back to the 26 built-in models in `providers.toml` when probing fails.
Built-in data lives in
`src/providers.toml` (embedded); override or add providers in
`<config>/providers.toml`. Legacy `<config>/models.json` is still read at
lower precedence.

## Layout

```
src/                engine (agent loop, llm, tools/, sandbox, session, realm)
include/            public headers; cst_agent.h is the main contract
web/                built-in web front end (no build step)
app/shell/          forge shell: renderer and Lua JNI bridge
app/android/        Android activity and JNI bridge
tests/              58 test binaries; math_eval/ has 311 cases
fixtures/           end-to-end tasks with an independent check.sh
scripts/            bootstrap, packaging, CI, e2e, benchmarks
docs/               contracts and platform notes
examples/forge/     ready-to-forge specs
third_party/lua/    Lua 5.4.7, embedded for .hmpk packages and forged apps
vendor/             cJSON, Monocypher, sashidown, tre-regex
```

## Docs

[docs/design.md](docs/design.md) explains the trade-offs;
[docs/webui.md](docs/webui.md) is the front-end contract;
[docs/hmpk.md](docs/hmpk.md) is the `.hmpk` package format specification
(schema: [docs/hmpk.schema.json](docs/hmpk.schema.json)); platform details in
[docs/compat.md](docs/compat.md), [docs/android.md](docs/android.md) and
[docs/README-windows.md](docs/README-windows.md); known gaps are tracked in
[docs/review-2026-11.md](docs/review-2026-11.md).

## License

Mozilla Public License 2.0, see [LICENSE](LICENSE). Vendored components keep
their own licenses (`vendor/`, `third_party/lua`).
