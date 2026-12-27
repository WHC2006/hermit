# Hermit Package (`.hmpk`) Format — Specification v1

This document is the normative specification of the Hermit Package format
introduced in Hermit **1.5.0**. A machine-readable JSON Schema for the manifest
is provided in [`hmpk.schema.json`](hmpk.schema.json).

`.hmpk` is a single ZIP archive that can carry tools, skills, lifecycle hooks,
system-prompt sections, modes, slash/CLI commands and settings declarations.
The archive is validated and installed by the core package manager
(`include/cst_pkg.h`, `src/packages.c`) and consumed by the desktop CLI, TUI,
WebUI and Android app through one shared implementation.

Normative keywords **MUST**, **MUST NOT**, **SHOULD** and **MAY** are used as
in RFC 2119.

---

## 1. Versioning

| Identifier | Value | Meaning |
|---|---|---|
| Archive format | `hermit-package/1` | `hmpk.json` `format` field |
| Manifest API | `hermit_api: 1` | declarative contributions / metadata |
| Script runtime API | `runtime.api_version: 1` | host API exposed to scripts |
| Minimum Hermit | `1.5.0` | first release with `.hmpk` support |

A future incompatible archive format MUST use a different `format` string and
is rejected by 1.5.x with an `unsupported format` error. Unknown *optional*
manifest fields are ignored (forward-compatible); unknown values of `format`,
`hermit_api` or `runtime.api_version` are rejected.

---

## 2. Archive layout

```
example.hmpk (ZIP, store or deflate)
├── hmpk.json                     # REQUIRED, package manifest at archive root
├── scripts/                      # optional, Lua entry points / modules
├── prompts/                      # optional, prompt snippets/templates
├── modes/                        # optional, mode prompt templates
├── skills/<name>/SKILL.md        # optional, skill definitions
├── assets/                       # optional, static resources
└── META-INF/                     # optional, reserved for future signatures
```

Rules enforced when an archive is opened (`inspect`, `validate`, `install`,
`upload`, `build`):

- `hmpk.json` **MUST** exist at the archive root and be valid UTF-8 JSON
  (maximum size **256 KiB**). A nested `foo/hmpk.json` does not count.
- Archive size: **32 MiB** maximum.
- Entry limits: **2048** entries; **16 MiB** uncompressed per entry;
  **64 MiB** total uncompressed.
