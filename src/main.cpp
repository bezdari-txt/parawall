// parawall — interactive parallax wallpaper for Hyprland
// Wayland layer-shell + EGL/GLES3, cursor position via Hyprland IPC.
//
// SPDX-License-Identifier: MIT

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

// The layer-shell protocol has an argument called "namespace", which is a C++ keyword.
#define namespace namespace_
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#undef namespace

#include "stb_image.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <poll.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef PARAWALL_VERSION
#define PARAWALL_VERSION "dev"
#endif

namespace {

// =====================================================================================
// Configuration
// =====================================================================================

// Defaults used when a key is missing from the config file.
struct Config {
    std::string image;                     // path to a JPG/PNG; "~" is expanded
    float  shift        = 0.03f;           // max offset per side, fraction of the screen
    bool   invert       = true;            // true: image moves away from the cursor
    float  stiffness    = 40.0f;           // spring stiffness (higher = snappier)
    float  damping      = 0.9f;            // damping ratio (1.0 = no overshoot)
    double idle_return  = 1.5;             // seconds without movement before re-centering (0 = off)
    int    max_fps      = 180;             // frame rate cap while animating
    int    poll_hz      = 120;             // cursor polling rate while animating
    int    idle_poll_hz = 20;              // cursor polling rate while idle
    float  deadzone     = 3.0f;            // px; smaller cursor jitter is ignored
    bool   only_empty_desktop = true;      // only animate when the workspace has no windows
    bool   center_smooth      = true;      // center_on_window: "smooth" (true) or "snap" (false)
};
Config cfg;

std::string home_dir() {
    const char* h = std::getenv("HOME");
    return h ? h : "";
}

std::string expand_home(const std::string& p) {
    return (!p.empty() && p[0] == '~') ? home_dir() + p.substr(1) : p;
}

std::string default_config_path() {
    const char* x = std::getenv("XDG_CONFIG_HOME");
    return (x && *x ? std::string(x) : home_dir() + "/.config") + "/parawall/config.toml";
}

std::string_view trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Minimal parser for a flat TOML file: key = number | true/false | "string", '#' comments.
// [sections] are skipped (reserved for future per-monitor settings).
void load_config(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "r");
    if (!f) {
        std::printf("config %s not found, using defaults\n", path.c_str());
        return;
    }

    char raw[1024];
    int  ln = 0;
    bool root = true;
    while (std::fgets(raw, sizeof raw, f)) {
        ++ln;
        std::string_view line(raw);
        bool quoted = false;                        // strip comments outside of quotes
        for (size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '"') quoted = !quoted;
            else if (line[i] == '#' && !quoted) { line = line.substr(0, i); break; }
        }
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[') { root = false; continue; }
        if (!root) continue;

        const auto eq = line.find('=');
        if (eq == std::string_view::npos) {
            std::fprintf(stderr, "config:%d: missing '='\n", ln);
            continue;
        }
        const std::string key(trim(line.substr(0, eq)));
        const std::string val(trim(line.substr(eq + 1)));

        auto num = [&](double& out) {
            char* end = nullptr;
            out = std::strtod(val.c_str(), &end);
            return end != val.c_str() && *end == '\0';
        };
        auto boolean = [&](bool& out) {
            if (val == "true")  { out = true;  return true; }
            if (val == "false") { out = false; return true; }
            return false;
        };
        auto str = [&](std::string& out) {
            if (val.size() < 2 || val.front() != '"' || val.back() != '"') return false;
            out = val.substr(1, val.size() - 2);
            return true;
        };

        double d = 0;
        bool ok = true;
        if      (key == "image")              ok = str(cfg.image);
        else if (key == "invert")             ok = boolean(cfg.invert);
        else if (key == "only_empty_desktop") ok = boolean(cfg.only_empty_desktop);
        else if (key == "shift")        { if ((ok = num(d))) cfg.shift = float(d); }
        else if (key == "stiffness")    { if ((ok = num(d))) cfg.stiffness = float(d); }
        else if (key == "damping")      { if ((ok = num(d))) cfg.damping = float(d); }
        else if (key == "idle_return")  { if ((ok = num(d))) cfg.idle_return = d; }
        else if (key == "max_fps")      { if ((ok = num(d))) cfg.max_fps = int(d); }
        else if (key == "poll_hz")      { if ((ok = num(d))) cfg.poll_hz = int(d); }
        else if (key == "idle_poll_hz") { if ((ok = num(d))) cfg.idle_poll_hz = int(d); }
        else if (key == "deadzone")     { if ((ok = num(d))) cfg.deadzone = float(d); }
        else if (key == "center_on_window") {
            std::string s;
            ok = str(s) && (s == "smooth" || s == "snap");
            if (ok) cfg.center_smooth = (s == "smooth");
        } else {
            std::fprintf(stderr, "config:%d: unknown key '%s', ignored\n", ln, key.c_str());
            continue;
        }
        if (!ok) std::fprintf(stderr, "config:%d: invalid value for '%s': %s\n", ln, key.c_str(), val.c_str());
    }
    std::fclose(f);

