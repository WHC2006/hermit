# Hermit

A local coding agent in C11. One static binary, no runtime dependencies; TUI,
browser UI, desktop window and Android app share the same engine. It can also
turn a JSON UI spec into a signed, installable APK.

## Usage

```bash
hermit                        # TUI (asks for provider and key on first run)
hermit --web                  # browser UI on 127.0.0.1:8787
hermit --app                  # native window (needs WebKitGTK / WebView2)
hermit --headless -p 'fix the build'   # one prompt, output to stdout
hermit -M math                # derivation mode: steps to derivation.md, checked by calc
```

Useful flags:

| Flag | Meaning |
|---|---|
| `-P, --provider` | `minimax` (default), `deepseek`, `kimi`, `kimi-code`, `openai`, `gemini`, `teamorouter`, `tokenhub` |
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
- **28 built-in tools**, declared in one static table with a permission class
  each (`READ`/`WRITE`/`SHELL`/`NET`/`ASK`/`META`) that drives confirmation,
  `/undo` snapshots and concurrency. Sub-agents, jobs, skills and MCP tools are
  registered at run time.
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
Kimi, OpenAI, Gemini, TeamoRouter and Tencent TokenHub; extra providers and
model metadata go in `<config>/models.json`.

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
third_party/lua/    Lua 5.4.7, used only by forged apps
vendor/             cJSON, Monocypher, sashidown, tre-regex
```

## Docs

[docs/design.md](docs/design.md) explains the trade-offs;
[docs/webui.md](docs/webui.md) is the front-end contract; platform details in
[docs/compat.md](docs/compat.md), [docs/android.md](docs/android.md) and
[docs/README-windows.md](docs/README-windows.md); known gaps are tracked in
[docs/review-2026-11.md](docs/review-2026-11.md).

## License

Mozilla Public License 2.0, see [LICENSE](LICENSE). Vendored components keep
their own licenses (`vendor/`, `third_party/lua`).
