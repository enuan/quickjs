/*
 * Bytecode serialization under memory pressure (enuan/quickjs fork)
 *
 * Copyright (c) 2026 Enuan
 *
 * MIT license (see quickjs-sourcemap.c)
 *
 * Every allocation made by JS_WriteObject() and by JS_ReadObject() is made
 * to fail in turn, alone and together with all the following ones:
 *
 * - JS_WriteObject() must fail or return the same bytes as without
 *   failures, never a buffer with missing bytes;
 * - a module that JS_ReadObject() fails to read must not stay in the list
 *   of the loaded modules: the same module compiled from its source right
 *   after is the one that an import gets.
 */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "../quickjs.h"

static int failures;
static int checks;

#define CHECK(cond) do {                                                \
        checks++;                                                       \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            if (failures <= 10)                                         \
                fprintf(stderr, "%s:%d: CHECK failed: %s "              \
                        "(allocation %ld, following ones %s)\n",        \
                        __FILE__, __LINE__, #cond, fail_at,             \
                        fail_next ? "fail too" : "succeed");            \
        }                                                               \
    } while (0)

/* allocator failing on request */

static int armed;
static long alloc_count;
static long fail_at;
static int fail_next;

static int alloc_fails(void)
{
    long n;

    if (!armed)
        return 0;
    n = alloc_count++;
    return fail_next ? n >= fail_at : n == fail_at;
}

static void *test_malloc(JSMallocState *s, size_t size)
{
    if (alloc_fails())
        return NULL;
    return malloc(size);
}

static void test_free(JSMallocState *s, void *ptr)
{
    free(ptr);
}

static void *test_realloc(JSMallocState *s, void *ptr, size_t size)
{
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    if (alloc_fails())
        return NULL;
    return realloc(ptr, size);
}

static const JSMallocFunctions test_mf = {
    test_malloc, test_free, test_realloc, NULL,
};

/* fail only the allocation 'n' (all of them from 'n' if 'next' is set)
   until disarm(); n < 0: just count the allocations */
static void arm(long n, int next)
{
    alloc_count = 0;
    fail_at = n < 0 ? -1 : n;
    fail_next = n < 0 ? 0 : next;
    armed = 1;
}

static long disarm(void)
{
    armed = 0;
    return alloc_count;
}

static void free_exception(JSContext *ctx)
{
    JS_FreeValue(ctx, JS_GetException(ctx));
}

#define FUNC_COUNT 200

/* enough functions, strings and atoms to grow every buffer several times */
static char *make_source(int is_module)
{
    size_t size = 128 * FUNC_COUNT + 256, len = 0;
    char *src = malloc(size);
    int i;

    if (is_module) {
        len += snprintf(src + len, size - len,
                        "import { leaf } from 'leaf.mjs';\n"
                        "export * from 'leaf.mjs';\n"
                        "export const x = leaf + 1;\n");
    }
    for(i = 0; i < FUNC_COUNT; i++) {
        len += snprintf(src + len, size - len,
                        "%sfunction fn%d(a) { return 'str%d' + a.prop%d; }\n",
                        is_module ? "export " : "", i, i, i);
    }
    return src;
}

