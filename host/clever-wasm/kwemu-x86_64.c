/* Included by the x86-64 Unkernel driver. Compile independent memory32
 * regions using the same compiler as the kernel. Each vCPU owns its
 * targets. The code cache contains no process addresses. */
enum {
    KW_CAP_AVAILABLE = 1, KW_CAP_MEM32 = 2,
    KW_MAX_MODULE = 65536,
    /* src/vm_layout.clvr, in 64-bit words */
    KW_MAX_SLOT = 16384, KW_CODE = 167968,
    KW_FUNCTIONS = 2, KW_GLOBALS = 3, KW_LENGTH = 10, KW_IMPORTS = 15
};

static int kw_patch_tables(const CwJitImage *img, uint8_t *text, size_t used, const uint32_t *funcs, uint32_t count) {
    uint32_t tables[2] = {img->meta[CW_META_FUNCTAB], img->typed_table};
    /* Check both tables before modifying either. On a layout mismatch
     * the host can still use the untouched kernel and interpret regions. */
    if (!tables[0] || count > KW_MAX_THUNKS) return -1;
    for (unsigned n = 0; n < 2 && tables[n]; ++n) {
        for (uint32_t k = 0; k < count; ++k) {
            size_t off = tables[n] + 8ull * funcs[k];
            if (funcs[k] >= CW_JIT_MAX_FUNCS || funcs[k] >= img->meta[CW_META_NFUNCS] ||
                img->meta[CW_META_ENTRY(funcs[k])] >= used || off + 8 > used || text[off] != 0xe9 ||
                (int64_t)off + 5 + (int32_t)get_u32(text + off + 1) != img->meta[CW_META_ENTRY(funcs[k])]) return -1;
        }
    }
    for (unsigned n = 0; n < 2 && tables[n]; ++n) {
        for (uint32_t k = 0; k < count; ++k) {
            size_t off = tables[n] + 8ull * funcs[k];
            /* Each call_indirect slot is an 8-byte jump. r15 = CwJitCtx. */
            uint32_t disp = (CW_JIT_CTX_WORDS + VM_WORDS + k) * 8;
            uint8_t jump[] = {0x41, 0xff, 0xa7, 0, 0, 0, 0, 0x90}; /* jmp [r15+disp32] */
            memcpy(jump + 3, &disp, sizeof disp);
            memcpy(text + off, jump, sizeof jump);
        }
    }
    return 0;
}

struct KwJit {
    CwJit *j;
    const uint32_t *funcs;
    uint64_t *targets;
    uint32_t count, caps, len, atomic_import, entry;
    uint16_t owner[KW_MAX_THUNKS], by_slot[KW_MAX_SLOT];
    size_t live;
    uint64_t compiled, failed;
    double elapsed;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int job, rc;
    uint64_t *vm;
    CwJitImage *image;
    uint8_t module[KW_MAX_MODULE];
};

/* The region borrows the kernel's context and linear memory. Restrict it
 * to kwemu's four-i64 -> i64 ABI, without table calls, globals or a start
 * function. The regular loader validates the complete Wasm bytecode. */
static int kw_check_module(const uint8_t *p, size_t len) {
    static const uint8_t type[] = {0x60, 4, 0x7e, 0x7e, 0x7e, 0x7e, 1, 0x7e};
    static const uint8_t memory[] = {1, 3, 'e','n','v', 6, 'm','e','m','o','r','y', 2, 0, 0};
    const uint8_t *end = p + len;
    if (len < 8) return 0;
    p += 8;
    unsigned seen = 0;
    while (p < end) {
        uint32_t id = *p++, size;
        if (!leb32(&p, end, &size) || size > (size_t)(end - p) || id > 10 || (seen & (1u << id))) return 0;
        seen |= 1u << id;
        switch (id) {
        case 1:
            if (size < 1 + sizeof type || (p[0] != 1 && p[0] != 2) || memcmp(p + 1, type, sizeof type)) return 0;
            break;
        case 2:
            if (size != sizeof memory || memcmp(p, memory, size)) return 0;
            break;
        case 3: if (size != 2 || p[0] != 1 || p[1] != 0) return 0; break;
        case 6: if (size != 1 || p[0]) return 0; break;
        case 7: if (size != 5 || memcmp(p, "\x01\x01" "f\0\0", 5)) return 0; break;
        case 10: break;
        default: return 0;
        }
        p += size;
    }
    /* Type, import, function and code sections are required. */
    const unsigned required = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 10);
    return (seen & required) == required;
}

/* src/vm_layout.clvr. Reject guest-supplied calls, growth, and access to
 * global state. A second validation pass allows only the generated calls
 * to atomic wrappers and the kernel's atomic import. */
