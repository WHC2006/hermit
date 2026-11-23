/* The skill that ships with the binary: `forge`.
 *
 * A skill is normally a directory with a SKILL.md, found by scanning the
 * workspace or the config dir. That works for the user's own skills but not
 * for one the tool itself depends on: a fresh workspace has no
 * `.agent/skills/`, the Android build has no checkout at all, and an app
 * forged on a phone must be able to read the spec vocabulary without one.
 *
 * So this one is compiled in. It is listed after the scanned roots, which
 * means a workspace that writes its own `forge` skill shadows it — the same
 * rule as everywhere else (the first skill of a name wins).
 *
 * The body is deliberately a reference, not a tutorial: the renderer's
 * vocabulary is small, and what an agent gets wrong is the *constraints*
 * (label units, the id charset, that a screen is data and cannot run code),
 * not the syntax.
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
    "* **There is no code.** No loops, no functions, no network, no "
    "variables beyond `state`. If a screen seems to need logic, it needs a "
    "different tree or an `eval`.\n"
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
    "`examples/forge/calculator.json` in the Hermit tree.\n";

static const builtin_skill_t BUILTIN[] = {
    {"forge",
     "Design and build a real Android app (APK) from a declarative JSON "
     "spec: screen tree, state, actions. Use when asked for a small app, a "
     "widget, a calculator, a timer, a tracker, or to put something on the "
     "phone's launcher.",
     FORGE_BODY},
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