static void test_write(void)
{
    JSRuntime *rt = JS_NewRuntime2(&test_mf, NULL);
    JSContext *ctx = JS_NewContext(rt);
    char *src = make_source(0);
    JSValue val;
    uint8_t *ref, *buf;
    size_t ref_size, size;
    long count, n;
    int next;

    val = JS_Eval(ctx, src, strlen(src), "script.js",
                  JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(val));

    arm(-1, 0);
    ref = JS_WriteObject(ctx, &ref_size, val, JS_WRITE_OBJ_BYTECODE);
    count = disarm();
    CHECK(ref != NULL);
    CHECK(count > 10);

    for(next = 0; next < 2 && ref; next++) {
        for(n = 0; n < count; n++) {
            arm(n, next);
            buf = JS_WriteObject(ctx, &size, val, JS_WRITE_OBJ_BYTECODE);
            disarm();
            if (buf) {
                CHECK(size == ref_size && !memcmp(buf, ref, size));
                js_free(ctx, buf);
            } else {
                free_exception(ctx);
                checks++;
            }
        }
    }

    js_free(ctx, ref);
    JS_FreeValue(ctx, val);
    free(src);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

/* only 'leaf.mjs' can be loaded: an import of 'dep.mjs' has to find the
   module already compiled in the context */
static JSModuleDef *module_loader(JSContext *ctx, const char *name, void *opaque)
{
    static const char leaf[] = "export const leaf = 41; export const other = 7;";
    JSValue val;
    JSModuleDef *m;

    if (strcmp(name, "leaf.mjs")) {
        JS_ThrowReferenceError(ctx, "unexpected module '%s'", name);
        return NULL;
    }
    val = JS_Eval(ctx, leaf, strlen(leaf), name,
                  JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(val))
        return NULL;
    m = JS_VALUE_GET_PTR(val);
    JS_FreeValue(ctx, val);
    return m;
}

/* import 'dep.mjs' and use its exports */
static int import_dep(JSContext *ctx)
{
    static const char src[] =
        "import { x, other, fn7 } from 'dep.mjs';\n"
        "globalThis.result = x + other + fn7({ prop7: '!' }).length;\n";
    JSContext *ctx1;
    JSValue val, global;
    int32_t result = -1;

    val = JS_Eval(ctx, src, strlen(src), "main.mjs", JS_EVAL_TYPE_MODULE);
    if (JS_IsException(val)) {
        free_exception(ctx);
        return -1;
    }
    JS_FreeValue(ctx, val);
    while (JS_ExecutePendingJob(JS_GetRuntime(ctx), &ctx1) > 0)
        continue;
    global = JS_GetGlobalObject(ctx);
    val = JS_GetPropertyStr(ctx, global, "result");
    JS_ToInt32(ctx, &result, val);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, global);
    return result;
}

/* x + other + strlen("str7!") */
#define IMPORT_RESULT (42 + 7 + 5)

static void test_read_module(void)
{
    JSRuntime *rt = JS_NewRuntime2(&test_mf, NULL);
    JSContext *ctx = JS_NewContext(rt), *ctx1;
    char *src = make_source(1);
    JSValue val;
    uint8_t *buf;
    size_t size;
    long count, n;
    int next;

    JS_SetModuleLoaderFunc(rt, NULL, module_loader, NULL);
    val = JS_Eval(ctx, src, strlen(src), "dep.mjs",
                  JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    CHECK(!JS_IsException(val));
    buf = JS_WriteObject(ctx, &size, val, JS_WRITE_OBJ_BYTECODE);
    CHECK(buf != NULL);
    JS_FreeValue(ctx, val);

    /* without failures: the module that was read is the imported one */
    ctx1 = JS_NewContext(rt);
    arm(-1, 0);
    val = JS_ReadObject(ctx1, buf, size, JS_READ_OBJ_BYTECODE);
    count = disarm();
    CHECK(!JS_IsException(val));
    CHECK(count > 10);
    CHECK(JS_ResolveModule(ctx1, val) == 0);
    JS_FreeValue(ctx1, val);
    CHECK(import_dep(ctx1) == IMPORT_RESULT);
    JS_FreeContext(ctx1);

    for(next = 0; next < 2; next++) {
        for(n = 0; n < count; n++) {
            ctx1 = JS_NewContext(rt);
            arm(n, next);
            val = JS_ReadObject(ctx1, buf, size, JS_READ_OBJ_BYTECODE);
            disarm();
            CHECK(JS_IsException(val));
            free_exception(ctx1);
            /* the cycle collector visits the modules of the context */
            JS_RunGC(rt);
            val = JS_Eval(ctx1, src, strlen(src), "dep.mjs",
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            CHECK(!JS_IsException(val));
            JS_FreeValue(ctx1, val);
            CHECK(import_dep(ctx1) == IMPORT_RESULT);
            JS_FreeContext(ctx1);
        }
    }

    js_free(ctx, buf);
    free(src);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
}

int main(void)
{
    test_write();
    test_read_module();
    if (failures) {
        fprintf(stderr, "test_bytecode_oom: %d/%d checks failed\n",
                failures, checks);
        return 1;
    }
    printf("test_bytecode_oom: %d checks passed\n", checks);
    return 0;
}