static int kw_check_code(const uint64_t *vm, uint32_t entry) {
    if (vm[KW_GLOBALS] || vm[KW_IMPORTS] != entry || vm[KW_FUNCTIONS] <= entry ||
        (!entry && vm[KW_FUNCTIONS] != 1) || vm[KW_LENGTH] > (CW_JIT_DEFAULT_VM_WORDS - KW_CODE) / 2) return -1;
    int atomic = 0;
    for (size_t i = 0; i < vm[KW_LENGTH]; ++i) {
        uint64_t inst = vm[KW_CODE + 2 * i];
        uint8_t op = (uint8_t)inst;
        if (entry && op == 0x10) {
            uint64_t target = vm[KW_CODE + 2 * i + 1];
            if (target == entry - 1 || (target > entry && target < vm[KW_FUNCTIONS])) continue;
        }
        if (!entry && op == 0xe9) {
            uint16_t sub = (uint16_t)(inst >> 8);
            /* Permit fences and scalar memory operations, excluding wait and notify. */
            if (sub != 3 && (sub < 16 || sub > 0x4e)) return -1;
            atomic = 1;
            continue;
        }
        if (op <= 0x05 || (op >= 0x0b && op <= 0x0f) || (op >= 0x1a && op <= 0x1c) ||
            (op >= 0x20 && op <= 0x22) || (op >= 0x28 && op <= 0x3e) || (op >= 0x41 && op <= 0xc4)) continue;
        /* Lowered jump, conditional jump, function end and saturated conversions. */
        if (op == 0xf0 || op == 0xf1 || (op >= 0xf4 && op <= 0xfc)) continue;
        return -1;
    }
    return atomic;
}

static int kw_build(KwJit *kw) {
    uint8_t empty = 0;
    size_t len = kw->len;
    uint64_t *vm = kw->vm;
    if (!kw_check_module(kw->module, len) ||
        clever_wasm_load(kw->module, len, vm, CW_JIT_DEFAULT_VM_WORDS, &empty, 0)) return -1;
    int atomic = kw_check_code(vm, 0);
    if (atomic < 0) return -1;
    uint8_t *lowered = NULL;
    kw->entry = 0;
    if (atomic) {
        /* h_call looks up the import in the kernel's VM, so both modules
         * must agree on the import ordinal and the four-i64 signature. */
        uint32_t f = kw->atomic_import;
        if (f >= kw->j->vm[KW_IMPORTS] || f >= MAX_IMPORTS || !kw_signature(kw->j, f) ||
            us_lower_region(kw->module, len, f, &lowered, &len)) return -1;
        kw->entry = kw->atomic_import + 1;
        if (clever_wasm_load(lowered, len, vm, CW_JIT_DEFAULT_VM_WORDS, &empty, 0) ||
            kw_check_code(vm, kw->entry)) {
            free(lowered);
            return -1;
        }
    }
    CwJitImage *img = kw->image;
    int rc = cw_jit_image_build(img, lowered ? lowered : kw->module, len, vm, CW_JIT_DEFAULT_VM_WORDS);
    free(lowered);
    if (rc) return -1;
    /* Never run a region's interpreter fallback with the kernel's VM. */
    if (kw->live + img->code_bytes > CODE_MAP_BYTES || img->meta[CW_META_NFUNCS] != vm[KW_FUNCTIONS]) goto reject;
    for (uint32_t f = kw->entry; f < vm[KW_FUNCTIONS]; f++) {
        if (!(img->meta[CW_META_FLAGS(f)] & CW_FLAG_NATIVE) || img->meta[CW_META_ENTRY(f)] >= img->code_bytes)
            goto reject;
    }
    return 0;
reject:
    cw_jit_image_free(img);
    return -1;
}

/* The module compiler needs a larger stack than a kernel fiber provides. */
static void *kw_worker(void *arg) {
    KwJit *kw = arg;
    pthread_mutex_lock(&kw->lock);
    for (;;) {
        while (!kw->job) pthread_cond_wait(&kw->cond, &kw->lock);
        if (kw->job < 0) break;
        kw->rc = kw_build(kw);
        kw->job = 0;
        pthread_cond_signal(&kw->cond);
    }
    pthread_mutex_unlock(&kw->lock);
    return NULL;
}

static KwJit *kw_x86_create(CwJit *j, int disabled, const uint32_t *funcs, uint32_t count) {
    if (count > KW_MAX_THUNKS || j->image->meta[CW_META_NFUNCS] > CW_JIT_MAX_FUNCS) return NULL;
    KwJit *kw = calloc(1, sizeof *kw);
    if (!kw) return NULL;
    kw->j = j;
    kw->atomic_import = NO_FUNC;
    kw->count = count;
    kw->funcs = funcs;
    kw->targets = j->vm + VM_WORDS;
    for (uint32_t k = 0; k < count; ++k) {
        if (funcs[k] >= j->image->meta[CW_META_NFUNCS] ||
            j->image->meta[CW_META_ENTRY(funcs[k])] >= j->image->meta[CW_META_BYTES]) { free(kw); return NULL; }
        kw->targets[k] = (uintptr_t)(j->image->code + j->image->meta[CW_META_ENTRY(funcs[k])]);
    }
    if (disabled || !count || j->vm[VM_TABLE_LEN] > KW_MAX_SLOT) return kw;
    const char *caps = getenv("CW_KWEMU_JIT_CAPS");
    const uint32_t supported = KW_CAP_AVAILABLE | KW_CAP_MEM32;
    if (caps && (strtoul(caps, NULL, 0) & supported) != supported) return kw;
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return kw;
    void *probe = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (probe == MAP_FAILED) return kw;
    int denied = mprotect(probe, page, PROT_READ | PROT_EXEC);
    munmap(probe, page);
    if (denied) return kw;
    kw->vm = calloc(CW_JIT_DEFAULT_VM_WORDS, sizeof(uint64_t));
    kw->image = calloc(1, sizeof *kw->image);
    j->guest = calloc(count, sizeof *j->guest);
    if (!kw->vm || !kw->image || !j->guest) return kw;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return kw;
    if (!pthread_attr_setstacksize(&attr, 64u << 20) && !pthread_mutex_init(&kw->lock, NULL)) {
        if (!pthread_cond_init(&kw->cond, NULL)) {
            if (!pthread_create(&kw->thread, &attr, kw_worker, kw)) {
                j->guest_count = count;
                kw->caps = supported;
            } else pthread_cond_destroy(&kw->cond);
        }
        if (!kw->caps) pthread_mutex_destroy(&kw->lock);
    }
    pthread_attr_destroy(&attr);
    return kw;
}

