#ifndef SB_YTM_QJS_H
#define SB_YTM_QJS_H

#include "core/buf.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct sb_qjs sb_qjs_t;

sb_qjs_t *sb_qjs_new(size_t max_stack, size_t memory_limit, char *err_buf, size_t err_cap);
void sb_qjs_free(sb_qjs_t *q);
void sb_qjs_run_gc(sb_qjs_t *q);

/* Compile JS source to stripped QuickJS bytecode (does not execute). */
bool sb_qjs_compile_bytecode(sb_qjs_t *q, const char *name, const char *src, size_t src_len,
                             sb_buf_t *out_bc, char *err_buf, size_t err_cap);

/* Deserialize and execute a bytecode blob produced by sb_qjs_compile_bytecode. */
bool sb_qjs_eval_bytecode(sb_qjs_t *q, const uint8_t *bc, size_t bc_len,
                          char *err_buf, size_t err_cap);

/* Call globalThis[func_name](arg) and write string return value into out_str. */
bool sb_qjs_call_global_str(sb_qjs_t *q, const char *func_name, const char *arg, size_t arg_len,
                            sb_buf_t *out_str, char *err_buf, size_t err_cap);

#endif /* SB_YTM_QJS_H */
