/* Build-time helper: write the shell's placeholder launcher icon.
 *
 * The forge replaces this file's bytes in a forged APK, so the placeholder
 * only has to be a valid PNG at the path the manifest names. Generating it
 * here (rather than committing a binary) keeps the shell build reproducible
 * from source.
 */
#include "cst_forge.h"

#include <stdio.h>

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s <seed> <out.png>\n", argv[0]);
    return 2;
  }
  cst_fbuf_t png;
  cst_fbuf_init(&png);
  if (cst_forge_icon_png(&png, argv[1], 192) != 0) {
    fprintf(stderr, "icon failed\n");
    return 1;
  }
  FILE *f = fopen(argv[2], "wb");
  if (!f) {
    perror(argv[2]);
    cst_fbuf_free(&png);
    return 1;
  }
  size_t put = fwrite(png.p, 1, png.len, f);
  size_t len = png.len;
  int bad = fclose(f) != 0;
  cst_fbuf_free(&png);
  return (bad || put != len) ? 1 : 0;
}
