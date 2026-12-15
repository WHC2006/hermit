/* LLM transport dispatcher: providers.toml api_style → backend. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "cst_agent.h"
#include "cst_models.h"
#include "llm_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static atomic_int g_trace_seq;

void cst_llm_trace_reset(void) { atomic_store(&g_trace_seq, 0); }

int cst_llm_trace_next(void) { return atomic_fetch_add(&g_trace_seq, 1); }

char *cst_llm_build_body(const cst_llm_request_t *req) {
  if (!req)
    return NULL;
  if (req->proto_style == CST_PROTO_ANTHROPIC_MESSAGES)
    return cst_llm_anthropic_build_body(req);
  /* gemini-native and unknown fall through to openai only when callers
   * force it; agent_loop refuses unsupported styles before streaming. */
  return cst_llm_openai_build_body(req);
}

int cst_llm_chat_stream(const cst_llm_request_t *req, char *err,
                        size_t err_sz) {
  char dummy[8];
  if (!err || !err_sz) {
    err = dummy;
    err_sz = sizeof(dummy);
  }
  err[0] = 0;
  if (!req) {
    snprintf(err, err_sz, "bad request");
    return -1;
  }
  if (req->proto_style == CST_PROTO_ANTHROPIC_MESSAGES)
    return cst_llm_anthropic_chat_stream(req, err, err_sz);
  if (req->proto_style == CST_PROTO_GEMINI_NATIVE) {
    snprintf(err, err_sz,
             "api_style=gemini-native is not implemented yet "
             "(use a gemini openai-compat preset, or wait for that slice)");
    return -1;
  }
  if (req->proto_style == CST_PROTO_UNKNOWN) {
    snprintf(err, err_sz, "unknown api_style on request");
    return -1;
  }
  return cst_llm_openai_chat_stream(req, err, err_sz);
}
