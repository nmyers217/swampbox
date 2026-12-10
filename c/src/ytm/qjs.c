#include "ytm/qjs.h"

#include "quickjs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct sb_qjs {
    JSRuntime *rt;
    JSContext *ctx;
};

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap > 0) {
        snprintf(buf, cap, "%s", msg ? msg : "quickjs error");
    }
}

static void capture_exception(JSContext *ctx, char *err_buf, size_t err_cap) {
    JSValue exc = JS_GetException(ctx);
    size_t len = 0;
    const char *str = JS_ToCStringLen(ctx, &len, exc);
    if (str) {
        set_err(err_buf, err_cap, str);
        JS_FreeCString(ctx, str);
    } else {
        set_err(err_buf, err_cap, "unknown JS exception");
    }
    JS_FreeValue(ctx, exc);
}

sb_qjs_t *sb_qjs_new(size_t max_stack, size_t memory_limit, char *err_buf, size_t err_cap) {
    JSRuntime *rt = JS_NewRuntime();
    if (!rt) {
        set_err(err_buf, err_cap, "JS_NewRuntime failed");
        return NULL;
    }
    JS_SetMaxStackSize(rt, max_stack);
    JS_SetMemoryLimit(rt, memory_limit);

    JSContext *ctx = JS_NewContextRaw(rt);
    if (!ctx) {
        JS_FreeRuntime(rt);
        set_err(err_buf, err_cap, "JS_NewContextRaw failed");
        return NULL;
    }
    JS_AddIntrinsicBaseObjects(ctx);
    JS_AddIntrinsicDate(ctx);
    JS_AddIntrinsicEval(ctx);
    JS_AddIntrinsicRegExp(ctx);
    JS_AddIntrinsicJSON(ctx);
    JS_AddIntrinsicProxy(ctx);
    JS_AddIntrinsicMapSet(ctx);
    JS_AddIntrinsicTypedArrays(ctx);
    JS_AddIntrinsicPromise(ctx);
    JS_AddIntrinsicBigInt(ctx);

    sb_qjs_t *q = calloc(1, sizeof(*q));
    if (!q) {
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        set_err(err_buf, err_cap, "OOM");
        return NULL;
    }
    q->rt = rt;
    q->ctx = ctx;
    return q;
}

void sb_qjs_free(sb_qjs_t *q) {
    if (!q) return;
    if (q->ctx) JS_FreeContext(q->ctx);
    if (q->rt) JS_FreeRuntime(q->rt);
    free(q);
}

void sb_qjs_run_gc(sb_qjs_t *q) {
    if (q && q->rt) JS_RunGC(q->rt);
}

bool sb_qjs_compile_bytecode(sb_qjs_t *q, const char *name, const char *src, size_t src_len,
                             sb_buf_t *out_bc, char *err_buf, size_t err_cap) {
    if (!q || !src || !out_bc) return false;
    sb_buf_clear(out_bc);

    int eval_flags = JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY;
    JSValue obj = JS_Eval(q->ctx, src, src_len, name ? name : "<eval>", eval_flags);
    if (JS_IsException(obj)) {
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }

    size_t out_len = 0;
    int write_flags = JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_STRIP_SOURCE | JS_WRITE_OBJ_STRIP_DEBUG;
    uint8_t *bytes = JS_WriteObject(q->ctx, &out_len, obj, write_flags);
    JS_FreeValue(q->ctx, obj);
    if (!bytes) {
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }

    bool ok = sb_buf_append(out_bc, bytes, out_len);
    js_free(q->ctx, bytes);
    if (!ok) set_err(err_buf, err_cap, "OOM copying bytecode");
    return ok;
}

bool sb_qjs_eval_bytecode(sb_qjs_t *q, const uint8_t *bc, size_t bc_len,
                          char *err_buf, size_t err_cap) {
    if (!q || !bc || bc_len == 0) return false;
    JSValue obj = JS_ReadObject(q->ctx, bc, bc_len, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(obj)) {
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }
    JSValue res = JS_EvalFunction(q->ctx, obj);
    if (JS_IsException(res)) {
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }
    JS_FreeValue(q->ctx, res);
    return true;
}

bool sb_qjs_call_global_str(sb_qjs_t *q, const char *func_name, const char *arg, size_t arg_len,
                            sb_buf_t *out_str, char *err_buf, size_t err_cap) {
    if (!q || !func_name || !out_str) return false;
    sb_buf_clear(out_str);

    JSValue global = JS_GetGlobalObject(q->ctx);
    JSValue func = JS_GetPropertyStr(q->ctx, global, func_name);
    if (JS_IsException(func)) {
        JS_FreeValue(q->ctx, global);
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }

    JSValue js_arg = JS_NewStringLen(q->ctx, arg ? arg : "", arg_len);
    if (JS_IsException(js_arg)) {
        JS_FreeValue(q->ctx, func);
        JS_FreeValue(q->ctx, global);
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }

    JSValue argv[1] = { js_arg };
    JSValue res = JS_Call(q->ctx, func, global, 1, argv);
    JS_FreeValue(q->ctx, js_arg);
    JS_FreeValue(q->ctx, func);
    JS_FreeValue(q->ctx, global);

    if (JS_IsException(res)) {
        capture_exception(q->ctx, err_buf, err_cap);
        return false;
    }

    size_t len = 0;
    const char *cstr = JS_ToCStringLen(q->ctx, &len, res);
    if (!cstr) {
        JS_FreeValue(q->ctx, res);
        set_err(err_buf, err_cap, "JS_ToCStringLen failed");
        return false;
    }
    bool ok = sb_buf_append(out_str, cstr, len);
    JS_FreeCString(q->ctx, cstr);
    JS_FreeValue(q->ctx, res);
    if (!ok) set_err(err_buf, err_cap, "OOM copying JS result");
    return ok;
}
