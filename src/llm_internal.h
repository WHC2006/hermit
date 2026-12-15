/* Internal LLM transport backends. Public entry points live in llm.c. */
#ifndef CST_LLM_INTERNAL_H
#define CST_LLM_INTERNAL_H

#include "cst_agent.h"

char *cst_llm_openai_build_body(const cst_llm_request_t *req);
int cst_llm_openai_chat_stream(const cst_llm_request_t *req, char *err,
                               size_t err_sz);

char *cst_llm_anthropic_build_body(const cst_llm_request_t *req);
int cst_llm_anthropic_chat_stream(const cst_llm_request_t *req, char *err,
                                  size_t err_sz);

char *cst_llm_gemini_build_body(const cst_llm_request_t *req);
int cst_llm_gemini_chat_stream(const cst_llm_request_t *req, char *err,
                               size_t err_sz);

/* Shared RECORD/REPLAY sequence (llm.c). */
int cst_llm_trace_next(void);

#endif
