/* Built-in skills shipped with the binary.
 *
 * A skill is normally a directory with a SKILL.md, found by scanning the
 * workspace or the config dir. That works for the user's own skills but not
 * for ones the tool itself depends on: a fresh workspace has no
 * `.agent/skills/`, the Android build has no checkout at all, and an app
 * forged on a phone must be able to read the spec vocabulary without one.
 *
 * So these are compiled in. They are listed after the scanned roots, which
 * means a workspace that writes its own skill of the same name shadows the
 * built-in — the same rule as everywhere else (the first skill of a name
 * wins).
 *
 * Keep playbook bodies short: command loops and evidence, not armor essays.
 */
#include <string.h>

#include "cst_skills.h"

typedef struct {
  const char *name;
  const char *desc;
  const char *body;
} builtin_skill_t;

static const char FORGE_BODY[] =
    "A forged app is a real Android APK: its own package name, launcher "
    "label, icon and signature. Nothing in it is a web sandbox — the shell is "
    "one Activity whose UI is a **declarative tree**, so an app is data, not "
    "code.\n"
    "\n"
    "## The loop\n"
    "\n"
    "1. Write a spec: `write_file` to `<workspace>/apps/<name>.json`.\n"
    "2. Build it: `forge_app(spec=\"apps/<name>.json\")`.\n"
    "3. Read the result: the tool prints the package, the store address and "
    "the APK path. A second call with an unchanged spec answers `cached`.\n"
    "4. Iterate: `edit_file` the spec and call `forge_app` again. The store "
    "address changes when the spec does, so two builds never collide.\n"
    "\n"
    "`forge_app()` with no argument lists what is already in the store.\n"
    "\n"
    "## The spec\n"
    "\n"
    "```json\n"
    "{\"id\":\"calc\",\"label\":\"Calculator\",\"versionCode\":1,\n"
    " \"state\":{\"expr\":\"0\"},\n"
    " \"screen\":{\"type\":\"column\",\"pad\":14,\"gap\":10,\"children\":[...]}}\n"
    "```\n"
    "\n"
    "| key | meaning |\n"
    "|---|---|\n"
    "| `id` | 1-47 chars of `[a-z0-9-]`; the package name derives from it, "
    "so **a new id is a different app** |\n"
    "| `label` | launcher name, 1-31 **UTF-16 units** (a Chinese character "
    "is one unit, an emoji is two) |\n"
    "| `versionCode` | 1-2^31-1, default 1; raise it to update an installed "
    "app in place |\n"
    "| `state` | initial values; persisted in SharedPreferences across "
    "launches |\n"
    "| `screen` | the UI tree |\n"
    "| `tick` | a stopwatch/countdown: `{into, if, every, total, done}` |\n"
    "\n"
    "### Time\n"
    "\n"
    "A stopwatch cannot be a state change per frame: rebuilding the tree ten "
    "times a second drops focus and flickers. So time is a block of its own, "
    "and only the text views that show the key are repainted:\n"
    "\n"
    "```json\n"
    "\"tick\": {\"into\":\"elapsed\", \"if\":\"running\", \"every\":100}\n"
    "```\n"
    "\n"
    "`into` receives **milliseconds**; `if` is the state key that starts and "
    "stops it (time stopped does not count); `every` is the interval, floor "
    "16. Add `total` to count down instead — it writes the remainder into "
    "`into` and raises `done` at zero, because the DSL has no arithmetic. "
    "Show the value with `{elapsed:ms}` (`mm:ss.d`), `{elapsed:s}` or "
    "`{elapsed:d}`. The step is measured, not assumed, so a busy main thread "
    "does not make the clock slow.\n"
    "\n"
    "## Nodes\n"
    "\n"
    "| `type` | keys |\n"
    "|---|---|\n"
    "| `column` / `row` | `gap`, `pad`, `children` |\n"
    "| `scroll` | `children` |\n"
    "| `text` | `text` (`{key}` interpolates state), `size`, `bold`, "
    "`color`, `bind`, `align` |\n"
    "| `button` | `text`, `action`, `weight`, `minHeight` |\n"
    "| `field` | `bind`, `hint`, `input` (`text`/`number`/`password`/`multiline`) |\n"
    "| `check` | `bind`, `text` |\n"
    "| `list` | `bind` (an array), `item` (a per-row template) |\n"
    "| `spacer` | `size` |\n"
    "| `divider` | — |\n"
    "\n"
    "Every node also takes `color`, `bg`, `radius`, `pad`/`padLeft`/"
    "`padTop`/`padRight`/`padBottom`, `gap`, `size`, `weight`, `minHeight`.\n"
    "\n"
    "`weight` divides the parent's **own** axis: a row divides width, a "
    "column divides height. In a column children are full-width by default "
    "(that is what lets a readout right-align and a keypad span the screen); "
    "in a row they wrap their content unless they carry a weight.\n"
    "\n"
    "## Actions\n"
    "\n"
    "```json\n"
    "{\"do\":\"set\",\"key\":\"name\",\"value\":\"...\"}\n"
    "{\"do\":\"append\",\"key\":\"items\",\"value\":...}\n"
    "{\"do\":\"toggle\",\"key\":\"done\"}\n"
    "{\"do\":\"clear\",\"key\":\"items\"}\n"
    "{\"do\":\"concat\",\"key\":\"expr\",\"value\":\"7\",\"replaceIf\":\"0,Error\"}\n"
    "{\"do\":\"back\",\"key\":\"expr\"}\n"
    "{\"do\":\"eval\",\"key\":\"expr\",\"into\":\"result\"}\n"
    "{\"do\":\"toast\",\"text\":\"saved\"}\n"
    "```\n"
    "\n"
    "### The device\n"
    "\n"
    "A spec is data and cannot run code, but the app does not have to be "
    "blind. Each of these is a named door, and none blocks the main thread:\n"
    "\n"
    "```json\n"
    "{\"do\":\"read\",\"key\":\"battery\",\"from\":\"battery\"}\n"
    "{\"do\":\"sensor\",\"key\":\"accel\",\"sensor\":\"accelerometer\"}\n"
    "{\"do\":\"vibrate\",\"ms\":90}\n"
    "{\"do\":\"fetch\",\"url\":\"https://…\",\"key\":\"body\"}\n"
    "{\"do\":\"open\",\"url\":\"https://…\"}\n"
    "{\"do\":\"share\",\"text\":\"...\"}\n"
    "```\n"
    "\n"
    "`read` sources: `battery` (percent), `charging`, `network` "
    "(`wifi`/`cell`/`ethernet`/`none`), `model`, `device`, `sdk`, `locale`, "
    "`time`, `uptime`, `screenOn`, `rotation`, `brightness` (percent). "
    "`sensor` names `accelerometer`, `gyroscope`, `magnetometer`, `light`, "
    "`proximity`, `pressure`, `humidity`, `temperature`, `step`, `gravity` or "
    "`rotation`; a vector arrives as `\"x,y,z\"`, a missing sensor as "
    "`unavailable`, and it is throttled to 1Hz. `fetch` writes the body "
    "(2000 chars max) or `error: …` into its key.\n"
    "\n"
    "The shell declares `INTERNET`, `VIBRATE` and `ACCESS_NETWORK_STATE` — "
    "all install-time normal permissions, so nothing prompts. A capability "
    "that needs a runtime grant (camera, location, contacts) is **not** "
    "available: that would need a real permission flow, which is not a DSL.\n"
    "\n"
    "`concat` appends to a string (`replaceIf` lists current values it "
    "replaces instead — a calculator's seed `0` and the `Error` left by a "
    "failed eval are the two that matter). `back` deletes the last character. "
    "`eval` does arithmetic on a state string and writes the result back; it "
    "understands `+ - * / ( )`, decimals, unary sign, and `x ÷ − ＋`, and "
    "answers `Error` for divide-by-zero, two decimal points or unbalanced "
    "parentheses.\n"
    "\n"
    "An unknown node type or `do` renders nothing and logs — a bad spec must "
    "not take the app down.\n"
    "\n"
    "## Rules that catch people out\n"
    "\n"
    "* **There is no code.** No loops, no functions, no variables beyond "
    "`state`. If a screen seems to need logic, it needs a different tree, an "
    "`eval`, or one of the device actions.\n"
    "* **A clock is `tick`, not a button that keeps adding.** Two taps of a "
    "`+0.1s` button drift, and the tree flickers at every tick.\n"
    "* **`fetch` is not a request builder.** GET only, no headers, no body, "
    "no POST — a spec cannot sign or authorise anything.\n"
    "* **The label is measured in UTF-16 units.** `\"计算器\"` is 3, not 9.\n"
    "* **An id change is a new app.** Keep the id to update in place, and "
    "raise `versionCode` so the install replaces the old one.\n"
    "* **A spec is refused, not half-written.** A failed `forge_app` writes "
    "nothing; fix the field it names and call again.\n"
    "* **The first frame is what a user judges.** Give a screen one primary "
    "action above the fold, and use `weight` so a tablet does not show a "
    "postcard of controls in the middle of a large empty surface.\n"
    "\n"
    "A worked example (a calculator with all four operators) is in "
    "`examples/forge/calculator.json` in the Hermit tree. A stopwatch is "
    "`examples/forge/timer.json`, and every device action is together in "
    "`examples/forge/device-panel.json`.\n";

