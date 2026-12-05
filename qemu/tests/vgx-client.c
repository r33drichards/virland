/*
 * Host half of the IOSurface export test: plays the compositor.
 *
 * Asks QEMU (virtio-gpu-gl,iosurface-export=SOCK) to export a virtio-gpu
 * resource, looks the IOSurface up, checks the pattern vgx-guest draws and
 * optionally writes it to a PNG.
 *
 * Usage: vgx-client SOCK RES_ID [-n COUNT] [-f auto|none|always] [-o out.png]
 *
 * Build: clang -O2 -Wall -I../include vgx-client.c -o vgx-client \
 *          -framework IOSurface -framework CoreFoundation -framework CoreGraphics \
 *          -framework ImageIO -framework UniformTypeIdentifiers
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOSurface/IOSurfaceRef.h>
#include <ImageIO/ImageIO.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "hw/display/vgpu-iosurface-export.h"

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int xfer(int fd, struct vgx_request *rq, struct vgx_reply *rp)
{
    if (write(fd, rq, sizeof(*rq)) != sizeof(*rq)) {
        return -1;
    }
    size_t got = 0;
    while (got < sizeof(*rp)) {
        ssize_t r = read(fd, (char *)rp + got, sizeof(*rp) - got);
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    return rp->magic == VGX_MAGIC ? 0 : -1;
}

/* BGRA pixel at (x, y), y counted from the top row of the IOSurface */
static void px(IOSurfaceRef s, int x, int y, uint8_t out[4])
{
    const uint8_t *base = IOSurfaceGetBaseAddress(s);
    memcpy(out, base + (size_t)y * IOSurfaceGetBytesPerRow(s) + x * 4, 4);
}

static const char *classify(const uint8_t p[4])
{
    int b = p[0] > 128, g = p[1] > 128, r = p[2] > 128;
    if (r && g && b) return "white";
    if (r && !g && !b) return "red";
    if (!r && g && !b) return "green";
    if (!r && !g && b) return "blue";
    if (!r && !g && !b) return "black";
    return "other";
}

static int write_png(IOSurfaceRef s, const char *path)
{
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef bm = CGBitmapContextCreate(IOSurfaceGetBaseAddress(s),
                                            IOSurfaceGetWidth(s), IOSurfaceGetHeight(s), 8,
                                            IOSurfaceGetBytesPerRow(s), cs,
                                            kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(bm);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path,
                                                           strlen(path), false);
    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    CGImageDestinationAddImage(dst, img, NULL);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CFRelease(url);
    CGImageRelease(img);
    CGContextRelease(bm);
    CGColorSpaceRelease(cs);
    return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: vgx-client SOCK RES_ID [-n COUNT] [-f auto|none|always] [-o out.png]\n");
        return 2;
    }
    const char *sock = argv[1];
    uint32_t res = strtoul(argv[2], NULL, 0);
    int count = 1;
    uint32_t flip = VGX_FLIP_AUTO;
    const char *png = NULL;
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "-n")) count = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "-o")) png = argv[i + 1];
        else if (!strcmp(argv[i], "-f")) {
            flip = !strcmp(argv[i + 1], "none") ? VGX_FLIP_NONE
                 : !strcmp(argv[i + 1], "always") ? VGX_FLIP_ALWAYS : VGX_FLIP_AUTO;
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa = { .sun_family = AF_UNIX };
    strncpy(sa.sun_path, sock, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
        perror("connect");
        return 1;
    }

    struct vgx_request rq = { VGX_MAGIC, VGX_OP_EXPORT, res, flip };
    struct vgx_reply rp;
    IOSurfaceRef s = NULL;
    uint32_t first_id = 0;
    double rt_total = 0, rt_max = 0, copy_total = 0, copy_max = 0, rt_first = 0;
    for (int i = 0; i < count; i++) {
        double t0 = now_ms();
        if (xfer(fd, &rq, &rp)) {
            fprintf(stderr, "protocol error\n");
            return 1;
        }
        double rt = now_ms() - t0;
        if (rp.status) {
            fprintf(stderr, "export of res %u failed: %s\n", res, strerror(rp.status));
            return 1;
        }
        if (i == 0) {
            first_id = rp.iosurface_id;
            rt_first = rt;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            s = IOSurfaceLookup(rp.iosurface_id);
#pragma clang diagnostic pop
            if (!s) {
                fprintf(stderr, "IOSurfaceLookup(%u) failed\n", rp.iosurface_id);
                return 1;
            }
            printf("res %u -> IOSurface %u, %ux%u, created=%u, first round trip %.2f ms (copy %.2f ms)\n",
                   res, rp.iosurface_id, rp.width, rp.height, rp.created, rt, rp.copy_us / 1e3);
        } else {
            rt_total += rt;
            copy_total += rp.copy_us / 1e3;
            if (rt > rt_max) rt_max = rt;
            if (rp.copy_us / 1e3 > copy_max) copy_max = rp.copy_us / 1e3;
            if (rp.iosurface_id != first_id || rp.created) {
                printf("note: export %d got IOSurface %u created=%u\n", i, rp.iosurface_id, rp.created);
            }
        }
    }
    if (count > 1) {
        printf("repeat exports: %d, round trip avg %.2f ms max %.2f ms, copy avg %.2f ms max %.2f ms\n",
               count - 1, rt_total / (count - 1), rt_max, copy_total / (count - 1), copy_max);
    }
    (void)rt_first;

    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    int w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    struct { const char *name, *want; int x, y; } probes[] = {
        { "top-left", "red", w / 4, h / 4 },
        { "top-right", "green", 3 * w / 4, h / 4 },
        { "bottom-left", "blue", w / 4, 3 * h / 4 },
        { "bottom-right", "white", 3 * w / 4, 3 * h / 4 },
    };
    int ok = 1;
    for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        uint8_t p[4];
        px(s, probes[i].x, probes[i].y, p);
        const char *got = classify(p);
        int match = !strcmp(got, probes[i].want);
        ok &= match;
        printf("  %-12s BGRA %3u %3u %3u %3u -> %-5s (want %s)%s\n", probes[i].name,
               p[0], p[1], p[2], p[3], got, probes[i].want, match ? "" : "  MISMATCH");
    }
    uint8_t m[4];
    px(s, 2, 2, m);
    printf("  frame marker grey level %u\n", m[2]);
    if (png) {
        printf("  %s %s\n", write_png(s, png) ? "failed to write" : "wrote", png);
    }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    printf("%s\n", ok ? "PATTERN OK" : "PATTERN MISMATCH");
    CFRelease(s);
    close(fd);
    return ok ? 0 : 3;
}
