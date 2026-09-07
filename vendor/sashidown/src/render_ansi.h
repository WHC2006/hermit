#ifndef SASHIDOWN_RENDER_ANSI_H
#define SASHIDOWN_RENDER_ANSI_H

#include "sashidown.h"

/* Default: built-in colorful theme. */
int sashidown_render_ansi(sashidown_ctx_t *ctx, const char *input, size_t len);
/* Monochrome / attribute-only theme. */
int sashidown_render_ansi_plain(sashidown_ctx_t *ctx, const char *input, size_t len);

#endif