    // Keep values in a sane range.
    cfg.shift        = std::clamp(cfg.shift, 0.0f, 0.25f);
    cfg.stiffness    = std::max(cfg.stiffness, 1.0f);
    cfg.damping      = std::max(cfg.damping, 0.05f);
    cfg.idle_return  = std::max(cfg.idle_return, 0.0);
    cfg.max_fps      = std::clamp(cfg.max_fps, 1, 1000);
    cfg.poll_hz      = std::clamp(cfg.poll_hz, 1, 1000);
    cfg.idle_poll_hz = std::clamp(cfg.idle_poll_hz, 1, 1000);
    cfg.deadzone     = std::clamp(cfg.deadzone, 0.0f, 100.0f);

    std::printf("config %s: shift=%.3f stiffness=%.1f damping=%.2f idle_return=%.1f max_fps=%d "
                "poll=%d/%d deadzone=%.1f only_empty_desktop=%s center_on_window=%s\n",
                path.c_str(), cfg.shift, cfg.stiffness, cfg.damping, cfg.idle_return, cfg.max_fps,
                cfg.poll_hz, cfg.idle_poll_hz, cfg.deadzone, cfg.only_empty_desktop ? "true" : "false",
                cfg.center_smooth ? "smooth" : "snap");
}

using Clock = std::chrono::steady_clock;
double now_s() { return std::chrono::duration<double>(Clock::now().time_since_epoch()).count(); }

// =====================================================================================
// Application state
// =====================================================================================

struct App {
    // Wayland
    wl_display*            display       = nullptr;
    wl_registry*           registry      = nullptr;
    wl_compositor*         compositor    = nullptr;
    zwlr_layer_shell_v1*   layer_shell   = nullptr;
    wl_surface*            surface       = nullptr;
    zwlr_layer_surface_v1* layer_surface = nullptr;
    wl_egl_window*         egl_window    = nullptr;
    int  width = 0, height = 0;
    bool configured  = false;
    bool closed      = false;
    bool need_redraw = false;

    // EGL / GL
    EGLDisplay egl_display = EGL_NO_DISPLAY;
    EGLContext egl_context = EGL_NO_CONTEXT;
    EGLSurface egl_surface = EGL_NO_SURFACE;
    GLuint prog = 0, tex = 0, vao = 0;
    GLint  loc_scale = -1, loc_offset = -1;
    int    img_w = 0, img_h = 0;

    // Paths
    std::string config_path;
    std::string cli_image;      // image given on the command line (overrides the config)
    std::string image_path;     // image currently loaded

    // Animation: image offset in pixels; a spring pulls pos towards target.
    float  pos[2] = {0, 0}, vel[2] = {0, 0}, target[2] = {0, 0};
    bool   animating = false;
    double last_t = 0;
    double last_draw = 0;
    wl_callback* frame_cb = nullptr;

    // Cursor polling
    std::string hypr_sock;
    int    timer_fd = -1;
    int    poll_hz = 0;
    bool   have_cursor = false;
    double cur_x = 0, cur_y = 0;
    double last_move = 0;

    // Hyprland events (is the workspace empty?)
    std::string hypr_sock2;
    int    ev_fd = -1;
    std::string evbuf;
    bool   enabled = true;

    // Debug: PARAWALL_DEBUG=1 prints stats once a second, =2 also prints every Hyprland event
    bool   debug = false;
    bool   debug_events = false;
    int    n_draw = 0, n_poll = 0;
    double dbg_t = 0;
};

// =====================================================================================
// Wayland
// =====================================================================================

void reg_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t ver) {
    auto* a = static_cast<App*>(data);
    if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
        a->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
    } else if (std::strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
        a->layer_shell = static_cast<zwlr_layer_shell_v1*>(
            wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, std::min(ver, 4u)));
    }
}
void reg_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener reg_listener{reg_global, reg_remove};

