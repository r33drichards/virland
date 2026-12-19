// The same embedding boundary as upstream desktop/cleverbox_linux.c.
// Keep the kernel, vCPUs, block devices and code cache in a disposable process.
#define main unkernel_host_main
#include "unkernel_driver.c"
#undef main
#if defined(__linux__) && defined(__x86_64__)
#include <cpuid.h>
#endif

// The worker passes a duplex socket on fd 3, its instance lock on fd 4 and
// the already validated, read-only image on fd 5. All supported hosts are LE.
// A frame is a u32 byte length and its payload. Virtio-vsock packets start
// at 44 bytes, leaving shorter frames for the lifecycle protocol.
enum { LINK_FD = 3, IMAGE_FD = 5, MAX_PACKET = VS_HEADER + 65536 };
static const char *save_path;
static pthread_mutex_t output_lock = PTHREAD_MUTEX_INITIALIZER;

static void read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) _exit(EXIT_HOST); // The disk owner went away.
        len -= (size_t)n;
        p += n;
    }
}

static void frame(const void *header, uint32_t size, const void *data, uint32_t len) {
    uint32_t total = size + len;
    pthread_mutex_lock(&output_lock);
    if (write_all(LINK_FD, &total, sizeof total) || write_all(LINK_FD, header, size) ||
        write_all(LINK_FD, data, len)) _exit(EXIT_HOST);
    pthread_mutex_unlock(&output_lock);
}

static void device_ready(uint32_t cid, uint32_t max) {
    uint32_t device[] = {cid, max};
    frame(device, sizeof device, NULL, 0);
}

static void send_packet(const uint8_t *header, const uint8_t *data, uint32_t len) {
    if (len > MAX_PACKET - VS_HEADER) _exit(EXIT_HOST);
    frame(header, VS_HEADER, data, len);
}

static void *receive(void *arg) {
    Sandbox *sb = arg;
    for (;;) {
        uint32_t size;
        read_exact(LINK_FD, &size, sizeof size);
        if (!size) {
            snapshot_request(sb);
            continue;
        }
        if (size < VS_HEADER || size > MAX_PACKET) _exit(EXIT_HOST);
        Packet *p = malloc(sizeof *p + size);
        if (!p) _exit(EXIT_HOST);
        p->len = size;
        p->next = NULL;
        read_exact(LINK_FD, p->data, size);
        pthread_mutex_lock(&sb->vs_lock);
        if (sb->rx_tail) sb->rx_tail->next = p;
        else sb->rx_head = p;
        sb->rx_tail = p;
        pthread_mutex_unlock(&sb->vs_lock);
        raise_irq(sb, IRQ_VSOCK);
        wake_cpu0(sb);
    }
}

