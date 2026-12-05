/*
 * virgl-fresh: checks that every frame a GL (Mesa virgl) client commits
 * reaches the compositor complete, without the client or the proxy waiting
 * for the GPU.
 *
 * Each frame first does deliberately heavy GPU work (blended full-window
 * quads), then writes its frame number into the top-left 8x8 block last:
 * R = frame % 256, G = (frame / 256) % 256. If the host copied a buffer
 * before the GPU had finished rendering it, that block would still hold an
 * older frame's number. Run virland-host with VGPU_VIRGL_PROBE=1; it logs the
 * block's color for every exported frame, which must read 0, 1, 2, ...
 *
 *   virgl-fresh [-n frames] [-l quads per frame] [-w size] [-u (no vsync)]
 */
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client-protocol.h"

static struct wl_compositor *compositor;
static struct xdg_wm_base *wm_base;
static int configured;

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t ver)
{
    if (!strcmp(iface, wl_compositor_interface.name)) {
        compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (!strcmp(iface, xdg_wm_base_interface.name)) {
        wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
    }
}

static void registry_remove(void *data, struct wl_registry *reg, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
    registry_global, registry_remove,
};

static void wm_ping(void *data, struct xdg_wm_base *b, uint32_t serial)
{
    xdg_wm_base_pong(b, serial);
}

static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xsurf_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    xdg_surface_ack_configure(s, serial);
    configured = 1;
}

static const struct xdg_surface_listener xsurf_listener = { xsurf_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h,
                          struct wl_array *states) {}
static void top_close(void *d, struct xdg_toplevel *t) { exit(0); }

static const struct xdg_toplevel_listener top_listener = {
    top_configure, top_close,
};

static GLuint compile(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    int frames = 600, quads = 200, size = 512, vsync = 1, opt;

    while ((opt = getopt(argc, argv, "n:l:w:u")) != -1) {
        switch (opt) {
        case 'n': frames = atoi(optarg); break;
        case 'l': quads = atoi(optarg); break;
        case 'w': size = atoi(optarg); break;
        case 'u': vsync = 0; break;
        default:
            fprintf(stderr, "usage: %s [-n frames] [-l quads] [-w size] [-u]\n", argv[0]);
            return 2;
        }
    }

    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) {
        fprintf(stderr, "cannot connect to the Wayland display\n");
        return 1;
    }
    struct wl_registry *reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!compositor || !wm_base) {
        fprintf(stderr, "compositor lacks wl_compositor/xdg_wm_base\n");
        return 1;
    }
    xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);

    struct wl_surface *surf = wl_compositor_create_surface(compositor);
    struct xdg_surface *xsurf = xdg_wm_base_get_xdg_surface(wm_base, surf);
    xdg_surface_add_listener(xsurf, &xsurf_listener, NULL);
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xsurf);
    xdg_toplevel_add_listener(top, &top_listener, NULL);
    xdg_toplevel_set_title(top, "virgl-fresh");
    wl_surface_commit(surf);
    while (!configured && wl_display_dispatch(dpy) >= 0) {}

    EGLDisplay edpy = eglGetDisplay((EGLNativeDisplayType)dpy);
    eglInitialize(edpy, NULL, NULL);
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_NONE,
    };
    EGLConfig cfg;
    EGLint n;
    if (!eglChooseConfig(edpy, cfg_attr, &cfg, 1, &n) || n < 1) {
        fprintf(stderr, "no EGL config\n");
        return 1;
    }
    const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(edpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    struct wl_egl_window *ewin = wl_egl_window_create(surf, size, size);
    EGLSurface esurf = eglCreateWindowSurface(edpy, cfg, (EGLNativeWindowType)ewin, NULL);
    eglMakeCurrent(edpy, esurf, esurf, ctx);
    eglSwapInterval(edpy, vsync);
    fprintf(stderr, "GL_RENDERER: %s\n", glGetString(GL_RENDERER));

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER,
        "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }"));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER,
        "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }"));
    glBindAttribLocation(prog, 0, "p");
    glLinkProgram(prog);
    glUseProgram(prog);
    GLint ucolor = glGetUniformLocation(prog, "c");
    static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);
    glViewport(0, 0, size, size);

    double t0 = now();
    for (int f = 0; f < frames; f++) {
        glDisable(GL_SCISSOR_TEST);
        glClearColor(0.1f, 0.1f, 0.3f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        /* heavy work the copy must not overtake */
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        for (int q = 0; q < quads; q++) {
            glUniform4f(ucolor, (q % 7) / 7.0f, (f % 5) / 5.0f, 0.5f, 0.02f);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        glDisable(GL_BLEND);
        /* frame number, written last, in the window's top-left 8x8 block */
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, size - 8, 8, 8);
        glClearColor((f % 256) / 255.0f, ((f / 256) % 256) / 255.0f, 1.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        eglSwapBuffers(edpy, esurf);
    }
    double dt = now() - t0;
    printf("%d frames in %.2f s (%.1f fps), %d quads/frame at %dx%d%s\n",
           frames, dt, frames / dt, quads, size, size, vsync ? "" : ", no vsync");

    eglMakeCurrent(edpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(edpy, esurf);
    wl_egl_window_destroy(ewin);
    eglTerminate(edpy);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(xsurf);
    wl_surface_destroy(surf);
    wl_display_disconnect(dpy);
    return 0;
}
