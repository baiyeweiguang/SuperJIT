#ifndef SUPERJIT_H
#define SUPERJIT_H
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
#define SJ_ABI_VERSION 1
typedef struct sj_engine sj_engine;
/* One engine per host thread, one synchronous request at a time. Strings
 * passed to the callback are UTF-8 JSON. Output stays owned by the callback
 * and must remain valid until the next call on this engine. Nonzero means
 * an error, with an optional UTF-8 message in *out. */
typedef int (*sj_tool)(void* userdata, const char* args, size_t len,
                       const char** out, size_t* out_len);
unsigned sj_abi_version(void);
sj_engine* sj_create(const char* root, const char* allow);
int sj_register(sj_engine*, const char* name, unsigned arity, sj_tool,
                void* userdata);
int sj_preload(sj_engine*, const char* path);
/* 0 success, 1 task error with structured response, -1 API error.
 * *response belongs to engine until its next API call or destruction. */
int sj_request(sj_engine*, const char* json, size_t length,
               const char** response, size_t* response_length);
const char* sj_last_error(const sj_engine*);
void sj_destroy(sj_engine*);
#ifdef __cplusplus
}
#endif
#endif