- Entry names must be relative paths (max **512** bytes): no leading `/` or
  `\`, no drive/ADS `:` characters, no control characters (`< 0x20`), no
  backslashes, no empty path segments, no `.` or `..` segments.
- Duplicate entry names are rejected case-insensitively (ZIP + FAT/Windows
  safety).
- Native/executable payloads are forbidden in v1: entries whose final
  extension is `.so`, `.dll`, `.dylib`, `.exe`, `.bin` or `.apk`
  (case-insensitive) **MUST** be rejected.
- Symlinks are not represented; the builder skips them and extraction writes
  regular files only. Path traversal through symlinked workspace directories
  is blocked by the host `fs.*` API.
- Hidden files (e.g. `.notes`) are ordinary entries and are preserved;
  nothing is silently dropped.
- ZIP64 / encrypted entries are not supported by the ZIP reader.

### Building an archive

`hermit package build <dir> -o <out.hmpk>` validates the manifest in `<dir>`,
walks all regular files under `<dir>` (symlinks skipped), sorts entries by path
and writes a deflated ZIP. It does not apply hidden-file filters or reference
checks beyond manifest validation (handler/prompt/skill reference checks
happen when the archive is later opened).

`hermit package inspect` prints the manifest summary; `hermit package validate`
only verifies the archive (and prints its SHA-256).

---

## 3. `hmpk.json` manifest

### 3.1 Example (complete, valid)

```json
{
  "format": "hermit-package/1",
  "id": "com.example.hello",
  "name": "Hello Package",
  "version": "1.0.0",
  "description": "Minimal example package",
  "author": "Example",
  "license": "MIT",
  "homepage": "https://example.com",
  "min_hermit_version": "1.5.0",
  "platforms": ["desktop", "android"],
  "hermit_api": 1,
  "runtime": {
    "engine": "lua",
    "api_version": 1,
    "entry": "scripts/main.lua",
    "timeout_ms": 5000,
    "memory_mb": 32,
    "instruction_budget": 20000000
  },
  "permissions": ["tools.invoke", "fs.read:workspace"],
  "contributes": {
    "tools": [
      {
        "name": "hello_greet",
        "description": "Say hello",
        "parameters": {
          "type": "object",
          "properties": { "name": { "type": "string" } },
          "required": ["name"]
        },
        "perm": "read",
        "handler": "scripts/main.lua:greet"
      }
    ],
    "skills": ["skills/hello-skill"],
    "hooks": [
      { "event": "before_tool", "handler": "scripts/main.lua:before_tool", "priority": 10 }
    ],
    "prompts": [
      { "id": "hello-note", "file": "prompts/note.md", "mode": "coding", "order": 10 }
    ],
    "modes": [
      {
        "id": "hello-mode",
        "label": "Hello Mode",
        "description": "A package-defined mode",
        "prompt_file": "modes/hello.md",
        "max_steps": 60,
        "tools_allow": "read_file,grep,hello_greet",
        "tools_deny": "run_shell"
      }
    ],
    "commands": [
      { "name": "hello", "description": "Run hello", "handler": "scripts/main.lua:run" }
    ],
    "settings": [
      { "key": "greeting", "type": "string", "default": "Hello", "description": "Greeting word" }
    ]
  }
}
```

### 3.2 Top-level fields

| Field | Type | Required | Validation / default |
|---|---|---|---|
| `format` | string | yes | MUST equal `"hermit-package/1"` |
| `id` | string | yes | `[A-Za-z0-9][A-Za-z0-9._-]{0,62}`; stable across updates; used as directory name |
| `name` | string | yes | non-empty, max 128 UTF-8 bytes |
| `version` | string | yes | non-empty, max 32 bytes (semver `MAJOR.MINOR.PATCH` recommended) |
| `description` | string | no | max 400 bytes |
| `author` | string | no | max 96 bytes |
| `homepage` | string | no | max 256 bytes |
| `license` | string | no | metadata only (recommended SPDX id) |
| `min_hermit_version` | string | no | informational in 1.5.0; not enforced by the installer |
| `platforms` | array of string | no | if present MUST be an array; informational in 1.5.0 (e.g. `"desktop"`, `"android"`) |
| `hermit_api` | integer | no | default `1`; if present MUST be `1` |
| `runtime` | object | no | see 3.3; default engine `lua` is used when omitted |
| `permissions` | array of string | no | max 32 entries; see 3.4; empty/omitted means no privileged capabilities |
| `contributes` | object | no | see 3.5–3.11; every present member MUST be an array |

`id` is the package's durable identity. Installing an archive whose `id` is
already installed updates that package in place (the old directory is moved to
`.backup-<id>` and removed on the next install/remove).

### 3.3 `runtime`

Declarative packages (skills/prompts/modes/settings only) MAY omit `runtime`.
When `tools`, `hooks` or `commands` are declared, a runtime instance is created
using the defaults below; every handler file MUST exist in the archive.

| Field | Type | Default | Validation |
|---|---|---|---|
| `engine` | string | `"lua"` | name of a registered runtime adapter (see §5.1) |
| `api_version` | integer | `1` | if present MUST be `1` |
| `entry` | string | — | safe relative path inside the archive; MUST exist if non-empty; default script file for handlers written without `file:` |
| `timeout_ms` | integer | `5000` | `100..600000`; wall-clock limit per handler call |
| `memory_mb` | integer | `32` | `1..512`; allocator limit per package sandbox |
| `instruction_budget` | integer | `20000000` | `>= 1000`; units of 10,000 Lua VM instructions per handler call |

An unknown `engine` is accepted at manifest validation time:
`inspect` reports `runtime.available: false`, and at activation the package
still loads declarative contributions but records a diagnostic and skips
script-backed ones (no silent fallback to another engine).

### 3.4 Permissions

`permissions` is an array of strings (max 32, each max 160 bytes). Validation
accepts the following grammar; any other string is rejected at inspection
time. Permissions are shown in the inspect preview before installation.

| Permission | Effect in 1.5.0 |
|---|---|
| `fs.read:<scope>` | allows `hermit.fs.read` / `hermit.fs.list`; `<scope>` is `workspace` (default) or `package` (package's own installed directory) |
| `fs.write:<scope>` | allows `hermit.fs.write`; `<scope>` is `workspace` or `package` |
| `net:<pattern>` | allows `hermit.net.get` / `hermit.net.post` for `http`/`https` URLs whose host matches `<pattern>`: exact host, `*.example.com` (subdomains only), or `*`; an optional `:port` in the pattern is stripped (matches by host) |
| `proc.exec` | allows `hermit.proc.exec` (runs a shell command in the workspace) |
| `tools.invoke` | allows `hermit.tools.call` (host tools only; package-owned tools cannot be called) |
| `settings` | reserved in 1.5.0; package-local settings are accessible without it |
| `session` | reserved in 1.5.0; `hermit.session.info` is readable without it |
| `env.read:<NAME>` | reserved in 1.5.0; no environment-variable host API is exposed yet |
| `prompt.override` | reserved for later 1.5.x; accepted, no effect in 1.5.0 |
| `mode.override` | reserved for later 1.5.x; accepted, no effect in 1.5.0 |
| `tool.override` | reserved for later 1.5.x; accepted, no effect in 1.5.0 |

Always available without any permission: `hermit.info`, `hermit.log`,
`hermit.perm`, `hermit.settings.get/set` (package-local),
`hermit.tools.list`, `hermit.modes.list/get`, `hermit.session.info`.
(`hermit.fs.list` requires `fs.read`.)

A host call without the required permission raises a Lua error
(`permission denied: <perm>`) which is caught by the runtime and surfaced as a
diagnostic/tool error; it never terminates the host process.

### 3.5 `contributes.tools[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `name` | string | yes | `[A-Za-z0-9_-]{1,63}`, globally unique |
| `description` | string | no | shown to the model in the tool schema |
| `parameters` | object | no | JSON Schema object for the tool arguments (alias: `schema`); default `{"type":"object","properties":{}}` |
| `perm` | string | no | policy class: `read`, `write`, `shell` (default), `net` |
| `perm_name` | string | no | optional policy label overriding the class name for approval prompts |
| `handler` | string | yes | `"file.lua:function"` or `"function"` (uses `runtime.entry`); the file MUST exist in the archive |
| `override` | boolean | no | reserved in 1.5.0; does not bypass conflict checks |

The tool is registered under owner `package:<id>` and goes through the normal
approval, permission and sandbox pipeline.

Lua handler contract:

```lua
function greet(args)
  -- args is a table decoded from the JSON arguments
  return "output text"                       -- exit code 0
  -- or: return { output = "...", exit_code = 0 }
  -- or: return { error = "message" }        -- prefixed "error: ", exit code 1
end
```

Other return types are JSON-encoded as output. Handler errors/timeouts return
an error text with exit code 1.

### 3.6 `contributes.hooks[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `event` | string | yes | one of `before_tool`, `after_tool`, `turn_begin`, `turn_end`, `prompt`, `compact`, `after_answer` |
| `handler` | string | yes | same handler syntax as tools |
| `priority` | integer | no | default `0`; higher runs first; ties keep package load order then declaration order |

Hooks are fail-open: a broken, timed-out or erroring hook records
`hook_error` in package diagnostics and never blocks a turn. Package hooks run
**after** legacy `plugin.json` hooks; each hook sees the rewrites produced by
earlier hooks, and the chain stops once a hook denies.

The handler receives one table:

```lua
{
  hook = "before_tool",              -- event name
  package = "com.example.hello",     -- package id
  plugin = "com.example.hello",      -- legacy alias for package
  package_dir = "/path/to/package",
  tool = "run_shell",                -- events with a tool (before/after_tool)
  args = { ... },                    -- decoded tool arguments (before_tool)
  output = "...",                    -- after_tool: result text; prompt/compact/after_answer: answer text
  exit_code = 0,                     -- after_tool
  text = "user message",             -- turn_begin; after_answer: request text
  rc = 0,                            -- turn_end
  turn = 1,                          -- after_answer: current turn number
  step = 0,                          -- after_answer: current model step index
  tool_calls = 0,                    -- after_answer: tool calls in this answer
  has_tool_history = false           -- after_answer: session already ran a tool
}
```

Missing fields are omitted. The handler returns either `nil` (no change) or a
table (JSON object text with a leading `{` is also accepted):

| Answer field | Type | Effect |
|---|---|---|
| `action` | `"allow"` \| `"deny"` \| `"rewrite"` | `deny` rejects the tool/turn; `rewrite` updates with any provided fields |
| `deny` | boolean | `true` is equivalent to `action = "deny"` |
| `args` | object | rewritten arguments (before_tool) |
| `output` | string | replacement result/prompt/compaction/answer text |
| `reason` | string | denial reason |
| `next_cot` | string | deferred nudge for the next request (turn_end, max 400 bytes, not persisted) |
| `retry` | string | after_answer: continue the same turn with one more model step using this prompt (max 4096 bytes, max 8 retries per turn) |
| `effort` | string | after_answer: optional reasoning effort override for the retry step |
| `shadow` | boolean | after_answer: drop the original answer from history when retrying (otherwise it is appended before `retry`) |

Unknown `action` values make the answer invalid (diagnostic recorded, no
change applied).

### 3.7 `contributes.prompts[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `id` | string | no | block identifier (default `"block"`); used as a deterministic tie-breaker |
| `text` | string | one of `text`/`file` | inline content |
| `file` | string | one of `text`/`file` | safe relative path; MUST exist in the archive; max 64 KiB read |
| `mode` | string | no | limit the block to this mode id; omitted/empty = all modes |
| `order` | integer | no | ascending sort, default `100`; ties by package id then block id |
| `position` | `"append"` \| `"prepend"` | no | default `append` |

Blocks are deterministic and injected into the system prompt for new sessions
(global maximum 256 blocks; per-block text limit 64 KiB). Prepend blocks are
inserted immediately after the mode intro/prompt; append blocks near the end
of the prompt (before the plan-mode section). The prompt is frozen per session
as part of the system message: enabling, disabling, installing or reloading a
package takes effect for the next session. `--tools minimal` ignores all
package prompt blocks.

Block text is included verbatim (no placeholder expansion).

### 3.8 `contributes.modes[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `id` | string | yes | `[A-Za-z0-9_-]{1,31}`, must not collide with an existing mode (`coding`, `general`, `math` are built in) |
| `label` | string | no | display label, default = id |
| `description` | string | no | short description |
| `prompt` | string | one of `prompt`/`prompt_file` | inline prompt template replacing the built-in coding intro |
| `prompt_file` | string | one of `prompt`/`prompt_file` | safe relative path; MUST exist; max 64 KiB |
| `max_steps` | integer | no | optional cap on model calls per turn; `0`/omitted = default (100). Applied by hosts when constructing an agent; a running session keeps its current budget |
| `tools_allow` | string | no | comma-separated tool names; when non-empty only these tools are visible |
| `tools_deny` | string | no | comma-separated tool names always hidden; deny wins after allow |

A mode with a prompt template replaces the mode intro section; placeholders
`{{workspace}}`, `{{mode}}` and `{{tools}}` are expanded (unknown
placeholders are left verbatim). A mode without a prompt keeps the default
coding intro while still applying its tool filters and step cap. Built-in
modes remain available, are listed first, and come from the dynamic mode
registry (`include/cst_modes.h`); package modes are appended in package load
order. Do not hardcode the set of mode names — query `/api/modes`,
`hermit package modes`, or `/mode`.

### 3.9 `contributes.commands[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `name` | string | yes | `[A-Za-z0-9_-]{1,63}` |
| `description` | string | no | shown in listings |
| `handler` | string | yes | handler syntax; file MUST exist; runtime required |

Maximum 16 commands per package. The handler receives:

```lua
{ args = { "first", "second" }, package = "com.example.hello", command = "hello" }
```

and may return a string, a table (JSON-encoded) or `nil` (empty output).
Commands run serially under the package's runtime lock. Invoke them with
`hermit package run [<id>] <command> [args...]` or TUI
`/packages run [ID] COMMAND [args...]`.

### 3.10 `contributes.skills[]`

An array of safe relative paths (max 800 bytes each). Each entry MAY be either:

- a **skills root** directory whose immediate children are skill directories
  containing `SKILL.md` (e.g. `skills/`), or
- a **single skill directory** directly containing `SKILL.md`
  (e.g. `skills/hello-skill`).

The directory MUST exist in the archive. If `contributes.skills` is omitted
but the archive contains a `skills/` directory, that directory is registered
automatically. A skill is loaded from `<directory>/<name>/SKILL.md` with YAML
front matter (`name`, `description`); a missing `name` falls back to the
directory name.

Skill precedence is first-wins per skill name:
workspace `.agent/skills` → workspace `.claude/skills` → config
`<config>/skills` → package/legacy plugin roots (registration order) →
built-in skills. A package skill does not replace a higher-precedence skill;
no diagnostic is emitted for the shadowed duplicate.

### 3.11 `contributes.settings[]`

| Field | Type | Required | Notes |
|---|---|---|---|
| `key` | string | yes | non-empty, max 64 bytes |
| `type` | string | no | descriptive (`string`, `number`, `boolean`, `object`, ...) |
| `default` | any JSON value | no | declarative metadata/default shown in inspect output |
| `description` | string | no | shown in introspection |

Values are stored per package in `<config>/packages/<id>.settings.json`
(max 256 KiB) and accessed from Lua with `hermit.settings.get(key, fallback)`
and `hermit.settings.set(key, value)` (any JSON-compatible Lua value; keys
must be 64 bytes or shorter). Manifest `default` values are metadata; a script
should pass its own fallback to `get`, or initialize on first load.

### 3.12 Limits summary

| Resource | Limit |
|---|---|
| Archive / manifest | 32 MiB / 256 KiB |
| ZIP entries / entry size / total expansion | 2048 / 16 MiB / 64 MiB |
| Permissions per package | 32 |
| Installed packages | 64 |
| Tools per package / tool schema | 32 / object |
| Hooks per package | 32 |
| Commands per package | 16 |
| Prompt blocks (global) / prompt file | 256 / 64 KiB |
| Runtime call timeout / memory / instruction budget | 100–600000 ms / 1–512 MiB / ≥ 1000 (default 20000000) |
| `fs.read` / `fs.write` via host API | 4 MiB / 8 MiB |
| `proc.exec` output / `net.*` response | 256 KiB / 1 MiB |

---

## 4. Conflict, override and compatibility rules

- Contribution names are global. A tool, mode or command that collides with an
  existing name is reported in the inspect preview's `conflicts` array and the
  conflicting contribution is skipped at activation with a `load_error`
  diagnostic; the rest of the package still loads. `override: true` and the
  `*.override` permissions are accepted but reserved (they do not replace
  existing tools/modes in 1.5.0). Workspace-sourced packages are not supported
  in v1 (installed packages live in the config directory).
- Built-in modes (`coding`, `general`, `math`) are always present and listed
  first.
- Legacy `plugin.json` plugins, skill directories and skill packs remain
  supported unchanged and are orchestrated by the same extension loader; they
  run before package hooks and keep their existing precedence.
- `--tools minimal` and its base prompt are byte-stable and ignore all
  packages.

---

## 5. Script runtime

### 5.1 Adapter interface

The core talks to script engines only through
`cst_ext_runtime_t` (`include/cst_ext_runtime.h`): `name`, `api_version`
(must be `1`), `init`, `destroy`, `invoke_tool`, `run_hook`, `run_command`
and `eval_prompt`. Cross-boundary data is JSON text. A package's
`runtime.engine` selects the adapter by name; Lua 5.4.7 is the built-in
adapter (`cst_ext_lua_register()`). Additional adapters (for example
QuickJS, WASM or an external process) can be registered with
`cst_ext_runtime_register()` without changing package manifests.

### 5.2 Lua 5.4 sandbox

Hermit statically links Lua 5.4.7 (`third_party/lua/src`). Each enabled
package gets its own `lua_State`:

- Safe libraries only: `base`, `string`, `table`, `math`, `utf8`,
  `coroutine`. `io`, `os`, `package`, `debug` are not opened.
- Removed globals/functions: `dofile`, `loadfile`, `load`, `require`,
  `collectgarbage`, `print`, `warn`, `package`, `os`, `io`, `debug`.
  Use `hermit.log` instead of `print`.
- Only text chunks are accepted (`luaL_loadbufferx` mode `"t"`); precompiled
  bytecode is rejected. Chunks are loaded from files referenced by handlers.
- A custom allocator enforces `memory_mb`; an instruction-count hook
  (checked every 10,000 VM instructions, units of `instruction_budget`) and a
  wall-clock deadline enforce `instruction_budget` and `timeout_ms`. Errors
  are caught with `lua_pcall` and reported as package diagnostics; a failing
  package never crashes the agent.
- One package instance executes serially under a per-package mutex;
  enable/disable/reload destroys and recreates the sandbox.

### 5.3 Host API v1 (`hermit.*`)

All host calls raise Lua errors on failure and can be wrapped in `pcall`.
Return values are noted.

| API | Returns | Permission / notes |
|---|---|---|
| `hermit.info()` | `{id, version, api=1, engine, dir, workspace}` | none |
| `hermit.log(msg)` | — | none; appended to package diagnostic log (truncated at buffer limit) |
| `hermit.perm(name)` | boolean | none; checks manifest permission prefix match (e.g. `fs.read:workspace` matches `hermit.perm("fs.read")`) |
| `hermit.fs.read(rel)` | string | requires `fs.read:*`; relative to workspace, or package dir for exact `fs.read:package`; max 4 MiB |
| `hermit.fs.write(rel, text)` | `true` | requires `fs.write:*`; relative to workspace, or package dir for exact `fs.write:package`; max 8 MiB; creates parent dirs |
| `hermit.fs.list(rel)` | array of names (directories end with `/`) | requires `fs.read:*`; `rel` optional (default root) |
| `hermit.settings.get(key, fallback)` | stored value or `fallback`/`nil` | package-local; `settings` permission reserved |
| `hermit.settings.set(key, value)` | — | package-local; value JSON-encoded; `settings` permission reserved |
| `hermit.tools.call(name, args_table)` | `output, exit_code` | requires `tools.invoke`; invokes a host (non-package) tool through the normal tool pipeline with workspace context |
| `hermit.tools.list()` | array of active tool names | none |
| `hermit.modes.list()` | array of mode descriptors | none |
| `hermit.modes.get(id)` | mode descriptor object | none; errors if unknown |
| `hermit.net.get(url)` | `body, http_status` | requires a matching `net:<pattern>`; only `http`/`https`; 10 s timeout; up to 3 redirects; response max 1 MiB |
| `hermit.net.post(url, body)` | `body, http_status` | same as `get` with POST body |
| `hermit.proc.exec(cmd)` | `output, exit_code` | requires `proc.exec`; runs shell in workspace; output max 256 KiB |
| `hermit.session.info()` | `{workspace, package, version, engine="lua", api=1}` | none; `session` permission reserved |

`hermit.fs.*` paths are validated (`..`, absolute paths, `:`/`\` and control
characters rejected) and symlinked components under the root are refused.
`hermit.tools.call` cannot invoke package-owned tools (no cross-package tool
loops) and rejects invalid argument JSON.

---

## 6. Installation, storage and lifecycle

### 6.1 Storage layout

```
<config>/packages/
├── registry.json                  # installed packages metadata + enabled flag
├── <id>/                          # extracted package (hmpk.json + payload)
├── <id>.settings.json             # package-local settings (created on first set)
├── .incoming/<sha256>.hmpk        # staged uploads awaiting confirmation
├── .staging-<id>/                 # temporary extraction directory
└── .backup-<id>/                  # previous version after an update
```

`<config>` is the Hermit configuration directory (`~/.config/hermit`, or
`HERMIT_CONFIG_DIR` / platform equivalent). Installed packages are enabled by
default on first install.

### 6.2 Install transaction

1. Read bytes (max 32 MiB) and compute SHA-256.
2. Validate ZIP safety rules, manifest, handler/prompt/skill references and
   limits (`inspect`/`validate` stop here; nothing is installed or executed).
3. Present the preview (metadata, permissions, contributions, conflicts,
   runtime availability) and obtain explicit confirmation (`--yes`, TUI prompt,
   WebUI `"yes": true`, Android confirmation dialog).
4. Optionally verify an expected `sha256` (`install --sha256 HEX`).
5. Extract into `.staging-<id>`; move the existing `<id>/` to `.backup-<id>`
   (if present); atomically rename staging into `<id>/`; persist
   `registry.json` (`enabled: true`, origin, SHA-256, installed-at UTC).
6. Reload contributions for the active workspace.

A failed extraction/rename/registry write cleans up the staging directory and
restores the backup. Staged WebUI/Android uploads live in
`.incoming/<sha256>.hmpk` keyed by content SHA-256; successful install removes
the staged file. On update, expanded permissions are not automatically
re-confirmed by the 1.5.0 CLI in non-interactive `--yes` mode — callers that
need that policy should compare inspect previews before confirming; the
previous directory remains in `.backup-<id>` until the next install/remove.

### 6.3 Lifecycle operations

| Operation | Behavior |
|---|---|
| `enable <id>` | sets registry `enabled=1`; contributions load on next reload |
| `disable <id>` | sets registry `enabled=0`; sandbox and contributions unloaded on reload |
| `remove <id>` | deletes `<id>/` and `.backup-<id>/`, removes registry entry; leaves `<id>.settings.json` unless `--purge` is passed |
| `remove <id> --purge` | additionally deletes `<id>.settings.json` |
| `reload` | unloads all package contributions/sandboxes and reloads enabled packages for the current workspace; modes are re-registered and removed package modes disappear; if the current mode no longer exists hosts fall back to `coding` |
| install/update | automatically reloads when triggered through WebUI/TUI/Android; CLI `install` operates on the process's own storage state |

Package install/update/enable/disable/remove/reload from WebUI emit a state
update; TUI updates its mode list. Prompts are frozen per existing session;
modes, tools, hooks and commands become available immediately after reload.

---

## 7. Entry points

### 7.1 Desktop CLI

`hermit package <command>` (help via `hermit package --help`):

- `inspect <file|url> [--json]` — validate and print the JSON preview
  (output is always JSON; `--json` is accepted for compatibility).
- `validate <file|url>` — validate only; prints `ok sha256=<hex>`.
- `install <file|url> [--sha256 HEX] [--yes|-y]` — preview; interactive
  terminal confirmation unless `--yes`; in a non-tty without `--yes` it
  refuses with a confirmation error.
- `update <file|url> [--sha256 HEX] [--yes]` — alias of `install` in 1.5.0
  (the argument is a file or URL, not a bare package id).
- `list` — `on/off`, id, version, name.
- `enable <id>` / `disable <id>` / `remove <id> [--purge]` / `reload` / `modes`.
- `run [<id>] <command> [args...]` — run a package command.
- `build <dir> -o <out.hmpk>` — build an archive from a directory.

URLs must be `http://` or `https://`; the download limit is 32 MiB.

### 7.2 TUI

- `/mode` — picker populated from the dynamic mode registry (built-ins first,
  then package modes).
- `/packages [list|reload|modes|inspect <file>|install <file> [--yes]|enable <id>|disable <id>|remove <id>|run [ID] COMMAND [args...]]`.
  `install` without `--yes` shows the preview and requires a follow-up
  `/packages install <path> --yes`.

### 7.3 WebUI HTTP API

| Method | Path | Body / response |
|---|---|---|
| GET | `/api/modes` | JSON array of mode descriptors `{id,label,description,source,builtin,max_steps?,tools_allow?,tools_deny?,has_prompt?}` |
| GET | `/api/packages` | `{ok:true, packages:[...], modes:[...]}` |
| POST | `/api/packages/inspect` (request limit 48 MiB) | raw `.hmpk` body or JSON `{"b64":"..."}`; optional `?name=`; stages by SHA-256 and returns the preview plus `staged:true`, `token:<sha256>`; never installs or executes |
| POST | `/api/packages/upload?name=...` | same handler as `inspect` |
| POST | `/api/packages/install` | `{"token":"<sha256>","yes":true}` (alias `sha256` for `token`); returns `{ok:true, packages:[...]}` after reload |
| POST | `/api/packages/enable` / `/api/packages/disable` | `{"id":"..."}`; returns `{ok:true, packages:[...]}` |
| POST | `/api/packages/remove` | `{"id":"...", "purge":false}`; returns `{ok:true, packages:[...]}` |
| POST | `/api/packages/reload` | returns `{ok:true, packages:[...]}` |

Preview JSON includes: `ok`, `format`, `id`, `name`, `version`,
`description?`, `author?`, `license?`, `homepage?`, `min_hermit_version?`,
`platforms?`, `hermit_api`, `runtime` (`engine`, `api_version`, `entry?`,
`timeout_ms`, `memory_mb`, `instruction_budget`, `available`), `permissions[]`,
`contributes` summaries, `conflicts[]`, `sha256`, `size`.

The UI (`ui-next`, bundled as `web/ui-next.js`) provides a drag-and-drop /
file picker upload, preview dialog with permissions and conflicts, package
management sheet and dynamic mode switcher.

### 7.4 Android

Hermit registers for `.hmpk` files and ZIP/package MIME types:

- `ACTION_VIEW` with `content://`/`file://` + `pathPattern=".*\\.hmpk"`, and
  MIME `application/vnd.hermit.hmpk+zip`, `application/zip`,
  `application/octet-stream`.
- `ACTION_SEND` with `application/vnd.hermit.hmpk+zip`, `application/zip`,
  `application/octet-stream`.

On receipt the app reads the content URI (32 MiB limit), sniffs ZIP magic and
the presence of root `hmpk.json` even when the MIME type is wrong, rejects
invalid files with a message, stages the archive through the same
`/api/packages/inspect` logic (base64 JSON bridge), and shows a native
confirmation sheet listing metadata and requested permissions. Nothing is
installed or executed until the user taps confirm; install then calls
`/api/packages/install` with the staged token and `yes: true`. Enabled
packages are loaded by the engine on startup and after reload.

---

## 8. Authoring checklist

1. Choose a stable, reverse-DNS-like `id` (`com.example.myplugin`).
2. Write `hmpk.json` with `format: "hermit-package/1"`; declare only the
   permissions you actually use.
3. Put Lua handlers in `scripts/`; return strings or
   `{output=..., exit_code=...}` / `{error=...}` tables.
4. Validate: `hermit package validate my.hmpk` and
   `hermit package inspect my.hmpk`.
5. Confirm the preview lists the expected permissions, contributions and no
   unexpected conflicts.
6. Test locally: `hermit package install my.hmpk --yes --sha256 <hex>`,
   `hermit package modes`, `hermit package run ...`.
7. Distribute the `.hmpk` with its SHA-256.

A working reference package lives in
[`examples/packages/hello/`](../examples/packages/hello/) and can be built
with:

```bash
hermit package build examples/packages/hello -o hello.hmpk
hermit package inspect hello.hmpk
```