/* G6 execution playbooks: short, command-first, evidence on disk. */
static const char DEBUG_LOOP_BODY[] =
    "# Debug loop\n"
    "\n"
    "Use when a bug, failing test, or unexpected behavior needs diagnosis.\n"
    "\n"
    "1. **Reproduce** — run the failing command or test with `run_shell`; "
    "capture the exact error.\n"
    "2. **Hypothesize** — name one concrete cause (file, function, or "
    "input).\n"
    "3. **Minimal experiment** — change or inspect the smallest thing that "
    "could confirm or kill that hypothesis (one `read_file` / one edit / "
    "one command).\n"
    "4. **Evidence on disk** — append a short ledger to "
    "`.hermit/debug-notes.md` (create `.hermit/` if needed): the failing "
    "command, the hypothesis, what you tried, and the outcome. Chat history "
    "is compacted; that file is not. Quoting a snippet in the summary is "
    "fine as a pointer, not a substitute. Do not claim a cause without a "
    "run that supports it.\n"
    "5. Repeat until the failure is gone or blocked; then verify with the "
    "original failing command.\n"
    "\n"
    "Do not end on advice alone (\"try running X locally\"). Call tools.\n";

static const char REPRO_THEN_FIX_BODY[] =
    "# Repro then fix\n"
    "\n"
    "Use when asked to fix a bug or make a failing suite green.\n"
    "\n"
    "1. **Stabilize the repro first** — run the failing test or command "
    "before editing. If it does not fail, stop and say so.\n"
    "2. **Only then change code** — smallest fix that addresses the "
    "observed failure.\n"
    "3. **Re-run the same command** — green is evidence; \"should work\" is "
    "not.\n"
    "4. If the fix is multi-step, keep a todo and tick items as they land.\n"
    "\n"
    "Never skip step 1. A fix without a prior failing run is a guess.\n";

