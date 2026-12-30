#include <stdio.h>
#include <string.h>

#include "sj.h"

static int lookup(void* context, const char* args, size_t n, const char** out,
                  size_t* size) {
  unsigned* calls = context;
  ++*calls;
  if (n != 18 || memcmp(args, "[9007199254740993]", n)) return 1;
  *out = "{\"found\":true,\"id\":9007199254740993}";
  *size = strlen(*out);
  return 0;
}

int main(void) {
  unsigned calls = 0;
  sj_engine* engine = sj_create(".", "");
  if (!engine || sj_register(engine, "lookup", 1, lookup, &calls)) return 1;
  const char* response;
  size_t n;
  const char* json =
      "{\"source\":\"return "
      "lookup(input.id)\",\"input\":{\"id\":9007199254740993}}";
  int rc = sj_request(engine, json, strlen(json), &response, &n);
  if (rc == 0) {
    fwrite(response, 1, n, stdout);
    putchar('\n');
    if (!strstr(response, "\"found\":true,\"id\":9007199254740993")) rc = 1;
  }
  sj_destroy(engine);
  return rc || calls != 1;
}