void ls_configure(void* data, zwlr_layer_surface_v1* ls, uint32_t serial, uint32_t w, uint32_t h) {
    auto* a = static_cast<App*>(data);
    zwlr_layer_surface_v1_ack_configure(ls, serial);
    a->width  = static_cast<int>(w);
    a->height = static_cast<int>(h);
    if (a->egl_window) wl_egl_window_resize(a->egl_window, a->width, a->height, 0, 0);

    // The whole surface is opaque, so the compositor doesn't need to blend anything below it.
    wl_region* opaque = wl_compositor_create_region(a->compositor);
    wl_region_add(opaque, 0, 0, a->width, a->height);
    wl_surface_set_opaque_region(a->surface, opaque);
    wl_region_destroy(opaque);

    a->configured  = true;
    a->need_redraw = true;
}
void ls_closed(void* data, zwlr_layer_surface_v1*) { static_cast<App*>(data)->closed = true; }
const zwlr_layer_surface_v1_listener ls_listener{ls_configure, ls_closed};

// =====================================================================================
// EGL / GL
// =====================================================================================

bool init_egl(App& a) {
    a.egl_display = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, a.display, nullptr);
    if (a.egl_display == EGL_NO_DISPLAY) { std::fprintf(stderr, "eglGetPlatformDisplay failed\n"); return false; }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(a.egl_display, &major, &minor)) { std::fprintf(stderr, "eglInitialize failed\n"); return false; }
    std::printf("EGL %d.%d, vendor: %s\n", major, minor, eglQueryString(a.egl_display, EGL_VENDOR));

    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
        EGL_NONE};
    EGLConfig config = nullptr;
    EGLint n = 0;
    if (!eglChooseConfig(a.egl_display, cfg_attr, &config, 1, &n) || n < 1) {
        std::fprintf(stderr, "eglChooseConfig: no suitable config\n");
        return false;
    }

    const EGLint ctx_attr[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    a.egl_context = eglCreateContext(a.egl_display, config, EGL_NO_CONTEXT, ctx_attr);
    if (a.egl_context == EGL_NO_CONTEXT) { std::fprintf(stderr, "eglCreateContext failed\n"); return false; }

    a.egl_window  = wl_egl_window_create(a.surface, a.width, a.height);
    a.egl_surface = eglCreatePlatformWindowSurface(a.egl_display, config, a.egl_window, nullptr);
    if (a.egl_surface == EGL_NO_SURFACE) { std::fprintf(stderr, "eglCreatePlatformWindowSurface failed\n"); return false; }

    if (!eglMakeCurrent(a.egl_display, a.egl_surface, a.egl_surface, a.egl_context)) {
        std::fprintf(stderr, "eglMakeCurrent failed\n");
        return false;
    }
    // We pace frames ourselves with wl_surface.frame callbacks, so swaps must not block.
    eglSwapInterval(a.egl_display, 0);
    std::printf("GL: %s | %s\n",
                reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    return true;
}

// One full-screen triangle without vertex buffers; scale and offset are applied to UVs.
const char* kVert = R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_uv = vec2(p.x, 1.0 - p.y);              // (0,0) = top-left corner of the screen
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
})";

const char* kFrag = R"(#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_scale;    // fraction of the image that fits on screen
uniform vec2 u_offset;   // offset as a fraction of the image
out vec4 frag;
void main() {
    frag = vec4(texture(u_tex, (v_uv - 0.5) * u_scale + 0.5 - u_offset).rgb, 1.0);
})";

GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        std::fprintf(stderr, "shader error: %s\n", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

bool init_gl(App& a) {
    GLuint vs = compile(GL_VERTEX_SHADER, kVert);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFrag);
    if (!vs || !fs) return false;
    a.prog = glCreateProgram();
    glAttachShader(a.prog, vs);
    glAttachShader(a.prog, fs);
    glLinkProgram(a.prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(a.prog, GL_LINK_STATUS, &ok);
    if (!ok) { std::fprintf(stderr, "shader link error\n"); return false; }

    glUseProgram(a.prog);
    glUniform1i(glGetUniformLocation(a.prog, "u_tex"), 0);
    a.loc_scale  = glGetUniformLocation(a.prog, "u_scale");
    a.loc_offset = glGetUniformLocation(a.prog, "u_offset");
    glGenVertexArrays(1, &a.vao);
    glBindVertexArray(a.vao);
    return true;
}

// Loads an image into a new texture. The old texture is replaced only on success.
bool load_texture(App& a, const std::string& path) {
    const auto t0 = Clock::now();
    int w = 0, h = 0, n = 0;
    unsigned char* px = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!px) {
        std::fprintf(stderr, "cannot load image %s: %s\n", path.c_str(), stbi_failure_reason());
        return false;
    }

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    stbi_image_free(px);                       // pixels live in VRAM now

    glGenerateMipmap(GL_TEXTURE_2D);           // mipmaps avoid shimmering when downscaling
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    if (a.tex) glDeleteTextures(1, &a.tex);
    a.tex = tex;
    a.img_w = w;
    a.img_h = h;
    a.image_path = path;

    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    std::printf("image %s: %dx%d, loaded in %.0f ms\n", path.c_str(), w, h, ms);
    return true;
}

void draw(App& a) {
    // "cover" fit plus a margin of cfg.shift on every side, so edges never become visible.
    const float w  = float(a.width), h = float(a.height);
    const float s  = std::max(w / float(a.img_w), h / float(a.img_h)) * (1.0f + 2.0f * cfg.shift);
    const float dw = float(a.img_w) * s, dh = float(a.img_h) * s;

    glViewport(0, 0, a.width, a.height);
    glUniform2f(a.loc_scale, w / dw, h / dh);
    glUniform2f(a.loc_offset, a.pos[0] / dw, a.pos[1] / dh);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    eglSwapBuffers(a.egl_display, a.egl_surface);
    a.need_redraw = false;
    a.last_draw = now_s();
    ++a.n_draw;
}

// =====================================================================================
// Animation: frames are driven by wl_surface.frame callbacks
// =====================================================================================

void on_frame(App& a);

void frame_done(void* data, wl_callback* cb, uint32_t) {
    auto* a = static_cast<App*>(data);
    wl_callback_destroy(cb);
    a->frame_cb = nullptr;
    on_frame(*a);
}
const wl_callback_listener frame_listener{frame_done};

void request_frame(App& a) {
    if (a.frame_cb) return;
    a.frame_cb = wl_surface_frame(a.surface);
    wl_callback_add_listener(a.frame_cb, &frame_listener, &a);
}

// Draws a frame and optionally requests the next one.
// The request must happen before the swap, because eglSwapBuffers commits the surface.
void render(App& a, bool request_next) {
    if (request_next) request_frame(a);
    draw(a);
}

// hz = 0 disarms the timer: the cursor is not polled at all.
void set_poll_rate(App& a, int hz) {
    if (hz == a.poll_hz) return;
    a.poll_hz = hz;
    itimerspec its{};
    if (hz > 0) {
        const long ns = 1'000'000'000L / hz;
        its.it_interval.tv_sec  = ns / 1'000'000'000L;
        its.it_interval.tv_nsec = ns % 1'000'000'000L;
        its.it_value = its.it_interval;
    }
    timerfd_settime(a.timer_fd, 0, &its, nullptr);
}

int wanted_poll_rate(const App& a) {
    if (!a.enabled) return 0;
    return a.animating ? cfg.poll_hz : cfg.idle_poll_hz;
}

// Starts the animation: the first frame is drawn right away, the rest follow frame callbacks.
void wake(App& a) {
    if (a.animating) return;
    a.animating = true;
    a.last_t = now_s();
    set_poll_rate(a, wanted_poll_rate(a));
    render(a, true);
}

void clamp_offset(const App& a, float* v) {
    const float lim[2] = {cfg.shift * float(a.width), cfg.shift * float(a.height)};
    for (int i = 0; i < 2; ++i) v[i] = std::clamp(v[i], -lim[i], lim[i]);
}

