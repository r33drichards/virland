/*
 * Guest half of the IOSurface export test.
 *
 * Renders a known pattern with virgl into a GBM surface (the same kind of
 * buffer a Wayland EGL client hands to its compositor), then prints the
 * virtio-gpu resource id of the front buffer, i.e. what the guest proxy
 * would forward to the host compositor:
 *
 *     RES <res_id> <width> <height> <frame>
 *
 * Pattern (top-left origin, as a compositor would show it):
 *     top-left red, top-right green, bottom-left blue, bottom-right white,
 *     plus an 8x8 marker in the very top-left corner whose grey level
 *     encodes the frame number (frame % 256).
 *
 * Usage: vgx-guest [-s] [-w W] [-h H] [-n FRAMES] [-i INTERVAL_MS]
 *   -s  allocate with GBM_BO_USE_SCANOUT (-> VIRGL_BIND_SCANOUT, which UTM's
 *       virglrenderer backs with a native MTLTexture)
 *
 * Build: gcc -O2 -Wall vgx-guest.c -o vgx-guest -lEGL -lGLESv2 -l:libgbm.so.1
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <drm/drm.h>
#include <drm/virtgpu_drm.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

/* libgbm-dev is not installed in the guest: declare what we use */
struct gbm_device;
struct gbm_surface;
struct gbm_bo;
union gbm_bo_handle { void *ptr; int32_t s32; uint32_t u32; int64_t s64; uint64_t u64; };
struct gbm_device *gbm_create_device(int fd);
struct gbm_surface *gbm_surface_create(struct gbm_device *, uint32_t w, uint32_t h,
                                       uint32_t format, uint32_t flags);
struct gbm_bo *gbm_surface_lock_front_buffer(struct gbm_surface *);
void gbm_surface_release_buffer(struct gbm_surface *, struct gbm_bo *);
union gbm_bo_handle gbm_bo_get_handle(struct gbm_bo *);
#define GBM_BO_USE_SCANOUT   (1 << 0)
#define GBM_BO_USE_RENDERING (1 << 2)
#define GBM_FORMAT_ARGB8888  0x34325241

static void die(const char *m) { fprintf(stderr, "vgx-guest: %s\n", m); exit(1); }

static int H_; /* surface height */

static void quad(int x, int y, int w, int h, float r, float g, float b)
{
    /* x,y in top-left-origin pixels; GL window coords are bottom-left */
    glScissor(x, H_ - y - h, w, h);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}

int main(int argc, char **argv)
{
    int W = 1280, H = 800, frames = 1, interval_ms = 0, scanout = 0, opt;
    while ((opt = getopt(argc, argv, "sw:h:n:i:")) != -1) {
        switch (opt) {
        case 's': scanout = 1; break;
        case 'w': W = atoi(optarg); break;
        case 'h': H = atoi(optarg); break;
        case 'n': frames = atoi(optarg); break;
        case 'i': interval_ms = atoi(optarg); break;
        default: die("usage: vgx-guest [-s] [-w W] [-h H] [-n FRAMES] [-i INTERVAL_MS]");
        }
    }
    H_ = H;

    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("open renderD128");
    struct gbm_device *gbm = gbm_create_device(fd);
    if (!gbm) die("gbm_create_device");

    PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (void *)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gpd(EGL_PLATFORM_GBM_KHR, gbm, NULL);
    if (!eglInitialize(dpy, NULL, NULL)) die("eglInitialize");
    eglBindAPI(EGL_OPENGL_ES_API);

    EGLint cattr[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                       EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                       EGL_NONE };
    EGLConfig cfgs[64], cfg = NULL;
    EGLint n = 0;
    eglChooseConfig(dpy, cattr, cfgs, 64, &n);
    for (int i = 0; i < n; i++) {
        EGLint vid;
        eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid);
        if ((uint32_t)vid == GBM_FORMAT_ARGB8888) { cfg = cfgs[i]; break; }
    }
    if (!cfg) die("no ARGB8888 EGL config");

    struct gbm_surface *gs = gbm_surface_create(gbm, W, H, GBM_FORMAT_ARGB8888,
                                                GBM_BO_USE_RENDERING | (scanout ? GBM_BO_USE_SCANOUT : 0));
    if (!gs) die("gbm_surface_create");
    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
    EGLint ctxattr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxattr);
    if (surf == EGL_NO_SURFACE || !ctx || !eglMakeCurrent(dpy, surf, surf, ctx)) die("EGL surface/context");
    fprintf(stderr, "vgx-guest: %s, %dx%d%s\n", glGetString(GL_RENDERER), W, H, scanout ? ", SCANOUT" : "");

    struct gbm_bo *held = NULL;
    for (int f = 0; f < frames; f++) {
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        quad(0, 0, W / 2, H / 2, 1, 0, 0);          /* top-left: red */
        quad(W / 2, 0, W - W / 2, H / 2, 0, 1, 0);  /* top-right: green */
        quad(0, H / 2, W / 2, H - H / 2, 0, 0, 1);  /* bottom-left: blue */
        quad(W / 2, H / 2, W - W / 2, H - H / 2, 1, 1, 1); /* bottom-right: white */
        float grey = (f % 256) / 255.0f;
        quad(0, 0, 8, 8, grey, grey, grey);         /* frame marker */
        glFinish();                                  /* rendering done on the host GPU */
        if (!eglSwapBuffers(dpy, surf)) die("eglSwapBuffers");

        struct gbm_bo *bo = gbm_surface_lock_front_buffer(gs);
        if (!bo) die("lock_front_buffer");
        struct drm_virtgpu_resource_info ri = { .bo_handle = gbm_bo_get_handle(bo).u32 };
        if (ioctl(fd, DRM_IOCTL_VIRTGPU_RESOURCE_INFO, &ri)) die("RESOURCE_INFO");
        /* belt and braces: the buffer's fence, as the proxy would wait on it */
        struct drm_virtgpu_3d_wait w = { .handle = ri.bo_handle };
        ioctl(fd, DRM_IOCTL_VIRTGPU_WAIT, &w);
        printf("RES %u %d %d %d\n", ri.res_handle, W, H, f);
        fflush(stdout);
        if (held) gbm_surface_release_buffer(gs, held);
        held = bo;   /* keep the presented buffer out of reuse, like a compositor would */
        if (interval_ms) usleep(interval_ms * 1000);
    }
    /* keep the last buffer alive until stdin closes / we are killed */
    char buf[16];
    while (read(0, buf, sizeof buf) > 0) {}
    pause();
    return 0;
}
