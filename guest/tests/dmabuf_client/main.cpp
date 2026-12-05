#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

#include <drm/drm.h>
#include <wayland-client.h>

#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "protocol.h"
#include "xdg-shell-client-protocol.h"

namespace {

volatile std::sig_atomic_t g_quit = 0;

void on_signal(int) {
    g_quit = 1;
}

bool is_vgpu_drm(int fd) {
    char name[64] = {};
    drm_version ver{};
    ver.name_len = sizeof(name) - 1;
    ver.name = name;
    if (::ioctl(fd, DRM_IOCTL_VERSION, &ver) < 0) return false;
    return std::string(name) == VGPU_DRM_DRIVER_NAME;
}

int open_vgpu_drm(const std::string& override_path) {
    if (!override_path.empty()) {
        int fd = ::open(override_path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            std::cerr << "[dmabuf_client] open(" << override_path << ") failed: "
                      << std::strerror(errno) << "\n";
        }
        return fd;
    }

    DIR* dir = ::opendir("/dev/dri");
    if (!dir) return -1;
    std::vector<std::string> candidates;
    while (dirent* ent = ::readdir(dir)) {
        if (std::strncmp(ent->d_name, "renderD", 7) == 0) {
            candidates.push_back(std::string("/dev/dri/") + ent->d_name);
        }
    }
    ::closedir(dir);

    for (const auto& path : candidates) {
        int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        if (is_vgpu_drm(fd)) {
            std::cerr << "[dmabuf_client] using vgpu_drm render node: " << path << "\n";
            return fd;
        }
        ::close(fd);
    }
    return -1;
}

struct HostGpuBuffer {
    uint32_t gem_handle = 0;
    uint64_t host_resource_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    wl_buffer* wl_buf = nullptr;
    bool busy = false;
};

struct AppState {
    int drm_fd = -1;

    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    xdg_wm_base* wm_base = nullptr;
    zwp_linux_dmabuf_v1* dmabuf = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    wl_pointer* pointer = nullptr;

    wl_surface* surface = nullptr;
    xdg_surface* xdg_surf = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_callback* frame_cb = nullptr;

    int32_t width = 640;
    int32_t height = 480;
    int32_t pending_width = 0;
    int32_t pending_height = 0;
    bool needs_recreate = false;
    bool configured = false;
    bool running = true;

