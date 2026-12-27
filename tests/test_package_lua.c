/* Embedded Lua 5.4 package runtime: sandbox, host API permission checks,
 * resource limits, tools/hooks/commands/prompts/modes contributions. */
#define _POSIX_C_SOURCE 200809L

#include "cJSON.h"
#include "cst_modes.h"
#include "cst_pkg.h"
#include "cst_plugins.h"
#include "cst_tools.h"
#include "os_compat.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cst_test_util.h"

static int nfail;
#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg);            \
      nfail++;                                                                 \
    }                                                                          \
  } while (0)

static void put_file(const char *root, const char *rel, const char *data) {
  char p[4096];
  os_mkdir_p(root, 0755);
  snprintf(p, sizeof(p), "%s/%s", root, rel);
  for (char *q = p + strlen(root) + 1; *q; q++) {
    if (*q == '/') {
      *q = 0;
      os_mkdir_p(p, 0755);
      *q = '/';
    }
  }
  FILE *f = fopen(p, "wb");
  CHECK(f != NULL, "write fixture");
  if (f) {
    fwrite(data, 1, strlen(data), f);
    fclose(f);
  }
}

static const char *kLuaScript =
    "function greet(args)\n"
    "  return 'Hello, ' .. tostring(args and args.name or 'world') .. '!'\n"
    "end\n"
    "function sandbox(args)\n"
    "  return table.concat({tostring(os), tostring(io), tostring(package),\n"
    "    tostring(debug), tostring(load), tostring(dofile),\n"
    "    tostring(loadfile), tostring(require)}, '|')\n"
    "end\n"
    "function spin(args)\n"
    "  while true do end\n"
    "  return 'no'\n"
    "end\n"
    "function recursion(args)\n"
    "  local function f(n) return f(n + 1) + 1 end\n"
    "  return tostring(f(1))\n"
    "end\n"
    "function fsprobe(args)\n"
    "  local ok, err = pcall(function() return hermit.fs.read('x.txt') end)\n"
    "  return tostring(ok) .. ':' .. tostring(err)\n"
    "end\n"
    "function procprobe(args)\n"
    "  local ok, err = pcall(function() return hermit.proc.exec('echo hi') end)\n"
    "  return tostring(ok) .. ':' .. tostring(err)\n"
    "end\n"
    "function hook(args)\n"
    "  return { action = 'allow' }\n"
    "end\n"
    "function after_answer_hook(args)\n"
    "  if args.hook == 'after_answer' and args.step == 3 and\n"
    "     args.tool_calls == 0 and args.has_tool_history == true then\n"
    "    return { retry = 'keep going: ' .. args.text, effort = 'high',\n"
    "             shadow = true }\n"
    "  end\n"
    "  return nil\n"
    "end\n"
    "function cmd(args)\n"
    "  return 'cmd-ok'\n"
    "end\n";

static const char *kLuaManifest =
    "{\n"
    "  \"format\": \"hermit-package/1\",\n"
    "  \"id\": \"com.test.lua\",\n"
    "  \"name\": \"Lua Test\",\n"
    "  \"version\": \"0.1.0\",\n"
    "  \"runtime\": {\"engine\": \"lua\", \"api_version\": 1,\n"
    "    \"entry\": \"scripts/main.lua\", \"timeout_ms\": 2000,\n"
    "    \"memory_mb\": 16, \"instruction_budget\": 200000},\n"
    "  \"permissions\": [],\n"
    "  \"contributes\": {\n"
    "    \"tools\": [\n"
    "      {\"name\": \"lua_greet\", \"description\": \"greet\",\n"
    "       \"parameters\": {\"type\": \"object\",\n"
    "         \"properties\": {\"name\": {\"type\": \"string\"}}},\n"
    "       \"perm\": \"read\", \"handler\": \"scripts/main.lua:greet\"},\n"
    "      {\"name\": \"lua_sandbox\", \"description\": \"sandbox probe\",\n"
    "       \"handler\": \"scripts/main.lua:sandbox\"},\n"
    "      {\"name\": \"lua_spin\", \"description\": \"infinite loop\",\n"
    "       \"handler\": \"scripts/main.lua:spin\"},\n"
    "      {\"name\": \"lua_recursion\", \"description\": \"deep recursion\",\n"
    "       \"handler\": \"scripts/main.lua:recursion\"},\n"
    "      {\"name\": \"lua_fsprobe\", \"description\": \"fs permission\",\n"
    "       \"handler\": \"scripts/main.lua:fsprobe\"},\n"
    "      {\"name\": \"lua_procprobe\", \"description\": \"proc permission\",\n"
    "       \"handler\": \"scripts/main.lua:procprobe\"}\n"
    "    ],\n"
    "    \"hooks\": [{\"event\": \"before_tool\",\n"
    "      \"handler\": \"scripts/main.lua:hook\"},\n"
    "      {\"event\": \"after_answer\",\n"
    "      \"handler\": \"scripts/main.lua:after_answer_hook\"}],\n"
    "    \"commands\": [{\"name\": \"lua-cmd\", \"description\": \"d\",\n"
    "      \"handler\": \"scripts/main.lua:cmd\"}],\n"
    "    \"prompts\": [{\"id\": \"lp\", \"text\": \"LUA-PROMPT\",\n"
    "      \"mode\": \"lua-mode\", \"order\": 5}],\n"
    "    \"modes\": [{\"id\": \"lua-mode\", \"label\": \"Lua Mode\",\n"
    "      \"prompt\": \"Lua mode for {{workspace}}\", \"max_steps\": 12,\n"
    "      \"tools_allow\": \"read_file,lua_greet\"}]\n"
    "  }\n"
    "}\n";

