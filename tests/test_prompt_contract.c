#define _POSIX_C_SOURCE 200809L
/* Multi-round prompt contract: default/solo guidance must stay present so
 * models stop serializing reads, re-fetching truncations, and busy-waiting
 * on background jobs. */
#include "cst_agent.h"
#include "cst_subagent.h"
#include "cst_tools.h"
#include "cst_test_util.h"
#include "os_compat.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nfail;
#define EXPECT(cond, msg)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void need(const char *p, const char *needle, const char *why) {
  EXPECT(p && strstr(p, needle), why);
}

int main(void) {
  char dir[2048], cfghome[2048];
  assert(!test_tmpdir(dir, sizeof(dir), "prompt-contract"));
  assert(chdir(dir) == 0);
  /* Isolate settings / parliament meta so host collaboration cannot leak. */
  assert(snprintf(cfghome, sizeof(cfghome), "%s/xdg", dir) < (int)sizeof(cfghome));
  assert(os_mkdir_p(cfghome, 0700) == 0);
  setenv("XDG_CONFIG_HOME", cfghome, 1);
  setenv("CST_COLLABORATION", "legacy_workers", 1);

  cst_agent_config_t cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.tool_profile = CST_TOOLS_DEFAULT;
  snprintf(cfg.workspace_root, sizeof(cfg.workspace_root), "%s", dir);

  char *solo = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  /* The product is Hermit; the old name is a compatibility alias for the
   * binary and the config directory, not something the model should call
   * itself. Without this the assistant introduced itself as "CST-Agent" in
   * the middle of a UI that says Hermit everywhere. */
  need(solo, "You are Hermit", "the prompt names the product");
  EXPECT(solo && !strstr(solo, "CST-Agent"), "and not the former name");
  need(solo, "run in parallel", "parallel reads");
  need(solo, "[truncated bytes=", "truncation protocol");
  need(solo, "evidence_read", "evidence follow-up");
  need(solo, "Background jobs finished", "job completion note");
  need(solo, "polling job_wait", "no busy wait");
  need(solo, "Across turns", "multi-turn reuse");
  need(solo, "do not restart exploration from scratch", "continue context");
  need(solo, "Task control:", "solo task path");
  need(solo, "goes through Exa", "web_search names the Exa backend");
  need(solo, "which URL each claim came from", "search results must be cited");
  /* G2 / G3 execution levers: verify naming + todo unticked discipline */
  need(solo, "name the run_shell/test commands you actually ran",
       "claim-done must name verify commands");
  need(solo, "not run:", "or explicitly say what was not run");
  need(solo, "unticked item is a step you are about to skip",
       "default coding shares math todo discipline");
  /* G4 / G5 / G7: clarify budget, first act, Build-after-Plan */
  need(solo, "never loop on clarifying questions",
       "clarify budget forbids ask loops");
  need(solo, "first substantive act this turn should be a tool",
       "first act is tool or artifact");
  need(solo, "start executing immediately",
       "Build after approved plan starts immediately");
  EXPECT(solo && !strstr(solo, "Parliament control:"), "solo not parliament");
  free(solo);

  snprintf(cfg.mode, sizeof(cfg.mode), "general");
  char *gen = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  need(gen, "general-purpose assistant", "general intro");
  need(gen, "Across turns", "general multi-turn");
  /* general mode still names the refactor loop: it may touch a codebase */
  need(gen, "Renaming or moving a symbol", "general keeps refactor guidance");
  need(gen, "unticked item is a step you are about to skip",
       "general keeps todo unticked discipline");
  need(gen, "not run:", "general finish names unverified gaps");
  free(gen);

  /* math mode: the derivation frame is there and the refactor loop is not.
   * Measured before the task tool is registered, so this number is math mode's
   * own prompt — the tool schema task adds is a cost every mode pays. */
  snprintf(cfg.mode, sizeof(cfg.mode), "math");
  char *math = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  need(math, "math mode", "math intro");
  need(math, "derivation.md", "derivation on disk");
  need(math, "proof skeleton", "skeleton step");
  need(math, "calc", "calc is the first-resort checker");
  need(math, "refused:", "refusals must be reported, not guessed around");
  EXPECT(math && !strstr(math, "Renaming or moving a symbol"),
         "math omits the refactor loop");
  EXPECT(math && !strstr(math, "find_refs for the blast radius"),
         "math omits the find_refs line");
  /* A budget is worth having, but a bare 6000 with 10 bytes of slack turns
   * every prompt tweak into a choice between an honest sentence and a green
   * test — and the usual resolution is to quietly raise the number. So: print
   * the measurement every run, and fail only on a real regression. */
  size_t math_len = math ? strlen(math) : 0;
  printf("test_prompt_contract: math prompt = %zu bytes"
         " (budget 6500, was hard-capped at 6000)\n", math_len);
  EXPECT(math && math_len < 6500,
         "math prompt stays under 6.5 KB with the calc workflow");
  free(math);

  /* The verify step is gated on the task tool, so it only appears once that is
   * registered — the guidance must not vanish just because nothing set it up. */
  assert(cst_subagent_register_tool(dir) == 0);
  char *math2 = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  need(math2, "agent=verify", "math mode offers the verify role");
  need(math2, "the disagreement is the lead",
       "a disagreement names the suspect step, not an average");
  need(math2, "never your derivation",
       "the verifier must not see the first derivation");
  free(math2);
  cfg.mode[0] = 0;

  setenv("CST_COLLABORATION", "parliament", 1);
  char *parl = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  need(parl, "Parliament control:", "parliament path");
  EXPECT(parl && !strstr(parl, "Task control:"), "parliament hides task ctrl");
  free(parl);
  setenv("CST_COLLABORATION", "legacy_workers", 1);

  cfg.tool_profile = CST_TOOLS_MINIMAL;
  char *min = cst_agent_build_prompt(&cfg, CST_PROTO_NATIVE_EOS, NULL);
  EXPECT(min && !strstr(min, "Background jobs finished"),
         "minimal omits job guidance");
  free(min);

  test_rmrf(dir);
  if (nfail) {
    fprintf(stderr, "%d prompt-contract failure(s)\n", nfail);
    return 1;
  }
  puts("test_prompt_contract: OK");
  return 0;
}
