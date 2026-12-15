#ifndef CST_MODELS_H
#define CST_MODELS_H

/* Model registry: what cst-agent knows about providers and models.
 *
 * Layers, highest first, merged field by field:
 *   1. <config>/providers.toml     user overrides / extra providers (TOML)
 *   2. <config>/models.json        legacy user overrides (JSON, still read)
 *   3. <config>/models-cache/<provider>.json   GET /models metadata, exact id
 *   4. built-in data (src/providers.toml, embedded at build time)
 * then defaults (128000 tokens, vision unknown). Model rules match the name
 * without its "vendor/" prefix, case-insensitively: a plain "match" is a
 * prefix, one with '*' is a glob, one with '/' is tested against the full
 * id. Within a layer the most specific rule (most literal characters) that
 * sets a field wins, so table order does not matter.
 *
 * Provider transport backend is providers.toml `api_style`
 * (openai-compat | anthropic-messages | gemini-native). openai-compat and
 * anthropic-messages are implemented; gemini-native parses/lists but refuses
 * at request time. Distinct from OpenAI wire dialect chat|responses (`api`).
 *
 * CST_CTX_TOKENS, CST_PRICE, CST_MODELS and CST_NO_CACHE_HINTS still
 * override everything. */

#include "cst_agent.h"

#ifdef __cplusplus
extern "C" {
#endif

/* LLM transport backend (providers.toml api_style). Not cst_api_style_t. */
typedef enum {
  CST_PROTO_OPENAI_COMPAT = 0,
  CST_PROTO_ANTHROPIC_MESSAGES = 1,
  CST_PROTO_GEMINI_NATIVE = 2,
  CST_PROTO_UNKNOWN = -1
} cst_proto_style_t;

typedef struct {
  long context;    /* tokens */
  int vision;      /* 1 takes images, 0 text only, -1 unknown */
  int cache_style; /* cst_cache_style_t */
  int reasoning;   /* takes OpenAI-style reasoning_effort */
  int api_style;   /* cst_api_style_t: which OpenAI wire to use */
  int has_price;
  cst_price_t price;
  /* Layers that supplied anything, highest first: "user+api+built-in",
   * "default", "env+built-in"... */
  char source[48];
} cst_model_info_t;

/* provider may be NULL: then every provider's fetched cache is searched. */
void cst_model_info(const char *provider, const char *model,
                    cst_model_info_t *out);
/* Short picker label: "1M · vision", "200K · text only", "128K". */
void cst_model_info_label(const cst_model_info_t *mi, char *out, size_t n);

/* One entry of GET /models, with the optional OpenRouter-style metadata. */
typedef struct {
  char id[128];
  long context;  /* 0 = not given */
  int vision;    /* -1 = not given */
  int has_price; /* prices in USD per 1M tokens */
  double miss, hit, write, out;
} cst_model_meta_t;

/* Like cst_llm_list_models, keeping context_length,
 * architecture.input_modalities (or modalities) and pricing when present. */
int cst_llm_list_models_meta(const char *api_base, const char *api_key,
                             cst_model_meta_t *out, int max_out, char *err,
                             size_t err_sz);

#define CST_MODELS_CACHE_TTL (24L * 3600)

/* Store a fetched list as <config>/models-cache/<provider>.json and use it
 * from now on. 0 / -1. */
int cst_models_cache_save(const char *provider, const char *api_base,
                          const cst_model_meta_t *list, int n);
/* The cached list for provider: count (up to max), or -1 when there is
 * none. *age_s gets the seconds since it was fetched. */
int cst_models_cache_load(const char *provider, cst_model_meta_t *out, int max,
                          long *age_s);

/* The "models" a provider entry lists (built-in or user file). */
int cst_provider_models(const cst_provider_t *p, char out[][128], int max);
/* Where a provider entry came from: "built-in" or "user". */
const char *cst_provider_source(const cst_provider_t *p);
/* Transport backend for a provider entry (default openai-compat). */
cst_proto_style_t cst_provider_proto_style(const cst_provider_t *p);
/* Canonical name: "openai-compat", "anthropic-messages", ... */
const char *cst_provider_proto_name(const cst_provider_t *p);
/* 1 when this build can talk to the provider (openai-compat or
 * anthropic-messages today; gemini-native next). */
int cst_provider_proto_supported(const cst_provider_t *p);
/* Fill err when the named provider's api_style is not implemented. 0 / -1. */
int cst_provider_proto_check(const char *provider, char *err, size_t err_sz);

/* Legacy JSON user file path (<config>/models.json; may not exist). */
int cst_models_user_path(char *out, size_t out_sz);
/* Preferred TOML user override path (<config>/providers.toml). */
int cst_providers_user_path(char *out, size_t out_sz);

/* Add or replace a provider in the legacy user JSON file and reload the
 * registry: this is how a provider the presets do not know becomes one.
 * name is 1-31 characters of letters, digits, '.', '_' or '-'; api_base is
 * required; key_env names the variable its key may come from; default_model
 * and models[] are what the model picker offers (a fetched /models list still
 * wins). An entry with a preset's name overrides that preset, everything else
 * in the file (model rules) is kept. New entries get api_style=openai-compat.
 * 0, or -1 with err filled. */
int cst_models_user_set_provider(const char *name, const char *api_base,
                                 const char *key_env,
                                 const char *default_model,
                                 const char *const *models, int nmodels,
                                 char *err, size_t err_sz);
/* Drop a provider from the user file (a preset of the same name stays).
 * 1 = removed, 0 = it was not there, -1 with err. */
int cst_models_user_drop_provider(const char *name, char *err, size_t err_sz);

/* Drop everything and read the built-in data, the user file and the caches
 * again. Provider pointers stay valid but may name another provider. */
void cst_models_reload(void);
/* Tests / tooling: load these documents instead of the built-in data and the
 * user files (NULL = none). Each blob may be TOML or JSON (auto-detected).
 * Caches still come from <config>. 0, or -1 with err. */
int cst_models_load(const char *builtin_text, const char *user_text, char *err,
                    size_t err_sz);
/* Same as cst_models_load (kept for existing tests). */
int cst_models_load_json(const char *builtin_json, const char *user_json,
                         char *err, size_t err_sz);
/* The embedded built-in providers.toml text. */
const char *cst_models_builtin(void);
/* Alias of cst_models_builtin (historical name; value is TOML). */
const char *cst_models_builtin_json(void);
/* Problems found while loading (bad user file...), or "". */
const char *cst_models_load_error(void);

#ifdef __cplusplus
}
#endif

#endif
