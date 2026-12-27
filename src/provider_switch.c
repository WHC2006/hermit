#include "cst_provider_switch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Prefer the preset default when it is live; else a TokenHub-friendly
 * shortlist; else the first activated id. */
static const char *pick_active_model(const char *prefer, char ids[][128],
                                     int n) {
  static const char *const fallbacks[] = {
      "hy4-preview", "hy3",           "deepseek-v4-flash",
      "deepseek-v4-pro", "deepseek-v3", "glm-5.3-flash",
      "kimi-k3",     "minimax-m2.7",  NULL};
  if (n <= 0)
    return NULL;
  if (prefer && prefer[0]) {
    for (int i = 0; i < n; i++)
      if (strcmp(ids[i], prefer) == 0)
        return ids[i];
  }
  for (int f = 0; fallbacks[f]; f++) {
    for (int i = 0; i < n; i++)
      if (strcmp(ids[i], fallbacks[f]) == 0)
        return ids[i];
    /* TokenHub sometimes prefixes vendor paths: deepseek/deepseek-flash */
    for (int i = 0; i < n; i++) {
      const char *slash = strrchr(ids[i], '/');
      if (slash && strcmp(slash + 1, fallbacks[f]) == 0)
        return ids[i];
    }
  }
  return ids[0];
}

static int id_in_list(char ids[][128], int n, const char *id) {
  if (!id || !id[0])
    return 0;
  for (int i = 0; i < n; i++)
    if (strcmp(ids[i], id) == 0)
      return 1;
  return 0;
}

/* After a live /models fetch: if cfg has no model, or it is not among the
 * activated ids, pick one and remember it. */
static void activate_model(cst_agent_config_t *cfg, const cst_provider_t *p,
                           char ids[][128], int n) {
  if (!cfg || n <= 0)
    return;
  if (id_in_list(ids, n, cfg->model))
    return;
  const char *prefer = (p && p->model[0]) ? p->model : NULL;
  const char *pick = pick_active_model(prefer, ids, n);
  if (!pick)
    return;
  snprintf(cfg->model, sizeof(cfg->model), "%s", pick);
  cst_settings_remember(cfg);
}

int cst_ps_fetch(const char *provider, const char *api_base, const char *key,
                 char ids[][128], int max, char *err, size_t err_sz) {
  cst_model_meta_t *m = calloc((size_t)(max > 0 ? max : 1), sizeof(*m));
  if (!m) {
    snprintf(err, err_sz, "out of memory");
    return -1;
  }
  int r = cst_llm_list_models_meta(api_base, key, m, max, err, err_sz);
  if (r >= 0)
    cst_models_cache_save(provider, api_base, m, r);
  for (int i = 0; i < r; i++)
    snprintf(ids[i], 128, "%s", m[i].id);
  free(m);
  return r;
}

int cst_ps_cached(const char *provider, char ids[][128], int max, int *fresh) {
  *fresh = 0;
  cst_model_meta_t *m = calloc((size_t)(max > 0 ? max : 1), sizeof(*m));
  if (!m)
    return -1;
  long age = 0;
  int n = cst_models_cache_load(provider, m, max, &age);
  for (int i = 0; i < n; i++)
    snprintf(ids[i], 128, "%s", m[i].id);
  free(m);
  *fresh = n > 0 && age >= 0 && age < CST_MODELS_CACHE_TTL;
  return n > 0 ? n : -1;
}

const char *cst_ps_base(const cst_agent_config_t *cfg, const char *provider) {
  if (cfg && strcmp(cfg->provider, provider) == 0)
    return cfg->api_base;
  const cst_provider_t *p = cst_provider_find(provider);
  return p ? p->api_base : "";
}

int cst_ps_effective_base(const char *provider, char *out, size_t out_sz) {
  if (!out || !out_sz)
    return 0;
  out[0] = 0;
  cst_settings_t s;
  if (provider && cst_settings_load(&s) == 0 &&
      cst_settings_base(&s, provider, out, out_sz))
    return 1;
  const cst_provider_t *p = provider ? cst_provider_find(provider) : NULL;
  if (p)
    snprintf(out, out_sz, "%s", p->api_base);
  return 0;
}