void on_frame(App& a) {
    if (!a.animating) return;
    const double t = now_s();

    // max_fps cap: skip this monitor frame but stay in sync with the compositor.
    // The 0.75 factor keeps small timing jitter from dropping frames when max_fps == refresh rate.
    if (t - a.last_draw < 0.75 / cfg.max_fps) {
        request_frame(a);
        wl_surface_commit(a.surface);
        return;
    }

    const float dt = static_cast<float>(std::min(t - a.last_t, 1.0 / 30.0));
    a.last_t = t;

    const float c = 2.0f * cfg.damping * std::sqrt(cfg.stiffness);
    const float lim[2] = {cfg.shift * float(a.width), cfg.shift * float(a.height)};
    bool settled = true;
    for (int i = 0; i < 2; ++i) {
        a.vel[i] += (cfg.stiffness * (a.target[i] - a.pos[i]) - c * a.vel[i]) * dt;
        a.pos[i] += a.vel[i] * dt;
        if (std::fabs(a.pos[i]) > lim[i]) {          // hard clamp: edges never show
            a.pos[i] = std::copysign(lim[i], a.pos[i]);
            a.vel[i] = 0.0f;
        }
        // Sub-pixel tail of the spring is invisible but would cost extra frames.
        if (std::fabs(a.target[i] - a.pos[i]) >= 0.25f || std::fabs(a.vel[i]) >= 2.0f) settled = false;
    }

    if (settled) {                                   // arrived: draw the last frame and sleep
        for (int i = 0; i < 2; ++i) { a.pos[i] = a.target[i]; a.vel[i] = 0.0f; }
        a.animating = false;
        render(a, false);
        set_poll_rate(a, wanted_poll_rate(a));
        return;
    }
    render(a, true);
}

// =====================================================================================
// Hyprland IPC
// =====================================================================================