// Only the locked data disk is writable. Record its identity *at the park
// point*, after flushing it. devices_match checks this before any resume.
static int store_memory(Sandbox *sb) {
    Snapshot *s = &sb->snap;
    uint32_t i = sb->o->ndisks - 1;
    struct stat st;
    if (fsync(sb->dev.disk[i]) || fstat(sb->dev.disk[i], &st)) return -1;
    ((DevState *)(void *)s->dev)->disk_id[i] = disk_identity(st);
    s->h.dev_check = fnv1a(s->dev, s->h.dev_bytes);
    if (snapshot_write(s, save_path)) return -1;
    int fd = open(save_path, O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

static void on_note(Sandbox *sb, int what, int error) {
    if (what != NOTE_SNAPSHOT) return;
#if defined(__linux__)
    if (!error && !sb->o->no_kwemu_jit) {
        uint64_t compiled = 0, failed = 0;
        double ms = 0;
        for (uint32_t i = 0; i < sb->ncpus; i++) {
            uint64_t ok, bad;
            double elapsed;
            kw_jit_stats(sb->cpu[i].kw, &ok, &bad, &elapsed);
            compiled += ok;
            failed += bad;
            ms += elapsed;
        }
        fprintf(stderr, "clever-wasm: kwemu %llu compiled, %llu failed, %.1f ms\n",
                (unsigned long long)compiled, (unsigned long long)failed, ms);
    }
#endif
    uint8_t ok = !error && !store_memory(sb);
    if (!ok) log_err("snapshot failed: %d", error ? error : errno);
    frame(&ok, 1, NULL, 0);
    if (ok) {
        // Keep Linux parked until the worker has durably published the
        // manifest. On rejection the original machine may continue.
        uint8_t committed;
        read_exact(STDIN_FILENO, &committed, 1);
        if (committed) _exit(0);
    }
    snapshot_free(&sb->snap);
}

// One byte per read buffer. Only SEEK_DATA can rule out a whole buffer.
// A snapshot ends in device state, so even the final buffer contains data.
// On an unsupported filesystem the worker falls back to reading every byte.
static int snapshot_blocks(off_t stride) {
    struct stat st;
    if (stride < 4096 || fstat(STDIN_FILENO, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > (8LL << 30)) return 1;
    size_t count = (size_t)((st.st_size - 1) / stride) + 1;
    uint8_t *blocks = calloc(count, 1);
    if (!blocks) return 1;
    int rc = 1;
    for (off_t pos = 0; pos < st.st_size;) {
        off_t next = lseek(STDIN_FILENO, pos, SEEK_DATA);
        if (next < pos || next >= st.st_size) goto done;
        blocks[next / stride] = 1;
        pos = (next / stride + 1) * stride;
    }
    rc = write_all(STDOUT_FILENO, blocks, count);
done:
    free(blocks);
    return rc;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--snapshot-blocks"))
        return snapshot_blocks(strtoul(argv[2], NULL, 10));
    if (argc != 10) {
        log_err("launch with virland create NAME --runtime clever-wasm");
        return 2;
    }
    size_t kernel_size = strtoull(argv[1], NULL, 10);
    uint64_t root_offset = strtoull(argv[2], NULL, 10);
    uint32_t cpus = (uint32_t)strtoul(argv[3], NULL, 10);
    uint32_t mem = (uint32_t)strtoul(argv[4], NULL, 10);
    const char *append = argv[5], *data = argv[6], *cache = argv[7], *restore = argv[9];
    save_path = argv[8];
    struct stat image;
    if (!cpus || cpus > MAX_CPUS || mem < 32 || mem > 4095 || fstat(IMAGE_FD, &image) ||
        !S_ISREG(image.st_mode) || kernel_size < 8 || kernel_size > (size_t)image.st_size ||
        (root_offset && (root_offset <= kernel_size || root_offset >= (uint64_t)image.st_size))) return 2;

#if defined(__linux__) && defined(__x86_64__)
    // The kernel compiler emits these instructions even with guest JIT off.
    // Older Clang releases do not accept "lzcnt" in __builtin_cpu_supports.
    unsigned eax, ebx, ecx, edx;
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("bmi") ||
        !__builtin_cpu_supports("bmi2") || !__builtin_cpu_supports("popcnt") ||
        !__get_cpuid(0x80000001, &eax, &ebx, &ecx, &edx) || !(ecx & bit_LZCNT)) {
        log_err("the x86-64 kernel JIT requires AVX2, BMI1, BMI2, LZCNT and POPCNT. "
                "Use --runtime node on this host.");
        return EXIT_HOST;
    }
#endif
    us_thread_setup("main");
    Module m;
    if (module_open_size(&m, "/dev/fd/5", cpus > 1, cache, 0, kernel_size)) return EXIT_HOST;
    fprintf(stderr, "clever-wasm: %s cache, %.1f ms open, %.1f ms compile, %u/%u native\n",
            m.warm ? "warm" : "cold", m.open_ms, m.compile_ms, m.h.defined_native, m.h.defined);
    char cmdline[sizeof m.h.cmdline + 1024];
    if (snprintf(cmdline, sizeof cmdline, "%s%s %s", m.h.cmdline,
                 cpus > 1 ? " kw.smp=boot" : "", append) >= (int)sizeof cmdline || !m.initrd_len) return EXIT_HOST;
    Disk disks[2] = {0};
    RunOptions opts = {.prompt = "", .mem_mib = mem, .cpus = cpus, .cmdline = cmdline,
                       .initrd = m.initrd, .initrd_len = m.initrd_len, .net = 1, .disks = disks,
                       .vsock_init = device_ready, .vsock_send = send_packet, .note = on_note,
                       .exec_mode = "wasm"};
#if defined(__linux__)
    opts.no_kwemu_jit = !kw_requested();
#endif
    if (root_offset) {
        disks[opts.ndisks++] = (Disk){.fd = IMAGE_FD, .offset = root_offset,
            .size = (uint64_t)image.st_size - root_offset, .id = disk_identity(image)};
    }
    if (disk_open(data, &disks[opts.ndisks++])) return EXIT_HOST;
    Snapshot snap = {.fd = -1};
    if (*restore) {
        if (snapshot_open(&snap, restore, &m)) return EXIT_HOST;
        const char *why = devices_match(&snap, &opts);
        if (why || snap.h.cpus != cpus || snap.h.pages != mem * 16 || m.h.f_resume == NO_FUNC) {
            log_err("cannot resume: %s", why ? why : "incompatible kernel or settings");
            return EXIT_HOST;
        }
    }
    Sandbox sb;
    if (sandbox_create(&sb, &m, &opts, 0, *restore ? &snap : NULL)) {
        log_err("cannot create machine: %s", strerror(errno));
        return EXIT_HOST;
    }
#if defined(__linux__)
    const char *mode = opts.no_kwemu_jit ? "interpreter" :
        kw_host_jit_caps(sb.cpu[0].kw) ? "JIT" : "interpreter (JIT unavailable)";
    fprintf(stderr, "clever-wasm: kwemu %s\n", mode);
#endif
    pthread_t reader;
    if (pthread_create(&reader, NULL, receive, &sb)) return EXIT_HOST;
    if (*restore) device_ready(sb.vsock_cid, sb.vsock_rx_max);
    frame(NULL, 0, NULL, 0);
    // The worker consumes a verified checkpoint before the first guest
    // instruction can change its disk. EOF here means it may not run.
    uint8_t go;
    read_exact(STDIN_FILENO, &go, 1);
    if (!go) return EXIT_HOST;
    sandbox_run(&sb);
    if (sb.why[0]) log_err("%s", sb.why);
    return (int)sb.exit_code;
}