int cst_ps_models(const cst_agent_config_t *cfg, int refresh,
                  cst_ps_model_t *out, int max, int *api_rc, char *err,
                  size_t err_sz) {
  err[0] = 0;
  *api_rc = -1;
  char(*ids)[128] = calloc(CST_PS_MAX_MODELS, sizeof(*ids));
  if (!ids) {
    snprintf(err, err_sz, "out of memory");
    return 0;
  }
  int fresh = 0;
  int na = cst_ps_cached(cfg->provider, ids, CST_PS_MAX_MODELS, &fresh);
  *api_rc = na;
  if ((refresh || !fresh) && cfg->api_key[0]) {
    char(*got)[128] = calloc(CST_PS_MAX_MODELS, sizeof(*got));
    if (got) {
      int r = cst_ps_fetch(cfg->provider, cfg->api_base, cfg->api_key, got,
                           CST_PS_MAX_MODELS, err, err_sz);
      *api_rc = r;
      if (r >= 0) {
        memcpy(ids, got, (size_t)r * sizeof(*ids));
        na = r;
      }
      free(got);
    }
  }
  int n = 0;
  for (int i = 0; i < na && n < max; i++, n++) {
    snprintf(out[n].id, sizeof(out[n].id), "%s", ids[i]);
    out[n].api = 1;
    cst_model_info(cfg->provider, ids[i], &out[n].info);
  }
  /* WorkBuddy already probed its live catalog: show only that list, using
   * the built-in models as a fallback when the probe did not return one. */
  if (na > 0 && strcmp(cfg->provider, "workbuddy") == 0) {
    free(ids);
    return n;
  }
  char builtin[128][128];
  int nb = cst_models_list(cfg->model, builtin, 128);
  for (int i = 0; i < nb && n < max; i++) {
    int dup = 0;
    for (int k = 0; k < na && !dup; k++)
      dup = strcmp(ids[k], builtin[i]) == 0;
    if (dup)
      continue;
    memcpy(out[n].id, builtin[i], sizeof(out[n].id));
    out[n].id[sizeof(out[n].id) - 1] = 0;
    out[n].api = 0;
    cst_model_info(cfg->provider, builtin[i], &out[n].info);
    n++;
  }
  free(ids);
  return n;
}

int cst_ps_verify_save(const char *provider, const char *api_base,
                       const char *key, char ids[][128], int max, int *nids,
                       char *err, size_t err_sz) {
  err[0] = 0;
  char(*own)[128] = NULL;
  if (!ids) {
    own = calloc(CST_PS_MAX_MODELS, sizeof(*own));
    if (!own) {
      snprintf(err, err_sz, "out of memory");
      return CST_PS_UNVERIFIED | CST_PS_UNSAVED;
    }
    ids = own;
    max = CST_PS_MAX_MODELS;
  }
  int r = cst_ps_fetch(provider, api_base, key, ids, max, err, err_sz);
  free(own);
  if (nids)
    *nids = r;
  if (r == CST_MODELS_AUTH)
    return CST_MODELS_AUTH;
  int flags = r < 0 ? CST_PS_UNVERIFIED : 0;
  if (r >= 0)
    err[0] = 0;
  if (cst_creds_save(provider, key) != 0)
    flags |= CST_PS_UNSAVED;
  return flags;
}

void cst_ps_apply_provider(cst_agent_config_t *cfg, const cst_provider_t *p,
                           const char *key) {
  cst_settings_t s;
  cst_settings_load(&s);
  const char *model = cst_settings_model(&s, p->name);
  char saved_base[sizeof(cfg->api_base)];
  int have_saved =
      cst_settings_base(&s, p->name, saved_base, sizeof(saved_base));
  snprintf(cfg->provider, sizeof(cfg->provider), "%s", p->name);
  /* A base URL saved from the UI belongs to this provider and wins over the
   * preset. Without one, keep the caller's scheme and take the provider's
   * host and path (the browser demo's http-proxy case). */
  if (have_saved && !cfg->api_base_explicit) {
    snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", saved_base);
  } else {
    /* Keep the caller's scheme, take the provider's host and path.
     *
     * An explicit base that is plain http means "route me through a local
     * proxy and let it terminate TLS" -- what the browser demo does, because
     * the emulated guest has no TLS stack worth running. Pinning the whole
     * URL would be wrong: each provider has its own host and path, so a
     * switch must keep those and let only the scheme follow the configured
     * base. Pinning the URL instead sent every provider to whichever host
     * happened to be pinned. */
    int want_http = cfg->api_base_explicit &&
                    strncmp(cfg->api_base, "http://", 7) == 0;
    if (want_http && strncmp(p->api_base, "https://", 8) == 0)
      snprintf(cfg->api_base, sizeof(cfg->api_base), "http://%s",
               p->api_base + 8);
    else if (!cfg->api_base_explicit ||
             /* An http target needs no proxy, so a switch to it must move
              * the base too; before this, a pinned http base sent the request
              * to whichever server was pinned, whatever provider was
              * selected. */
             (want_http && strncmp(p->api_base, "http://", 7) == 0))
      snprintf(cfg->api_base, sizeof(cfg->api_base), "%s", p->api_base);
  }
  snprintf(cfg->model, sizeof(cfg->model), "%s", model ? model : p->model);
  snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
  cst_settings_remember(cfg);
}

