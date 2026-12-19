// Exercise the real indirect call, including the optional typed jump table.
// A successful compiler return alone does not establish that the slot ran.
#define main unkernel_host_main
#include "unkernel_driver.c"
#undef main
#undef NDEBUG
#include <assert.h>

// These tiny Wasm fixtures use the kwemu signature (i64 x 4) -> i64.
// A table.set makes the table mutable, as it is in Unkernel.
#define HEADER 0, 'a', 's', 'm', 1, 0, 0, 0
#define SIGNATURE 0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e
// Two imports put the atomic callback at a nonzero ordinal.
#define IMPORTS 2, 11, 2, 0, 1, 'a', 0, 0, 0, 1, 'b', 0, 0
#define TABLE 4, 4, 1, 0x70, 0, 1, 5, 3, 1, 0, 1, 9, 7, 1, 0, 0x41, 0, 0x0b, 1, 2
#define FUNCTIONS \
    4, 0, 0x42, 7, 0x0b, /* original target returns 7 */ \
    15, 0, 0x20, 0, 0x20, 1, 0x20, 2, 0x20, 3, 0x41, 0, 0x11, 0, 0, 0x0b, /* call_indirect */ \
    8, 0, 0x41, 0, 0xd2, 2, 0x26, 0, 0x0b
static const uint8_t kernel[] = {
    HEADER, 1, 12, 2, SIGNATURE, 0x60, 0, 0, IMPORTS, 3, 4, 3, 0, 0, 1, TABLE, 10, 31, 3, FUNCTIONS
};
// Adding an f64 identity function makes the compiler emit a typed table.
static const uint8_t typed[] = {
    HEADER, 1, 17, 3, SIGNATURE, 0x60, 0, 0, 0x60, 1, 0x7c, 1, 0x7c,
    IMPORTS, 3, 5, 4, 0, 0, 1, 2, TABLE, 10, 36, 4, FUNCTIONS, 4, 0, 0x20, 0, 0x0b
};
#define REGION HEADER, 1, 9, 1, SIGNATURE, \
    2, 15, 1, 3, 'e','n','v', 6, 'm','e','m','o','r','y', 2, 0, 0, \
    3, 2, 1, 0, 7, 5, 1, 1, 'f', 0, 0, 10
static const uint8_t plus[] = {REGION, 9, 1, 7, 0, 0x20, 0, 0x20, 1, 0x7c, 0x0b};
static const uint8_t times[] = {REGION, 9, 1, 7, 0, 0x20, 0, 0x20, 1, 0x7e, 0x0b};
static const uint8_t load[] = {REGION, 10, 1, 8, 0, 0x20, 0, 0xa7, 0x29, 3, 0, 0x0b};
static const uint8_t grow[] = {REGION, 9, 1, 7, 0, 0x41, 1, 0x40, 0, 0xad, 0x0b};
static const uint8_t recurse[] = {
    REGION, 14, 1, 12, 0, 0x20, 0, 0x20, 1, 0x20, 2, 0x20, 3, 0x10, 0, 0x0b
};

static const uint8_t atomic_add[] = {
    REGION, 13, 1, 11, 0, 0x20, 0, 0xa7, 0x20, 1, 0xfe, 0x1f, 3, 0, 0x0b
};

static uint32_t test_atomic(void *arg, uint32_t f, const uint64_t *args, uint32_t np,
                            uint64_t *results, uint32_t nr) {
    CwJit *j = arg;
    assert(f == 1 && np == 4 && nr == 1);
    return us_atomic_call(NULL, j->mem, WASM_PAGE, args, results);
}

static void invoke(CwJit *j, uint64_t a, uint32_t trap, uint64_t value) {
    uint64_t args[4] = {a, 22, 0, 0}, result[8] = {0};
    uint32_t n = 8;
    assert(cw_jit_call(j, 3, args, 4, 0, result, &n) == trap);
    if (!trap) assert(n == 1 && result[0] == value);
}