    uint32_t frame_index = 0;
    std::array<HostGpuBuffer, 2> buffers{};
};

void destroy_buffer(AppState& app, HostGpuBuffer& buf) {
    if (buf.wl_buf) {
        wl_buffer_destroy(buf.wl_buf);
        buf.wl_buf = nullptr;
    }
    if (buf.gem_handle != 0) {
        drm_gem_close close_req{buf.gem_handle, 0};
        ::ioctl(app.drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
        buf.gem_handle = 0;
    }
    buf.host_resource_id = 0;
    buf.busy = false;
}

void on_buffer_release(void* data, wl_buffer*) {
    auto* buf = static_cast<HostGpuBuffer*>(data);
    buf->busy = false;
}

const wl_buffer_listener kBufferListener = {
    .release = on_buffer_release,
};

bool create_host_gpu_buffer(AppState& app, HostGpuBuffer& buf, int32_t w, int32_t h) {
    destroy_buffer(app, buf);

    // 1. Allocate VGPU_BO_HOST_GPU GEM object (zero guest backing RAM)
    drm_vgpu_create_bo create{};
    create.flags = VGPU_BO_HOST_GPU;
    create.width = static_cast<uint32_t>(w);
    create.height = static_cast<uint32_t>(h);
    create.format = VGPU_FORMAT_XRGB8888;
    create.stride = static_cast<uint32_t>(w) * 4u;
    create.size = static_cast<uint64_t>(create.stride) * static_cast<uint64_t>(h);

    if (::ioctl(app.drm_fd, DRM_IOCTL_VGPU_CREATE_BO, &create) < 0) {
        std::cerr << "[dmabuf_client] DRM_IOCTL_VGPU_CREATE_BO failed: "
                  << std::strerror(errno) << "\n";
        return false;
    }

    // 2. Submit CMD_CREATE_RESOURCE to ivshmem ring so Host allocates MTLTexture
    drm_vgpu_submit_cmd submit{};
    submit.cmd.opcode = VGPU_CMD_CREATE_RESOURCE;
    submit.cmd.host_resource_id = create.host_resource_id;
    submit.cmd.payload.create_resource.width = create.width;
    submit.cmd.payload.create_resource.height = create.height;
    submit.cmd.payload.create_resource.format = create.format;
    submit.cmd.payload.create_resource.usage = 0;
    if (::ioctl(app.drm_fd, DRM_IOCTL_VGPU_SUBMIT_CMD, &submit) < 0) {
        std::cerr << "[dmabuf_client] SUBMIT_CMD(CREATE_RESOURCE) failed: "
                  << std::strerror(errno) << "\n";
        drm_gem_close close_req{create.handle, 0};
        ::ioctl(app.drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
        return false;
    }

    // 3. Export real Linux kernel dma-buf FD via DRM PRIME
    drm_prime_handle prime{};
    prime.handle = create.handle;
    prime.flags = DRM_CLOEXEC | DRM_RDWR;
    if (::ioctl(app.drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) < 0) {
        std::cerr << "[dmabuf_client] DRM_IOCTL_PRIME_HANDLE_TO_FD failed: "
                  << std::strerror(errno) << "\n";
        drm_gem_close close_req{create.handle, 0};
        ::ioctl(app.drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
        return false;
    }

    // 4. Import dma-buf FD into Wayland via zwp_linux_dmabuf_v1
    auto* params = zwp_linux_dmabuf_v1_create_params(app.dmabuf);
    zwp_linux_buffer_params_v1_add(params, prime.fd, 0, 0, create.stride, 0, 0);
    wl_buffer* wl_buf = zwp_linux_buffer_params_v1_create_immed(
        params, w, h, VGPU_FORMAT_XRGB8888, 0);
    zwp_linux_buffer_params_v1_destroy(params);
    ::close(prime.fd);

    if (!wl_buf) {
        std::cerr << "[dmabuf_client] zwp_linux_buffer_params_v1_create_immed failed\n";
        drm_gem_close close_req{create.handle, 0};
        ::ioctl(app.drm_fd, DRM_IOCTL_GEM_CLOSE, &close_req);
        return false;
    }

    buf.gem_handle = create.handle;
    buf.host_resource_id = create.host_resource_id;
    buf.width = create.width;
    buf.height = create.height;
    buf.stride = create.stride;
    buf.wl_buf = wl_buf;
    buf.busy = false;
    wl_buffer_add_listener(wl_buf, &kBufferListener, &buf);

    std::cerr << "[dmabuf_client] created HOST_GPU dma-buf BO handle=" << buf.gem_handle
              << " host_resource_id=" << buf.host_resource_id
              << " (" << w << "x" << h << ")\n";
    return true;
}

bool recreate_buffers(AppState& app) {
    for (auto& b : app.buffers) {
        if (!create_host_gpu_buffer(app, b, app.width, app.height)) {
            return false;
        }
    }
    app.needs_recreate = false;
    return true;
}

void render_next_frame(AppState& app);

void on_frame_done(void* data, wl_callback* cb, uint32_t) {
    auto* app = static_cast<AppState*>(data);
    wl_callback_destroy(cb);
    app->frame_cb = nullptr;
    if (app->running && !g_quit) {
        render_next_frame(*app);
    }
}

const wl_callback_listener kFrameListener = {
    .done = on_frame_done,
};

void render_next_frame(AppState& app) {
    if (app.needs_recreate) {
        if (!recreate_buffers(app)) {
            app.running = false;
            return;
        }
    }

    HostGpuBuffer* target = nullptr;
    for (auto& b : app.buffers) {
        if (!b.busy && b.wl_buf) {
            target = &b;
            break;
        }
    }
    if (!target) {
        target = &app.buffers[app.frame_index % app.buffers.size()];
    }

    // Submit CMD_RENDER_TEST_PATTERN to ivshmem ring (zero pixel bytes transferred!)
    drm_vgpu_submit_cmd submit{};
    submit.submit_flags = VGPU_SUBMIT_ALLOC_FENCE;
    submit.cmd.opcode = VGPU_CMD_RENDER_TEST_PATTERN;
    submit.cmd.flags = VGPU_CMD_FLAG_SIGNAL_FENCE;
    submit.cmd.host_resource_id = target->host_resource_id;
    submit.cmd.payload.render_test.frame_index = app.frame_index++;
    submit.cmd.payload.render_test.pattern_type = VGPU_TEST_PATTERN_TRIANGLE;
    submit.cmd.payload.render_test.width = target->width;
    submit.cmd.payload.render_test.height = target->height;

    if (::ioctl(app.drm_fd, DRM_IOCTL_VGPU_SUBMIT_CMD, &submit) < 0) {
        std::cerr << "[dmabuf_client] SUBMIT_CMD(RENDER_TEST_PATTERN) failed: "
                  << std::strerror(errno) << "\n";
        app.running = false;
        return;
    }

    target->busy = true;
    wl_surface_attach(app.surface, target->wl_buf, 0, 0);
    wl_surface_damage_buffer(app.surface, 0, 0,
                             static_cast<int32_t>(target->width),
                             static_cast<int32_t>(target->height));
    app.frame_cb = wl_surface_frame(app.surface);
    wl_callback_add_listener(app.frame_cb, &kFrameListener, &app);
    wl_surface_commit(app.surface);
}

// MARK: - Wayland Listeners

void on_wm_base_ping(void*, xdg_wm_base* base, uint32_t serial) {
    xdg_wm_base_pong(base, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    .ping = on_wm_base_ping,
};

void on_xdg_surface_configure(void* data, xdg_surface* xsurf, uint32_t serial) {
    auto* app = static_cast<AppState*>(data);
    xdg_surface_ack_configure(xsurf, serial);

    if (app->pending_width > 0 && app->pending_height > 0 &&
        (app->pending_width != app->width || app->pending_height != app->height)) {
        app->width = app->pending_width;
        app->height = app->pending_height;
        app->needs_recreate = true;
    }

    if (!app->configured) {
        app->configured = true;
        if (!recreate_buffers(*app)) {
            app->running = false;
            return;
        }
        render_next_frame(*app);
    }
}

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = on_xdg_surface_configure,
};

void on_toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    auto* app = static_cast<AppState*>(data);
    if (w > 0 && h > 0) {
        app->pending_width = w;
        app->pending_height = h;
    }
}

void on_toplevel_close(void* data, xdg_toplevel*) {
    auto* app = static_cast<AppState*>(data);
    std::cerr << "[dmabuf_client] received xdg_toplevel.close, exiting\n";
    app->running = false;
}

void on_toplevel_configure_bounds(void*, xdg_toplevel*, int32_t, int32_t) {}
void on_toplevel_wm_capabilities(void*, xdg_toplevel*, wl_array*) {}

const xdg_toplevel_listener kToplevelListener = {
    .configure = on_toplevel_configure,
    .close = on_toplevel_close,
    .configure_bounds = on_toplevel_configure_bounds,
    .wm_capabilities = on_toplevel_wm_capabilities,
};

void on_kbd_keymap(void*, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
    std::cerr << "[dmabuf_client] received wl_keyboard.keymap format=" << format
              << " size=" << size << " fd=" << fd << "\n";
    if (fd >= 0) ::close(fd);
}
void on_kbd_enter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
void on_kbd_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
void on_kbd_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    auto* app = static_cast<AppState*>(data);
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && key == 1) { // KEY_ESC
        std::cerr << "[dmabuf_client] ESC pressed, exiting\n";
        app->running = false;
    }
}
void on_kbd_modifiers(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void on_kbd_repeat(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKbdListener = {
    .keymap = on_kbd_keymap,
    .enter = on_kbd_enter,
    .leave = on_kbd_leave,
    .key = on_kbd_key,
    .modifiers = on_kbd_modifiers,
    .repeat_info = on_kbd_repeat,
};

void on_seat_caps(void* data, wl_seat* seat, uint32_t caps) {
    auto* app = static_cast<AppState*>(data);
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
        app->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(app->keyboard, &kKbdListener, app);
    }
}
void on_seat_name(void*, wl_seat*, const char*) {}

const wl_seat_listener kSeatListener = {
    .capabilities = on_seat_caps,
    .name = on_seat_name,
};

void on_registry_global(void* data, wl_registry* reg, uint32_t name,
                        const char* iface, uint32_t ver) {
    auto* app = static_cast<AppState*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        app->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
    } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
        app->wm_base = static_cast<xdg_wm_base*>(
            wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(ver, 2u)));
        xdg_wm_base_add_listener(app->wm_base, &kWmBaseListener, app);
    } else if (std::strcmp(iface, zwp_linux_dmabuf_v1_interface.name) == 0) {
        app->dmabuf = static_cast<zwp_linux_dmabuf_v1*>(
            wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, std::min(ver, 3u)));
    } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
        app->seat = static_cast<wl_seat*>(
            wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 5u)));
        wl_seat_add_listener(app->seat, &kSeatListener, app);
    }
}