int cst_ps_switch_provider(cst_agent_config_t *cfg, const char *name,
                           const char *key, char *err, size_t err_sz) {
  err[0] = 0;
  const cst_provider_t *p = name ? cst_provider_find(name) : NULL;
  if (!p) {
    snprintf(err, err_sz, "unknown provider '%.64s'", name ? name : "");
    return CST_PS_UNKNOWN;
  }
  if (cst_provider_proto_check(p->name, err, err_sz) != 0)
    return CST_PS_UNKNOWN;
  char k[512];
  int flags = 0;
  char(*ids)[128] = calloc(CST_PS_MAX_MODELS, sizeof(*ids));
  int nids = -1;
  if (key && key[0]) {
    snprintf(k, sizeof(k), "%s", key);
    char base[512];
    cst_ps_effective_base(p->name, base, sizeof(base));
    flags = cst_ps_verify_save(p->name, base, k, ids,
                               ids ? CST_PS_MAX_MODELS : 0, &nids, err,
                               err_sz);
    if (flags < 0) {
      memset(k, 0, sizeof(k));
      free(ids);
      return flags;
    }
  } else if (cst_creds_resolve(p->name, k, sizeof(k), NULL) != 0) {
    if (strcmp(cfg->provider, p->name) == 0 && cfg->api_key[0]) {
      /* The key was supplied for this run only (--api-key / session): a base
       * URL change on the same provider must not demand re-entering it. */
      snprintf(k, sizeof(k), "%s", cfg->api_key);
    } else {
      free(ids);
      snprintf(err, err_sz, "%s needs an API key", p->name);
      return CST_PS_NEED_KEY;
    }
  }
  cst_ps_apply_provider(cfg, p, k);
  memset(k, 0, sizeof(k));
  /* Always try to activate against a live (or cached) /models list so
   * TokenHub and similar gateways only expose models the key can call. */
  if (ids) {
    int fresh = 0;
    if (nids <= 0)
      nids = cst_ps_cached(p->name, ids, CST_PS_MAX_MODELS, &fresh);
    if (nids <= 0 || !fresh) {
      char e2[256];
      int r = cst_ps_fetch(p->name, cfg->api_base, cfg->api_key, ids,
                           CST_PS_MAX_MODELS, e2, sizeof(e2));
      if (r >= 0)
        nids = r;
    }
    activate_model(cfg, p, ids, nids > 0 ? nids : 0);
  }
  free(ids);
  return flags;
}

int cst_ps_set_key(cst_agent_config_t *cfg, const char *key, char *err,
                   size_t err_sz) {
  if (!key || !key[0]) {
    snprintf(err, err_sz, "empty key");
    return CST_PS_NEED_KEY;
  }
  char(*ids)[128] = calloc(CST_PS_MAX_MODELS, sizeof(*ids));
  int nids = -1;
  int r = cst_ps_verify_save(cfg->provider, cfg->api_base, key, ids,
                             ids ? CST_PS_MAX_MODELS : 0, &nids, err, err_sz);
  if (r >= 0) {
    snprintf(cfg->api_key, sizeof(cfg->api_key), "%s", key);
    if (ids && nids > 0) {
      const cst_provider_t *p = cst_provider_find(cfg->provider);
      activate_model(cfg, p, ids, nids);
    }
  }
  free(ids);
  return r;
}