static void check(const uint8_t *wasm, size_t size) {
    CwJit j;
    assert(!cw_jit_init(&j, VM_WORDS + KW_MAX_THUNKS, WASM_PAGE));
    j.vm_words = j.ctx->vm_words = VM_WORDS;
    cw_jit_set_host_fn(&j, test_atomic, &j);
    assert(!cw_jit_load(&j, wasm, size));
    assert(!cw_jit_compile(&j, wasm, size));
    assert(cw_jit_native(&j, 3));
    const CwJitImage *original = j.image;
    CwJitImage *img = malloc(sizeof *img);
    *img = *original;
    assert((img->typed_table != 0) == (wasm == typed));
    uint32_t *thunks = calloc(1, THUNKS_BYTES);
    uint32_t count = collect_thunks(&j, thunks);
    assert(count == 1);
    img->code = mmap(NULL, img->code_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(img->code != MAP_FAILED);
    memcpy(img->code, original->code, img->code_bytes);
    if (img->typed_table) {
        uint32_t saved = img->typed_table;
        img->typed_table = img->meta[CW_META_BYTES];
        assert(kw_patch_tables(img, img->code, img->meta[CW_META_BYTES], thunks, count));
        assert(!memcmp(img->code, original->code, img->code_bytes));
        img->typed_table = saved;
    }
    assert(!kw_patch_tables(img, img->code, img->meta[CW_META_BYTES], thunks, count));
    assert(!mprotect(img->code, img->code_bytes, PROT_READ | PROT_EXEC));
    j.image = img;
    KwJit *kw = kw_x86_create(&j, 0, thunks, count);
    assert(kw_host_jit_caps(kw));
    invoke(&j, 11, 0, 7);
#define INSTALL(app, rc) do { \
        memcpy(j.mem, app, sizeof(app)); \
        assert(kw_host_jit_compile(kw, 0, sizeof(app), 0, 0) == rc); \
    } while (0)
    INSTALL(plus, 0);
    invoke(&j, 11, 0, 33);
    INSTALL(grow, -1);
    INSTALL(recurse, -1);
    assert(kw_host_jit_compile(kw, WASM_PAGE, 1, 0, 0));
    assert(kw_host_jit_compile(kw, UINT64_MAX, 1, 0, 0));
    assert(kw_host_jit_compile(kw, 0, 1, UINT32_MAX, 0));
    invoke(&j, 11, 0, 33);
    INSTALL(times, 0);
    invoke(&j, 11, 0, 242);
    INSTALL(load, 0);
    put_u64(j.mem + 128, 56789);
    invoke(&j, 128, 0, 56789);
    invoke(&j, WASM_PAGE, 4, 0);
    invoke(&j, 128, 0, 56789);
    INSTALL(atomic_add, -1); // no atomic import when running a single-CPU kernel
    kw->atomic_import = 2; // a defined function cannot serve as the callback
    INSTALL(atomic_add, -1);
    kw->atomic_import = 1;
    uint64_t *sig = &j.vm[VM_FUNCS + 2 * kw->atomic_import + 1];
    uint64_t original_sig = *sig;
    *sig = 0;
    INSTALL(atomic_add, -1);
    *sig = original_sig;
    invoke(&j, 128, 0, 56789);
    INSTALL(atomic_add, 0);
    invoke(&j, 128, 0, 56789);
    assert(get_u64(j.mem + 128) == 56811);
    invoke(&j, 129, 4, 0);
    invoke(&j, WASM_PAGE, 4, 0);
    kw_host_jit_free(kw, 0);
    kw_host_jit_free(kw, 0);
    invoke(&j, 11, 0, 7);
    uint64_t compiled, failed;
    double ms;
    kw_jit_stats(kw, &compiled, &failed, &ms);
    assert(compiled == 4 && failed == 8);
    kw_jit_destroy(kw, 0);
    munmap(img->code, img->code_bytes);
    free(img);
    free(thunks);
    j.image = original;
    cw_jit_free(&j);
}

int main(void) {
    check(kernel, sizeof kernel);
    check(typed, sizeof typed);
    puts("kwemu x86-64 dispatch, replacement, atomics, traps and fallback passed");
    return 0;
}