// One request on the command socket; Hyprland closes the connection after replying.
std::string hypr_request(const std::string& path, std::string_view cmd) {
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return {};
    timeval tv{0, 100'000};                          // 100 ms timeout so we never hang
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof addr.sun_path - 1);
    std::string out;
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
        write(fd, cmd.data(), cmd.size()) == static_cast<ssize_t>(cmd.size())) {
        char buf[4096];
        ssize_t n;
        while ((n = read(fd, buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

void poll_cursor(App& a) {
    if (!a.enabled) return;
    double x = 0, y = 0;
    const std::string r = hypr_request(a.hypr_sock, "cursorpos");
    const double t = now_s();

    ++a.n_poll;
    if (a.debug && t - a.dbg_t >= 1.0) {
        std::printf("draw=%4d/s  poll=%4d/s  anim=%s  pos=(%7.2f,%7.2f)\n",
                    a.n_draw, a.n_poll, a.animating ? "on " : "off", a.pos[0], a.pos[1]);
        a.n_draw = a.n_poll = 0;
        a.dbg_t = t;
    }

    // Movement smaller than the deadzone (hand/mouse jitter) neither wakes the animation
    // nor resets the idle-return timer. Distance is measured from the last accepted point,
    // so slow movement still accumulates.
    if (std::sscanf(r.c_str(), "%lf, %lf", &x, &y) == 2 &&
        (!a.have_cursor || std::hypot(x - a.cur_x, y - a.cur_y) >= cfg.deadzone)) {
        a.have_cursor = true;
        a.cur_x = x;
        a.cur_y = y;
        a.last_move = t;
        // Assumes a single monitor at (0,0) in the global layout.
        const float w  = float(a.width), h = float(a.height);
        const float nx = std::clamp(float(x) / w * 2.0f - 1.0f, -1.0f, 1.0f);
        const float ny = std::clamp(float(y) / h * 2.0f - 1.0f, -1.0f, 1.0f);
        const float k  = cfg.invert ? -cfg.shift : cfg.shift;
        a.target[0] = nx * k * w;
        a.target[1] = ny * k * h;
        wake(a);
    } else if (cfg.idle_return > 0 && (a.target[0] != 0.0f || a.target[1] != 0.0f) &&
               t - a.last_move > cfg.idle_return) {
        a.target[0] = a.target[1] = 0.0f;
        wake(a);
    }
}

// Tiny JSON helpers: enough to read two fields, no JSON library needed.
// Returns the integer after "key": starting at `from`; -1 if not found. `at` gets the ':' position.
long json_int(const std::string& s, std::string_view key, size_t from = 0, size_t* at = nullptr) {
    const std::string k = "\"" + std::string(key) + "\"";
    size_t p = s.find(k, from);
    if (p == std::string::npos) return -1;
    p = s.find(':', p + k.size());
    if (p == std::string::npos) return -1;
    if (at) *at = p;
    return std::strtol(s.c_str() + p + 1, nullptr, 10);
}

// Returns the string after "key": "..." (escaped quotes are not supported; fine for workspace names).
std::string json_str(const std::string& s, std::string_view key, size_t from = 0) {
    size_t p = 0;
    if (json_int(s, key, from, &p) == -1 && p == 0) return {};
    const size_t q1 = s.find('"', p);
    if (q1 == std::string::npos) return {};
    const size_t q2 = s.find('"', q1 + 1);
    if (q2 == std::string::npos) return {};
    return s.substr(q1 + 1, q2 - q1 - 1);
}

void set_enabled(App& a, bool on) {
    if (on == a.enabled) return;
    a.enabled = on;
    if (a.debug) std::printf("workspace %s\n", on ? "empty -> parallax on" : "has windows -> parallax off");

    if (on) {
        a.have_cursor = false;                       // the next poll sets a fresh target
        set_poll_rate(a, wanted_poll_rate(a));
        return;
    }
    // A window appeared: stop polling and bring the image back to the center.
    a.target[0] = a.target[1] = 0.0f;
    if (cfg.center_smooth) {
        wake(a);                                     // the spring takes it home, then sleeps
    } else {
        a.pos[0] = a.pos[1] = a.vel[0] = a.vel[1] = 0.0f;
        a.animating = false;
        render(a, false);
    }
    set_poll_rate(a, wanted_poll_rate(a));
}

// Parallax is enabled when the active workspace has no windows and no special workspace is open.
void refresh_state(App& a) {
    const std::string ws  = hypr_request(a.hypr_sock, "j/activeworkspace");
    const std::string mon = hypr_request(a.hypr_sock, "j/monitors");
    if (ws.empty() || mon.empty()) return;

    const long windows = json_int(ws, "windows");
    // Older Hyprland: "specialWorkspace": {"id": 0, "name": ""}
    // Newer Hyprland: "specialWorkspace": {"address": "", "type": "", "name": ""}
    // In both cases a special workspace is open when its name is non-empty.
    const size_t sp = mon.find("\"specialWorkspace\"");
    const std::string special = sp == std::string::npos ? "" : json_str(mon, "name", sp);
    if (a.debug) std::printf("  refresh: windows=%ld special='%s'\n", windows, special.c_str());
    set_enabled(a, windows == 0 && special.empty());
}

bool connect_events(App& a) {
    a.ev_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (a.ev_fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, a.hypr_sock2.c_str(), sizeof addr.sun_path - 1);
    if (connect(a.ev_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        close(a.ev_fd);
        a.ev_fd = -1;
        return false;
    }
    return true;
}

void disconnect_events(App& a) {
    if (a.ev_fd >= 0) close(a.ev_fd);
    a.ev_fd = -1;
    a.evbuf.clear();
}

// Reads everything available; one state refresh per batch if any relevant event arrived.
void on_events(App& a) {
    static constexpr std::string_view kEvents[] = {
        "workspace", "workspacev2", "focusedmon", "focusedmonv2",
        "openwindow", "closewindow", "movewindow", "movewindowv2",
        "activespecial", "activespecialv2", "createworkspace", "destroyworkspace",
    };
    char buf[8192];
    ssize_t n;
    while ((n = read(a.ev_fd, buf, sizeof buf)) > 0) a.evbuf.append(buf, static_cast<size_t>(n));
    const bool hangup = (n == 0);

    bool relevant = false;
    size_t start = 0, nl;
    while ((nl = a.evbuf.find('\n', start)) != std::string::npos) {
        const std::string_view line(a.evbuf.data() + start, nl - start);
        const std::string_view name = line.substr(0, line.find(">>"));
        if (a.debug_events) std::printf("  event: %.*s\n", int(name.size()), name.data());
        for (auto e : kEvents) if (name == e) { relevant = true; break; }
        start = nl + 1;
    }
    a.evbuf.erase(0, start);

    if (relevant) refresh_state(a);
    if (hangup) {
        std::fprintf(stderr, "Hyprland closed the event socket\n");
        disconnect_events(a);
    }
}

// =====================================================================================
// Config reload (SIGHUP)
// =====================================================================================

std::string resolve_image(const App& a) {
    return expand_home(a.cli_image.empty() ? cfg.image : a.cli_image);
}

void reload_config(App& a) {
    std::printf("SIGHUP: reloading config\n");
    cfg = Config{};
    load_config(a.config_path);

    const std::string img = resolve_image(a);
    if (img.empty())               std::fprintf(stderr, "no image configured, keeping %s\n", a.image_path.c_str());
    else if (img != a.image_path)  load_texture(a, img);   // keeps the old image on failure

    if (!cfg.only_empty_desktop) {
        disconnect_events(a);
        set_enabled(a, true);
    } else if (a.ev_fd < 0) {
        if (connect_events(a)) refresh_state(a);
    }

    // shift may have changed: keep the current offset inside the new limits.
    clamp_offset(a, a.pos);
    clamp_offset(a, a.target);
    a.have_cursor = false;
    a.poll_hz = -1;                                  // force the timer to be re-armed
    set_poll_rate(a, wanted_poll_rate(a));
    if (!a.animating) draw(a);
}

// =====================================================================================
// Main loop
// =====================================================================================

// libwayland retries poll() on EINTR, so a signal cannot interrupt wl_display_dispatch().
// Signals therefore arrive through a signalfd that is polled together with the Wayland socket,
// the cursor timer and the Hyprland event socket (a negative fd is ignored by poll()).
void run_loop(App& a, int sig_fd) {
    pollfd fds[4] = {
        {wl_display_get_fd(a.display), POLLIN, 0},
        {sig_fd, POLLIN, 0},
        {a.timer_fd, POLLIN, 0},
        {a.ev_fd, POLLIN, 0},
    };
    while (!a.closed) {
        while (wl_display_prepare_read(a.display) != 0) wl_display_dispatch_pending(a.display);
        wl_display_flush(a.display);

        fds[3].fd = a.ev_fd;
        if (poll(fds, 4, -1) < 0) {
            wl_display_cancel_read(a.display);
            if (errno == EINTR) continue;
            std::perror("poll");
            return;
        }

        if (fds[0].revents & POLLIN) wl_display_read_events(a.display);
        else                         wl_display_cancel_read(a.display);
        if (fds[0].revents & (POLLERR | POLLHUP)) { std::fprintf(stderr, "lost connection to Wayland\n"); return; }
        wl_display_dispatch_pending(a.display);

        if (fds[1].revents & POLLIN) {
            signalfd_siginfo si{};
            if (read(sig_fd, &si, sizeof si) > 0) {
                if (si.ssi_signo == SIGHUP) {
                    reload_config(a);
                } else {
                    std::printf("received signal %u, exiting\n", si.ssi_signo);
                    return;
                }
            }
        }

        if (fds[2].revents & POLLIN) {
            uint64_t ticks = 0;
            if (read(a.timer_fd, &ticks, sizeof ticks) > 0) poll_cursor(a);
        }

        if (a.ev_fd >= 0 && (fds[3].revents & (POLLIN | POLLHUP))) on_events(a);

        if (a.need_redraw && !a.animating) draw(a);   // while animating, frame callbacks redraw
    }
}

void cleanup(App& a) {
    if (a.frame_cb) wl_callback_destroy(a.frame_cb);
    if (a.timer_fd >= 0) close(a.timer_fd);
    disconnect_events(a);
    if (a.egl_display != EGL_NO_DISPLAY) {
        if (a.tex)  glDeleteTextures(1, &a.tex);
        if (a.vao)  glDeleteVertexArrays(1, &a.vao);
        if (a.prog) glDeleteProgram(a.prog);
        eglMakeCurrent(a.egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (a.egl_surface != EGL_NO_SURFACE) eglDestroySurface(a.egl_display, a.egl_surface);
        if (a.egl_context != EGL_NO_CONTEXT) eglDestroyContext(a.egl_display, a.egl_context);
        eglTerminate(a.egl_display);
    }
    if (a.egl_window)    wl_egl_window_destroy(a.egl_window);
    if (a.layer_surface) zwlr_layer_surface_v1_destroy(a.layer_surface);
    if (a.surface)       wl_surface_destroy(a.surface);
    if (a.layer_shell)   zwlr_layer_shell_v1_destroy(a.layer_shell);
    if (a.compositor)    wl_compositor_destroy(a.compositor);
    if (a.registry)      wl_registry_destroy(a.registry);
    if (a.display)       wl_display_disconnect(a.display);
}

void usage(const char* argv0) {
    std::printf(
        "parawall %s - interactive parallax wallpaper for Hyprland\n"
        "\n"
        "Usage: %s [options] [IMAGE]\n"
        "\n"
        "  IMAGE                 JPG or PNG to display (overrides 'image' in the config)\n"
        "  -c, --config PATH     config file (default: $XDG_CONFIG_HOME/parawall/config.toml)\n"
        "  -h, --help            show this help\n"
        "  -V, --version         show version\n"
        "\n"
        "Signals:  SIGHUP reloads the config, SIGINT/SIGTERM exit.\n"
        "Debug:    PARAWALL_DEBUG=1 prints stats, PARAWALL_DEBUG=2 also prints Hyprland events.\n",
        PARAWALL_VERSION, argv0);
}

}  // namespace

int main(int argc, char** argv) {
    // stdout is fully buffered when redirected to a log file; switch to line buffering.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    App a;
    a.config_path = default_config_path();
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help")    { usage(argv[0]); return 0; }
        if (arg == "-V" || arg == "--version") { std::printf("parawall %s\n", PARAWALL_VERSION); return 0; }
        if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a path\n", argv[i]); return 2; }
            a.config_path = expand_home(argv[++i]);
        } else if (!arg.empty() && arg.front() == '-') {
            std::fprintf(stderr, "unknown option: %s\n\n", argv[i]);
            usage(argv[0]);
            return 2;
        } else {
            a.cli_image = argv[i];
        }
    }

    load_config(a.config_path);
    const std::string image = resolve_image(a);
    if (image.empty()) {
        std::fprintf(stderr,
                     "no image set: add  image = \"/path/to/wallpaper.jpg\"  to %s\n"
                     "or pass the path as an argument: parawall /path/to/wallpaper.jpg\n",
                     a.config_path.c_str());
        return 1;
    }

    const char* rt  = std::getenv("XDG_RUNTIME_DIR");
    const char* sig = std::getenv("HYPRLAND_INSTANCE_SIGNATURE");
    if (!rt || !sig) {
        std::fprintf(stderr, "Hyprland not detected (HYPRLAND_INSTANCE_SIGNATURE is not set)\n");
        return 1;
    }
    a.hypr_sock  = std::string(rt) + "/hypr/" + sig + "/.socket.sock";
    a.hypr_sock2 = std::string(rt) + "/hypr/" + sig + "/.socket2.sock";
    const char* dbg = std::getenv("PARAWALL_DEBUG");
    a.debug = dbg != nullptr;
    a.debug_events = dbg && std::strcmp(dbg, "2") == 0;

    // Block the signals before the GPU driver spawns threads, so they only arrive via signalfd.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    const int sig_fd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sig_fd < 0) { std::perror("signalfd"); return 1; }

    a.display = wl_display_connect(nullptr);
    if (!a.display) { std::fprintf(stderr, "cannot connect to a Wayland display\n"); return 1; }

    a.registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(a.registry, &reg_listener, &a);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.layer_shell) {
        std::fprintf(stderr, "compositor does not provide wl_compositor or zwlr_layer_shell_v1\n");
        cleanup(a);
        return 1;
    }

    a.surface = wl_compositor_create_surface(a.compositor);

    // Empty input region: the pointer passes through the wallpaper, so the compositor shows
    // its default cursor instead of keeping the last shape (e.g. a text I-beam).
    wl_region* no_input = wl_compositor_create_region(a.compositor);
    wl_surface_set_input_region(a.surface, no_input);
    wl_region_destroy(no_input);

    a.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        a.layer_shell, a.surface, nullptr, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "parawall");
    zwlr_layer_surface_v1_add_listener(a.layer_surface, &ls_listener, &a);
    zwlr_layer_surface_v1_set_anchor(a.layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(a.layer_surface, 0, 0);
    zwlr_layer_surface_v1_set_exclusive_zone(a.layer_surface, -1);   // cover bars' reserved areas too
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        a.layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    wl_surface_commit(a.surface);

    while (!a.configured && !a.closed && wl_display_dispatch(a.display) != -1) {}
    if (!a.configured) { std::fprintf(stderr, "layer surface was never configured\n"); cleanup(a); return 1; }

    if (!init_egl(a) || !init_gl(a) || !load_texture(a, image)) { cleanup(a); return 1; }

    a.timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (a.timer_fd < 0) { std::perror("timerfd_create"); cleanup(a); return 1; }
    set_poll_rate(a, cfg.idle_poll_hz);

    draw(a);
    std::printf("running on a %dx%d surface\n", a.width, a.height);

    if (cfg.only_empty_desktop) {
        if (connect_events(a)) refresh_state(a);
        else std::fprintf(stderr, "cannot connect to Hyprland events; parallax will always be active\n");
    }

    run_loop(a, sig_fd);

    cleanup(a);
    close(sig_fd);
    std::printf("bye\n");
    return 0;
}
