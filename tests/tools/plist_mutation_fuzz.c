/* Mutation fuzzer for the vendored libplist (bplist/XML from AirPlay senders).
 * Build: gcc -g -fsanitize=address,undefined -Ivendor/libplist/include tests/tools/plist_mutation_fuzz.c \
 *   -Lvendor/libplist/lib/x86_64-linux-gnu -l:libplist-2.0.so.4 -Wl,-rpath,$PWD/vendor/libplist/lib/x86_64-linux-gnu -o plist_fuzz
 * Run:   ./plist_fuzz 300000   (see docs/security-review.md) */
#include <plist/plist.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
static uint64_t s = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void){ s ^= s<<13; s ^= s>>7; s ^= s<<17; return (uint32_t)s; }
int main(int argc, char** argv){
  long iters = argc > 1 ? atol(argv[1]) : 200000;
  /* Seed: a SETUP-like dictionary with nested array/data/int/string. */
  plist_t d = plist_new_dict(), a = plist_new_array(), st = plist_new_dict();
  plist_dict_set_item(st, "type", plist_new_uint(110));
  plist_dict_set_item(st, "streamConnectionID", plist_new_uint(0x1234567890ull));
  plist_dict_set_item(st, "shiv", plist_new_data("0123456789abcdef", 16));
  plist_array_append_item(a, st);
  plist_dict_set_item(d, "streams", a);
  plist_dict_set_item(d, "ekey", plist_new_data("ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey-ekey", 72));
  plist_dict_set_item(d, "deviceID", plist_new_string("AA:BB:CC:DD:EE:FF"));
  plist_dict_set_item(d, "name", plist_new_string("iPhone \xe2\x80\x99s"));
  plist_dict_set_item(d, "et", plist_new_real(32.5));
  plist_dict_set_item(d, "isScreenMirroringSession", plist_new_bool(1));
  char* bin = NULL; uint32_t blen = 0; plist_to_bin(d, &bin, &blen);
  char* xml = NULL; uint32_t xlen = 0; plist_to_xml(d, &xml, &xlen);
  plist_free(d);
  long ok = 0;
  for (long i = 0; i < iters; i++) {
    int isxml = (i & 3) == 0;
    const char* seed = isxml ? xml : bin; uint32_t n = isxml ? xlen : blen;
    uint32_t m = n + (rnd() % 16);
    unsigned char* buf = malloc(m);
    memcpy(buf, seed, n); for (uint32_t k = n; k < m; k++) buf[k] = rnd();
    int edits = 1 + rnd() % 8;
    for (int e = 0; e < edits; e++) {
      uint32_t at = rnd() % m;
      switch (rnd() % 4) {
        case 0: buf[at] = rnd(); break;
        case 1: buf[at] ^= 1u << (rnd() % 8); break;
        case 2: buf[at] = (rnd() & 1) ? 0xFF : 0x00; break;
        case 3: m = at ? at : 1; break; /* truncate */
      }
    }
    unsigned char* exact = malloc(m); memcpy(exact, buf, m); free(buf);
    plist_t p = NULL;
    if (isxml) plist_from_xml((const char*)exact, m, &p); else plist_from_bin((const char*)exact, m, &p);
    if (p) { ok++; char* o = NULL; uint32_t ol = 0; plist_to_xml(p, &o, &ol); free(o); plist_free(p); }
    free(exact);
  }
  printf("iterations=%ld parsed=%ld\n", iters, ok);
  free(bin); free(xml);
  return 0;
}