static const char VERIFY_BEFORE_CLAIM_BODY[] =
    "# Verify before claim\n"
    "\n"
    "Use before saying a coding task is done.\n"
    "\n"
    "Checklist (run what applies via `run_shell`):\n"
    "- project build (`make`, `cmake --build`, …)\n"
    "- relevant tests (`make test`, `pytest`, `cargo test`, …)\n"
    "- the specific command the user named\n"
    "\n"
    "When you claim done, list the commands you actually ran, or write "
    "`not run: …` with the reason. Do not invent pass/fail from reading "
    "code alone.\n"
    "\n"
    "If verification is impossible in this environment, say that plainly "
    "and stop — do not tell the user to \"just run it locally\" as a "
    "substitute for finishing.\n";

static const builtin_skill_t BUILTIN[] = {
    {"debug-loop",
     "Reproduce → hypothesize → smallest experiment → evidence. Use for "
     "bugs, failing tests, and unexpected behavior.",
     DEBUG_LOOP_BODY},
    {"forge",
     "Design and build a real Android app (APK) from a declarative JSON "
     "spec: screen tree, state, actions. Use when asked for a small app, a "
     "widget, a calculator, a timer, a tracker, or to put something on the "
     "phone's launcher.",
     FORGE_BODY},
    {"repro-then-fix",
     "Stabilize the failing command before editing; re-run the same command "
     "after the fix. Use when fixing bugs or greening a test suite.",
     REPRO_THEN_FIX_BODY},
    {"verify-before-claim",
     "Before claiming done: run build/tests (or say not run). Use at the "
     "end of coding tasks to keep completion auditable.",
     VERIFY_BEFORE_CLAIM_BODY},
};

int cst_builtin_skill_count(void) { return (int)(sizeof(BUILTIN) / sizeof(BUILTIN[0])); }

const char *cst_builtin_skill(int i, const char *what) {
  if (i < 0 || i >= cst_builtin_skill_count()) return NULL;
  const builtin_skill_t *s = &BUILTIN[i];
  if (!what || strcmp(what, "name") == 0) return s->name;
  if (strcmp(what, "desc") == 0) return s->desc;
  if (strcmp(what, "body") == 0) return s->body;
  return NULL;
}

/** The builtin of that name, or -1. */
int cst_builtin_skill_find(const char *name) {
  if (!name || !name[0]) return -1;
  for (int i = 0; i < cst_builtin_skill_count(); i++)
    if (strcmp(BUILTIN[i].name, name) == 0) return i;
  return -1;
}