static int run_tool(const char *name, const char *args, char **out,
                    int *exit_code) {
  ctl_tool_call_t call;
  memset(&call, 0, sizeof(call));
  if (cst_tool_call_from_native(&call, "1", name, args) != 0)
    return -1;
  cst_tool_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  cst_tool_result_t r;
  memset(&r, 0, sizeof(r));
  int rc = cst_tool_run(&ctx, &call, &r);
  cst_tool_call_clear(&call);
  *out = r.out ? strdup(r.out) : strdup("");
  if (exit_code)
    *exit_code = r.exit_code;
  free(r.out);
  return rc;
}

int main(void) {
  char tmp[1024], src[1200], pkg[1200], cfg[1200], ws[1200];
  CHECK(test_tmpdir(tmp, sizeof(tmp), "lpkg") == 0, "tmpdir");
  snprintf(cfg, sizeof(cfg), "%s/config", tmp);
  snprintf(ws, sizeof(ws), "%s/ws", tmp);
  os_mkdir_p(cfg, 0755);
  os_mkdir_p(ws, 0755);
  setenv("HERMIT_CONFIG_DIR", cfg, 1);
  snprintf(src, sizeof(src), "%s/src", tmp);
  snprintf(pkg, sizeof(pkg), "%s/lua.hmpk", tmp);
  put_file(src, "hmpk.json", kLuaManifest);
  put_file(src, "scripts/main.lua", kLuaScript);
  put_file(src, "skills/luas/SKILL.md", "# Lua Skill\n\nDoes lua things.\n");

  char err[CST_PKG_ERR_LEN] = "";
  CHECK(cst_pkg_build_dir(src, pkg, err, sizeof(err)) == 0, err);
  CHECK(cst_pkg_install_file(pkg, NULL, 1, err, sizeof(err)) == 0, err);
  cst_packages_load(ws, 0);

  const cst_tool_def_t *def = cst_tool_find("lua_greet");
  CHECK(def != NULL, "package tool registered");
  CHECK(def && def->owner && strstr(def->owner, "com.test.lua"),
        "tool owner recorded");

  char *out = NULL;
  int code = 99;
  CHECK(run_tool("lua_greet", "{\"name\":\"Lua\"}", &out, &code) == 0, "greet rc");
  CHECK(out && strcmp(out, "Hello, Lua!") == 0, out ? out : "null");
  free(out);

  /* sandbox globals stripped */
  out = NULL;
  CHECK(run_tool("lua_sandbox", "{}", &out, &code) == 0, "sandbox probe rc");
  CHECK(out &&
            strcmp(out, "nil|nil|nil|nil|nil|nil|nil|nil") == 0,
        out ? out : "null");
  free(out);

  /* unrestricted fs/proc calls are refused by default permissions */
  out = NULL;
  run_tool("lua_fsprobe", "{}", &out, &code);
  CHECK(out && strncmp(out, "false:", 6) == 0, out ? out : "null");
  free(out);
  out = NULL;
  run_tool("lua_procprobe", "{}", &out, &code);
  CHECK(out && strncmp(out, "false:", 6) == 0, out ? out : "null");
  free(out);

  /* instruction budget stops an infinite loop promptly */
  out = NULL;
  int rc = run_tool("lua_spin", "{}", &out, &code);
  CHECK(rc != 0, "infinite loop fails");
  CHECK(out && strstr(out, "instruction budget"), out ? out : "null");
  free(out);

  /* deep recursion is caught as a Lua error, not a crash */
  out = NULL;
  rc = run_tool("lua_recursion", "{}", &out, &code);
  CHECK(rc != 0, "deep recursion fails safely");
  free(out);

  /* mode + prompt + hook + command contributions */
  const cst_mode_info_t *mi = cst_modes_find("lua-mode");
  CHECK(mi && strcmp(mi->label, "Lua Mode") == 0 && mi->max_steps == 12,
        "mode registered");
  CHECK(mi && !cst_modes_tool_allowed(mi, "run_shell"), "mode tool deny");
  char *pb = cst_pkg_prompt_blocks("lua-mode", 0);
  CHECK(pb && strstr(pb, "LUA-PROMPT"), "prompt block");
  free(pb);
  CHECK(cst_pkg_prompt_blocks("coding", 0) == NULL, "mode filter");
  CHECK(cst_pkg_hooks_armed(CST_PLUGIN_HOOK_BEFORE_TOOL) != 0,
        "before_tool armed");
  cst_plugin_hook_in_t in;
  memset(&in, 0, sizeof(in));
  in.workspace = ws;
  in.tool = "lua_greet";
  in.args = "{}";
  cst_plugin_hook_out_t ho;
  memset(&ho, 0, sizeof(ho));
  CHECK(cst_pkg_hooks_run(CST_PLUGIN_HOOK_BEFORE_TOOL, &in, &ho) >= 1,
        "package hook ran");
  CHECK(!ho.deny, "hook allowed");
  cst_plugin_hook_out_free(&ho);
  CHECK(cst_pkg_hooks_armed(CST_PLUGIN_HOOK_AFTER_ANSWER) != 0,
        "after_answer armed");
  cst_plugin_hook_in_t ain;
  memset(&ain, 0, sizeof(ain));
  ain.workspace = ws;
  ain.output = "I cannot do that";
  ain.text = "solve it";
  ain.turn = 1;
  ain.step = 3;
  ain.tool_calls = 0;
  ain.has_tool_history = 1;
  cst_plugin_hook_out_t aho;
  memset(&aho, 0, sizeof(aho));
  CHECK(cst_pkg_hooks_run(CST_PLUGIN_HOOK_AFTER_ANSWER, &ain, &aho) >= 1,
        "package after_answer hook ran");
  CHECK(aho.retry && strcmp(aho.retry, "keep going: solve it") == 0,
        "after_answer retry parsed");
  CHECK(aho.effort && strcmp(aho.effort, "high") == 0,
        "after_answer effort parsed");
  CHECK(aho.shadow == 1, "after_answer shadow parsed");
  cst_plugin_hook_out_free(&aho);
  const char *pid = NULL, *cname = NULL, *cdesc = NULL;
  CHECK(cst_pkg_command_count() == 1, "command count");
  CHECK(cst_pkg_command_at(0, &pid, &cname, &cdesc) == 1, "command at");
  char *cout = NULL;
  char cerr[240] = "";
  CHECK(cst_pkg_run_command(pid, cname, 0, NULL, &cout, cerr, sizeof(cerr)) ==
            0,
        cerr);
  CHECK(cout && strcmp(cout, "cmd-ok") == 0, "command output");
  free(cout);

  /* reload clears and rebuilds state deterministically */
  cst_pkg_reload();
  CHECK(cst_tool_find("lua_greet") != NULL, "tool after reload");
  out = NULL;
  CHECK(run_tool("lua_greet", "{\"name\":\"Again\"}", &out, &code) == 0,
        "greet after reload");
  CHECK(out && strcmp(out, "Hello, Again!") == 0, "greet output after reload");
  free(out);

  /* unknown runtime engine reported, not silently downgraded */
  const char *badm =
      "{\"format\":\"hermit-package/1\",\"id\":\"com.test.badeng\","
      "\"name\":\"Bad\",\"version\":\"1.0.0\","
      "\"runtime\":{\"engine\":\"quickjs\",\"entry\":\"scripts/x.js\"},"
      "\"contributes\":{\"tools\":[{\"name\":\"bad_tool\","
      "\"handler\":\"scripts/x.js:f\"}]}}";
  char bsrc[1200], bpkg[1200];
  snprintf(bsrc, sizeof(bsrc), "%s/badsrc", tmp);
  snprintf(bpkg, sizeof(bpkg), "%s/bad.hmpk", tmp);
  put_file(bsrc, "hmpk.json", badm);
  put_file(bsrc, "scripts/x.js", "export function f(){return 1}");
  CHECK(cst_pkg_build_dir(bsrc, bpkg, err, sizeof(err)) == 0, err);
  CHECK(cst_pkg_install_file(bpkg, NULL, 1, err, sizeof(err)) == 0, err);
  cst_pkg_reload();
  char *gj = cst_pkg_get_json("com.test.badeng", err, sizeof(err));
  CHECK(gj && strstr(gj, "runtime engine is not available"),
        gj ? gj : "null");
  free(gj);
  CHECK(cst_tool_find("bad_tool") == NULL, "bad engine tool not registered");

  cst_packages_unload();
  test_rmrf(tmp);
  if (nfail) {
    fprintf(stderr, "%d failure(s)\n", nfail);
    return 1;
  }
  printf("test_package_lua: ok\n");
  return 0;
}