static uint32_t kw_host_jit_caps(const KwJit *kw) { return kw ? kw->caps : 0; }

static void kw_host_jit_free(KwJit *kw, uint32_t slot) {
    if (!kw || slot >= KW_MAX_SLOT || !kw->by_slot[slot]) return;
    uint32_t k = kw->by_slot[slot] - 1;
    const CwJitImage *img = kw->j->image;
    kw->targets[k] = (uintptr_t)(img->code + img->meta[CW_META_ENTRY(kw->funcs[k])]);
    CwGuestCode *code = &kw->j->guest[k];
    kw->live -= code->bytes;
    munmap((void *)code->base, code->bytes);
    *code = (CwGuestCode){0};
    kw->by_slot[slot] = kw->owner[k] = 0;
}

static int kw_host_jit_compile(KwJit *kw, uint64_t ptr, uint64_t len, uint32_t slot, uint32_t flags) {
    (void)flags;
    if (!kw || !kw->caps) return -1;
    CwJit *j = kw->j;
    uint64_t limit = j->ctx->reserved[0];
    if (!len || len > KW_MAX_MODULE || ptr > limit || len > limit - ptr ||
        slot >= KW_MAX_SLOT || slot >= j->vm[VM_TABLE_LEN]) goto decline;
    uint64_t f = j->vm[VM_TABLE + slot];
    if (f >= j->image->meta[CW_META_NFUNCS]) goto decline;
    const uint16_t *index = (const uint16_t *)(const void *)(kw->funcs + KW_MAX_THUNKS);
    uint32_t k = (uint32_t)index[f] - 1;
    if (k >= kw->count || kw->funcs[k] != f || (kw->owner[k] && kw->owner[k] != slot + 1) ||
        (kw->by_slot[slot] && kw->by_slot[slot] != k + 1)) goto decline;
    double t = now_ms();
    pthread_mutex_lock(&kw->lock);
    memcpy(kw->module, j->mem + ptr, len);
    kw->len = (uint32_t)len;
    kw->job = 1;
    pthread_cond_signal(&kw->cond);
    while (kw->job) pthread_cond_wait(&kw->cond, &kw->lock);
    pthread_mutex_unlock(&kw->lock);
    kw->elapsed += now_ms() - t;
    if (kw->rc) goto decline;
    kw_host_jit_free(kw, slot);
    CwJitImage *img = kw->image;
    kw->by_slot[slot] = k + 1;
    kw->owner[k] = slot + 1;
    kw->live += img->code_bytes;
    j->guest[k] = (CwGuestCode){(uintptr_t)img->code, img->code_bytes};
    kw->targets[k] = (uintptr_t)(img->code + img->meta[CW_META_ENTRY(kw->entry)]);
    img->code = NULL;
    kw->compiled++;
    return 0;
decline:
    kw->failed++;
    return -1;
}

static void kw_jit_stats(const KwJit *kw, uint64_t *compiled, uint64_t *failed, double *ms) {
    *compiled = kw ? kw->compiled : 0;
    *failed = kw ? kw->failed : 0;
    *ms = kw ? kw->elapsed : 0;
}

static void kw_jit_destroy(KwJit *kw, int report) {
    (void)report;
    if (!kw) return;
    if (kw->caps) {
        pthread_mutex_lock(&kw->lock);
        kw->job = -1;
        pthread_cond_signal(&kw->cond);
        pthread_mutex_unlock(&kw->lock);
        pthread_join(kw->thread, NULL);
        pthread_cond_destroy(&kw->cond);
        pthread_mutex_destroy(&kw->lock);
    }
    for (uint32_t slot = 0; slot < KW_MAX_SLOT; slot++) kw_host_jit_free(kw, slot);
    free(kw->j->guest);
    kw->j->guest = NULL;
    kw->j->guest_count = 0;
    free(kw->image);
    free(kw->vm);
    free(kw);
}