void on_registry_remove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener = {
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::string drm_path;
    int32_t init_w = 640;
    int32_t init_h = 480;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--drm-device" && i + 1 < argc) {
            drm_path = argv[++i];
        } else if (a == "--width" && i + 1 < argc) {
            init_w = std::stoi(argv[++i]);
        } else if (a == "--height" && i + 1 < argc) {
            init_h = std::stoi(argv[++i]);
        }
    }

    AppState app{};
    app.width = init_w;
    app.height = init_h;

    app.drm_fd = open_vgpu_drm(drm_path);
    if (app.drm_fd < 0) {
        std::cerr << "[dmabuf_client] ERROR: could not open vgpu_drm render node\n";
        return 1;
    }

    app.display = wl_display_connect(nullptr);
    if (!app.display) {
        std::cerr << "[dmabuf_client] ERROR: wl_display_connect failed (is WAYLAND_DISPLAY=wayland-virland set?)\n";
        ::close(app.drm_fd);
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &kRegistryListener, &app);
    wl_display_roundtrip(app.display);

    if (!app.compositor || !app.wm_base || !app.dmabuf) {
        std::cerr << "[dmabuf_client] ERROR: missing required Wayland globals (compositor="
                  << (app.compositor != nullptr) << ", xdg_wm_base="
                  << (app.wm_base != nullptr) << ", zwp_linux_dmabuf_v1="
                  << (app.dmabuf != nullptr) << ")\n";
        return 1;
    }

    app.surface = wl_compositor_create_surface(app.compositor);
    app.xdg_surf = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
    xdg_surface_add_listener(app.xdg_surf, &kXdgSurfaceListener, &app);
    app.toplevel = xdg_surface_get_toplevel(app.xdg_surf);
    xdg_toplevel_add_listener(app.toplevel, &kToplevelListener, &app);
    xdg_toplevel_set_title(app.toplevel, "virland DMA-BUF Zero-Copy Metal");
    xdg_toplevel_set_app_id(app.toplevel, "org.vgpu.dmabuf_client");

    // Initial empty commit to trigger xdg_surface.configure
    wl_surface_commit(app.surface);
    wl_display_flush(app.display);

    while (app.running && !g_quit) {
        if (wl_display_dispatch(app.display) < 0) {
            break;
        }
    }

    if (app.frame_cb) wl_callback_destroy(app.frame_cb);
    for (auto& b : app.buffers) destroy_buffer(app, b);
    if (app.toplevel) xdg_toplevel_destroy(app.toplevel);
    if (app.xdg_surf) xdg_surface_destroy(app.xdg_surf);
    if (app.surface) wl_surface_destroy(app.surface);
    if (app.keyboard) wl_keyboard_destroy(app.keyboard);
    if (app.seat) wl_seat_destroy(app.seat);
    if (app.dmabuf) zwp_linux_dmabuf_v1_destroy(app.dmabuf);
    if (app.wm_base) xdg_wm_base_destroy(app.wm_base);
    if (app.compositor) wl_compositor_destroy(app.compositor);
    if (app.registry) wl_registry_destroy(app.registry);
    wl_display_disconnect(app.display);
    ::close(app.drm_fd);

    std::cerr << "[dmabuf_client] exited cleanly after " << app.frame_index << " frames\n";
    return 0;
}
