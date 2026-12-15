#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/native_window.h>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/time.h>
#include <unistd.h>

struct kdisp_read_req { int32_t pid; uint32_t size; uint64_t addr; uint64_t buf; };
struct kdisp_mod_req { int32_t pid; uint32_t reserved; uint64_t base; char name[64]; };
#define KDISP_IOC_MAGIC 'K'
#define KDISP_IOC_READ_MEM _IOWR(KDISP_IOC_MAGIC, 1, struct kdisp_read_req)
#define KDISP_IOC_MOD_BASE _IOWR(KDISP_IOC_MAGIC, 2, struct kdisp_mod_req)

struct StrongPtr {
    void *ptr;
    StrongPtr() : ptr(nullptr) {}
    StrongPtr(const StrongPtr &o) : ptr(o.ptr) {}
    ~StrongPtr() {}
};

struct AimConfig {
    float fov_px = 175.0f;          // Larger FOV circle (override with --fov N)
    float smooth = 0.80f;           // Smooth damping (override with --smooth 0.xx)
    float max_step_px = 12.0f;      // Caps per-frame speed to prevent jitter
    float deadzone_px = 6.0f;       // Holds steady once locked within 6 px
    float aim_height_ratio = 0.74f; // Upper chest / neck anchor
    float touch_sens = 0.25f;       // Low anti-jitter gain (override with --sens 0.xx)
    float sign_x = 1.0f;            // Fixed default; use --flip-x to invert
    float sign_y = 1.0f;            // Fixed default; use --flip-y to invert
    bool require_touch = false;     // Use --require-touch to assist only when touching
    bool enable_touch = true;       // Use --no-touch for ESP-only
};

static volatile sig_atomic_t g_running = 1;
static int g_drv_fd = -1;
static pid_t g_bgmi_pid = -1;

static void on_sigint(int) { g_running = 0; }
static uint64_t clean_ptr(uint64_t p) { return p & 0x00FFFFFFFFFFFFFFULL; }
static bool is_valid_ptr(uint64_t p) {
    uint64_t c = clean_ptr(p);
    return (c >= 0x10000000ULL && c <= 0x00007FFFFFFFFFFFULL);
}

static bool read_mem(uint64_t addr, void *out, uint32_t size) {
    if (g_drv_fd < 0 || g_bgmi_pid <= 0) return false;
    uint64_t c = clean_ptr(addr);
    if (!is_valid_ptr(c) || size == 0) return false;
    auto *dst = reinterpret_cast<uint8_t *>(out);
    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = (size - done > 2048) ? 2048 : (size - done);
        kdisp_read_req req{g_bgmi_pid, chunk, c + done, reinterpret_cast<uint64_t>(dst + done)};
        if (ioctl(g_drv_fd, KDISP_IOC_READ_MEM, &req) != 0) return false;
        done += chunk;
    }
    return true;
}

template <typename T>
static T read_val(uint64_t addr) { T val{}; read_mem(addr, &val, sizeof(T)); return val; }

static pid_t find_pid(const char *pkg) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        char *end = nullptr;
        long pid = strtol(ent->d_name, &end, 10);
        if (!end || *end != '\0' || pid <= 0) continue;
        char path[64], cmd[256] = {0};
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (n > 0 && strcmp(cmd, pkg) == 0) { closedir(dir); return static_cast<pid_t>(pid); }
    }
    closedir(dir);
    return -1;
}

static bool read_fname(uint64_t gnames_arr, uint32_t id, char *out, size_t max_len) {
    out[0] = '\0';
    if (!is_valid_ptr(gnames_arr) || id == 0 || id > 2000000) return false;
    uint64_t chunk = read_val<uint64_t>(gnames_arr + static_cast<uint64_t>(id / 0x4000) * 8ULL);
    if (!is_valid_ptr(chunk)) return false;
    uint64_t entry = read_val<uint64_t>(chunk + static_cast<uint64_t>(id % 0x4000) * 8ULL);
    if (!is_valid_ptr(entry)) return false;
    if (!read_mem(entry + 0x0CULL, out, static_cast<uint32_t>(max_len - 1))) return false;
    out[max_len - 1] = '\0';
    size_t len = strlen(out);
    if (len < 3) return false;
    for (size_t i = 0; i < len; ++i) if (!isprint(static_cast<unsigned char>(out[i]))) return false;
    return true;
}

static bool is_pawn_class(const char *n) {
    if (strstr(n, "Mgr") || strstr(n, "Manager") || strstr(n, "Component") ||
        strstr(n, "Controller") || strstr(n, "State") || strstr(n, "Mode") ||
        strstr(n, "HUD") || strstr(n, "Spawner") || strstr(n, "Proxy") ||
        strstr(n, "Data") || strstr(n, "Camera") || strstr(n, "Anim") || strstr(n, "Bullet")) return false;
    return (strstr(n, "BP_PlayerPawn") || strstr(n, "STExtraPlayer") ||
            strstr(n, "PlayerCharacter") || strstr(n, "TrainingAI") ||
            strstr(n, "AICharacter") || strstr(n, "BotPawn"));
}

static bool w2s_landscape(const float m[16], float x, float y, float z,
                          float &sx, float &sy, float &depth_cm) {
    float cx = x * m[0] + y * m[4] + z * m[8]  + m[12];
    float cy = x * m[1] + y * m[5] + z * m[9]  + m[13];
    float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
    if (cw < 10.0f) return false;
    depth_cm = cw;
    float inv = 1.0f / cw;
    sx = 1280.0f + (cx * inv) * 1280.0f;
    sy = 800.0f  - (cy * inv) * 800.0f;
    return (sx >= -400.0f && sx <= 2960.0f && sy >= -400.0f && sy <= 2000.0f);
}
struct GlRenderer {
    GLuint prog = 0;
    GLint loc_pos = -1, loc_col = -1;

    static GLuint compile_shader(GLenum type, const char *src) {
        GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) { glDeleteShader(sh); return 0; }
        return sh;
    }

    bool init(int w, int h) {
        const char *vs =
            "attribute vec2 aPos;\nuniform vec2 uScale;\n"
            "void main(){ gl_Position = vec4(aPos.x*uScale.x-1.0, 1.0-aPos.y*uScale.y, 0.0, 1.0); }\n";
        const char *fs =
            "precision mediump float;\nuniform vec4 uColor;\n"
            "void main(){ gl_FragColor = uColor; }\n";
        GLuint v = compile_shader(GL_VERTEX_SHADER, vs);
        GLuint f = compile_shader(GL_FRAGMENT_SHADER, fs);
        if (!v || !f) return false;
        prog = glCreateProgram();
        glAttachShader(prog, v); glAttachShader(prog, f); glLinkProgram(prog);
        glDeleteShader(v); glDeleteShader(f);
        GLint linked = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &linked);
        if (!linked) return false;
        loc_pos = glGetAttribLocation(prog, "aPos");
        loc_col = glGetUniformLocation(prog, "uColor");
        GLint loc_scale = glGetUniformLocation(prog, "uScale");
        glUseProgram(prog);
        glUniform2f(loc_scale, 2.0f / static_cast<float>(w), 2.0f / static_cast<float>(h));
        glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glLineWidth(3.5f);
        return true;
    }

    void draw_verts(const float *xy, int count, GLenum mode, float r, float g, float b, float a) {
        if (!prog || count <= 0) return;
        glUseProgram(prog);
        glUniform4f(loc_col, r, g, b, a);
        glVertexAttribPointer(loc_pos, 2, GL_FLOAT, GL_FALSE, 0, xy);
        glEnableVertexAttribArray(loc_pos);
        glDrawArrays(mode, 0, count);
        glDisableVertexAttribArray(loc_pos);
    }

    void draw_rect(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        float pts[8] = {x0, y0, x1, y0, x1, y1, x0, y1};
        draw_verts(pts, 4, GL_LINE_LOOP, r, g, b, a);
    }

    void draw_filled(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        float tri[12] = {x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1};
        draw_verts(tri, 6, GL_TRIANGLES, r, g, b, a);
    }

    void draw_circle(float cx, float cy, float radius, float r, float g, float b, float a) {
        constexpr int kSegs = 64;
        float pts[kSegs * 2];
        for (int i = 0; i < kSegs; ++i) {
            float ang = (6.2831853f * static_cast<float>(i)) / static_cast<float>(kSegs);
            pts[i * 2 + 0] = cx + cosf(ang) * radius;
            pts[i * 2 + 1] = cy + sinf(ang) * radius;
        }
        draw_verts(pts, kSegs, GL_LINE_LOOP, r, g, b, a);
    }
};

// --- /dev/uinput Multitouch Proxy (eliminates slot desync & jitter) ---
static pthread_mutex_t g_touch_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_reader_tid{};
static bool g_reader_started = false;
static int g_hw_fd = -1, g_ufd = -1;
static int g_touch_max_x = 15999, g_touch_max_y = 25599;
static int g_hw_slot = 0, g_out_slot = -1, g_hw_down_count = 0;
static bool g_hw_slot_down[9] = {false};
static bool g_aim_down = false, g_out_btn_down = false;
static int32_t g_cur_hw_x = 8000, g_cur_hw_y = 18500, g_track_id = 9600;
static int g_miss_frames = 0;

static void proxy_emit(uint16_t type, uint16_t code, int32_t val) {
    if (g_ufd < 0) return;
    struct input_event ev{};
    gettimeofday(&ev.time, nullptr);
    ev.type = type; ev.code = code; ev.value = val;
    (void)write(g_ufd, &ev, sizeof(ev));
}

static void proxy_sync_btn() {
    bool want = (g_hw_down_count > 0) || g_aim_down;
    if (want != g_out_btn_down) {
        proxy_emit(EV_KEY, BTN_TOUCH, want ? 1 : 0);
        g_out_btn_down = want;
    }
}

static void *hw_reader_loop(void *) {
    struct input_event ev{};
    while (g_running && g_hw_fd >= 0) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(g_hw_fd, &rfds);
        struct timeval tv{0, 100000};
        if (select(g_hw_fd + 1, &rfds, nullptr, nullptr, &tv) <= 0) continue;
        while (read(g_hw_fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev))) {
            pthread_mutex_lock(&g_touch_mtx);
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_MT_SLOT) {
                    g_hw_slot = (ev.value >= 0 && ev.value < 9) ? ev.value : 0;
                    if (g_out_slot != g_hw_slot) {
                        proxy_emit(EV_ABS, ABS_MT_SLOT, g_hw_slot);
                        g_out_slot = g_hw_slot;
                    }
                } else {
                    if (g_out_slot != g_hw_slot) {
                        proxy_emit(EV_ABS, ABS_MT_SLOT, g_hw_slot);
                        g_out_slot = g_hw_slot;
                    }
                    if (ev.code == ABS_MT_TRACKING_ID) {
                        if (ev.value >= 0 && !g_hw_slot_down[g_hw_slot]) {
                            g_hw_slot_down[g_hw_slot] = true; ++g_hw_down_count;
                        } else if (ev.value == -1 && g_hw_slot_down[g_hw_slot]) {
                            g_hw_slot_down[g_hw_slot] = false;
                            if (g_hw_down_count > 0) --g_hw_down_count;
                        }
                    }
                    proxy_emit(ev.type, ev.code, ev.value);
                }
            } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                proxy_sync_btn();
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                proxy_sync_btn();
                proxy_emit(EV_SYN, SYN_REPORT, 0);
            } else {
                proxy_emit(ev.type, ev.code, ev.value);
            }
            pthread_mutex_unlock(&g_touch_mtx);
        }
    }
    return nullptr;
}

static bool touch_proxy_start() {
    char path[64], name[128];
    for (int i = 0; i < 32; ++i) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 &&
            strstr(name, "NVTCapacitiveTouchScreen") != nullptr) {
            struct input_absinfo ax{}, ay{};
            if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 &&
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 &&
                ax.maximum > 0 && ay.maximum > 0) {
                g_hw_fd = fd;
                g_touch_max_x = ax.maximum;
                g_touch_max_y = ay.maximum;
                break;
            }
        }
        close(fd);
    }
    if (g_hw_fd < 0) return false;

    g_ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (g_ufd < 0) { close(g_hw_fd); g_hw_fd = -1; return false; }

    ioctl(g_ufd, UI_SET_EVBIT, EV_SYN);
    ioctl(g_ufd, UI_SET_EVBIT, EV_KEY);
    ioctl(g_ufd, UI_SET_EVBIT, EV_ABS);
    ioctl(g_ufd, UI_SET_KEYBIT, BTN_TOUCH);
    ioctl(g_ufd, UI_SET_KEYBIT, KEY_WAKEUP);
    ioctl(g_ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_SLOT);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_TOUCH_MAJOR);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_POSITION_X);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
    ioctl(g_ufd, UI_SET_ABSBIT, ABS_MT_PRESSURE);

    struct uinput_user_dev uidev{};
    snprintf(uidev.name, UINPUT_MAX_NAME_SIZE, "kdisp_touch");
    uidev.id.bustype = BUS_VIRTUAL; uidev.id.vendor = 0x1; uidev.id.product = 0x1; uidev.id.version = 1;
    uidev.absmin[ABS_MT_SLOT] = 0; uidev.absmax[ABS_MT_SLOT] = 9;
    uidev.absmin[ABS_MT_TOUCH_MAJOR] = 0; uidev.absmax[ABS_MT_TOUCH_MAJOR] = 255;
    uidev.absmin[ABS_MT_POSITION_X] = 0; uidev.absmax[ABS_MT_POSITION_X] = g_touch_max_x;
    uidev.absmin[ABS_MT_POSITION_Y] = 0; uidev.absmax[ABS_MT_POSITION_Y] = g_touch_max_y;
    uidev.absmin[ABS_MT_TRACKING_ID] = 0; uidev.absmax[ABS_MT_TRACKING_ID] = 65535;
    uidev.absmin[ABS_MT_PRESSURE] = 0; uidev.absmax[ABS_MT_PRESSURE] = 1000;

    if (write(g_ufd, &uidev, sizeof(uidev)) != static_cast<ssize_t>(sizeof(uidev)) ||
        ioctl(g_ufd, UI_DEV_CREATE) != 0) {
        close(g_ufd); g_ufd = -1; close(g_hw_fd); g_hw_fd = -1; return false;
    }
    usleep(300000);
    if (ioctl(g_hw_fd, EVIOCGRAB, 1) != 0) {
        ioctl(g_ufd, UI_DEV_DESTROY); close(g_ufd); g_ufd = -1;
        close(g_hw_fd); g_hw_fd = -1; return false;
    }
    if (pthread_create(&g_reader_tid, nullptr, hw_reader_loop, nullptr) == 0) {
        g_reader_started = true;
    }
    return g_reader_started;
}

static void release_aim_slot() {
    pthread_mutex_lock(&g_touch_mtx);
    if (g_aim_down && g_ufd >= 0) {
        if (g_out_slot != 9) { proxy_emit(EV_ABS, ABS_MT_SLOT, 9); g_out_slot = 9; }
        proxy_emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
        proxy_emit(EV_ABS, ABS_MT_PRESSURE, 0);
        proxy_emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        g_aim_down = false;
        proxy_sync_btn();
        proxy_emit(EV_SYN, SYN_REPORT, 0);
    }
    pthread_mutex_unlock(&g_touch_mtx);
}

static void touch_proxy_stop() {
    g_running = 0;
    if (g_reader_started) { pthread_join(g_reader_tid, nullptr); g_reader_started = false; }
    release_aim_slot();
    if (g_hw_fd >= 0) { ioctl(g_hw_fd, EVIOCGRAB, 0); close(g_hw_fd); g_hw_fd = -1; }
    if (g_ufd >= 0) { ioctl(g_ufd, UI_DEV_DESTROY); close(g_ufd); g_ufd = -1; }
}

static void apply_soft_aim_delta(float dx_px, float dy_px, const AimConfig &cfg) {
    if (!cfg.enable_touch || g_ufd < 0) { release_aim_slot(); return; }
    if (cfg.require_touch && g_hw_down_count == 0) { release_aim_slot(); return; }
    g_miss_frames = 0;

    // Hold finger quietly inside deadzone instead of spamming down/up
    if (hypotf(dx_px, dy_px) < cfg.deadzone_px) return;

    float gain = 1.0f - cfg.smooth;
    float pull_x = dx_px * gain * cfg.sign_x;
    float pull_y = dy_px * gain * cfg.sign_y;
    float mag = hypotf(pull_x, pull_y);
    if (mag > cfg.max_step_px && mag > 0.001f) {
        float sc = cfg.max_step_px / mag; pull_x *= sc; pull_y *= sc;
    }

    float scale_x = static_cast<float>(g_touch_max_x) / 1600.0f;
    float scale_y = static_cast<float>(g_touch_max_y) / 2560.0f;
    int32_t step_hw_x = static_cast<int32_t>(lroundf(-pull_y * scale_x * cfg.touch_sens));
    int32_t step_hw_y = static_cast<int32_t>(lroundf( pull_x * scale_y * cfg.touch_sens));
    if (step_hw_x == 0 && step_hw_y == 0) return;

    int32_t anchor_x = g_touch_max_x / 2;
    int32_t anchor_y = static_cast<int32_t>(g_touch_max_y * 0.72f);

    pthread_mutex_lock(&g_touch_mtx);
    if (g_aim_down && (abs(g_cur_hw_x - anchor_x) > 4500 || abs(g_cur_hw_y - anchor_y) > 5500)) {
        if (g_out_slot != 9) { proxy_emit(EV_ABS, ABS_MT_SLOT, 9); g_out_slot = 9; }
        proxy_emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
        proxy_emit(EV_ABS, ABS_MT_PRESSURE, 0);
        proxy_emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        g_aim_down = false;
        proxy_sync_btn();
        proxy_emit(EV_SYN, SYN_REPORT, 0);
    }

    if (!g_aim_down) {
        g_cur_hw_x = anchor_x; g_cur_hw_y = anchor_y;
        if (++g_track_id > 60000) g_track_id = 9600;
        if (g_out_slot != 9) { proxy_emit(EV_ABS, ABS_MT_SLOT, 9); g_out_slot = 9; }
        proxy_emit(EV_ABS, ABS_MT_TRACKING_ID, g_track_id);
        proxy_emit(EV_ABS, ABS_MT_POSITION_X, g_cur_hw_x);
        proxy_emit(EV_ABS, ABS_MT_POSITION_Y, g_cur_hw_y);
        proxy_emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 6);
        proxy_emit(EV_ABS, ABS_MT_PRESSURE, 1);
        g_aim_down = true;
        proxy_sync_btn();
        proxy_emit(EV_SYN, SYN_REPORT, 0);
    }

    g_cur_hw_x += step_hw_x;
    g_cur_hw_y += step_hw_y;
    if (g_out_slot != 9) { proxy_emit(EV_ABS, ABS_MT_SLOT, 9); g_out_slot = 9; }
    proxy_emit(EV_ABS, ABS_MT_POSITION_X, g_cur_hw_x);
    proxy_emit(EV_ABS, ABS_MT_POSITION_Y, g_cur_hw_y);
    proxy_emit(EV_ABS, ABS_MT_TOUCH_MAJOR, 6);
    proxy_emit(EV_ABS, ABS_MT_PRESSURE, 1);
    proxy_sync_btn();
    proxy_emit(EV_SYN, SYN_REPORT, 0);
    pthread_mutex_unlock(&g_touch_mtx);
}
template <typename T>
static bool load_sym(void *lib, const char *sym, T &out) {
    out = reinterpret_cast<T>(dlsym(lib, sym));
    return out != nullptr;
}

static ANativeWindow *extract_native_window(void *surface_obj) {
    if (!surface_obj) return nullptr;
    auto *base = reinterpret_cast<uint8_t *>(surface_obj);
    for (size_t off = 0; off <= 256; off += 4) {
        uint32_t magic = 0;
        memcpy(&magic, base + off, sizeof(magic));
        if (magic == 0x5f776e64) return reinterpret_cast<ANativeWindow *>(base + off);
    }
    return nullptr;
}

int main(int argc, char **argv) {
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    AimConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--no-touch") == 0) cfg.enable_touch = false;
        else if (strcmp(argv[i], "--require-touch") == 0) cfg.require_touch = true;
        else if (strcmp(argv[i], "--flip-x") == 0) cfg.sign_x = -1.0f;
        else if (strcmp(argv[i], "--flip-y") == 0) cfg.sign_y = -1.0f;
        else if (strcmp(argv[i], "--fov") == 0 && i + 1 < argc) cfg.fov_px = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--sens") == 0 && i + 1 < argc) cfg.touch_sens = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--smooth") == 0 && i + 1 < argc) cfg.smooth = strtof(argv[++i], nullptr);
    }

    g_bgmi_pid = find_pid("com.pubg.imobile");
    if (g_bgmi_pid <= 0) { printf("FAIL: com.pubg.imobile is not running\n"); return 1; }
    g_drv_fd = open("/dev/kdisp_sync", O_RDWR);
    if (g_drv_fd < 0) { printf("FAIL: open /dev/kdisp_sync failed (%s)\n", strerror(errno)); return 1; }

    kdisp_mod_req mreq{};
    mreq.pid = g_bgmi_pid;
    strncpy(mreq.name, "libUE4.so", sizeof(mreq.name) - 1);
    if (ioctl(g_drv_fd, KDISP_IOC_MOD_BASE, &mreq) != 0) { printf("FAIL: libUE4.so lookup failed\n"); close(g_drv_fd); return 1; }
    uint64_t ue4_base = mreq.base;

    if (cfg.enable_touch && !touch_proxy_start()) {
        printf("WARN: uinput proxy failed; continuing ESP-only\n");
        cfg.enable_touch = false;
    }
    printf("Connected: PID=%d libUE4=0x%llX fov=%.0f sens=%.2f uinput=%s\n",
           g_bgmi_pid, static_cast<unsigned long long>(ue4_base),
           cfg.fov_px, cfg.touch_sens, cfg.enable_touch ? "ON" : "OFF");

    void *libbinder = dlopen("/system/lib64/libbinder.so", RTLD_NOW);
    void *libutils  = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    void *libgui    = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    if (!libbinder || !libutils || !libgui) { touch_proxy_stop(); printf("FAIL: dlopen failed\n"); return 1; }

    using PsSelfFn = StrongPtr (*)();
    using PsStartPoolFn = void (*)(void *);
    using String8CtorFn = void (*)(void *, const char *);
    using IncStrongFn = void (*)(const void *, const void *);
    using SccCtorFn = void (*)(void *);
    using MetaCtorFn = void (*)(void *);
    using CreateSurfaceCheckedFn = int32_t (*)(void *, const void *, uint32_t, uint32_t, int32_t, StrongPtr *, int32_t, const StrongPtr *, void *, uint32_t *);
    using GetSurfaceFn = StrongPtr (*)(void *);
    using TxCtorFn = void (*)(void *);
    using TxSetLayerFn = void *(*)(void *, const StrongPtr *, int32_t);
    using TxSetLayerStackFn = void *(*)(void *, const StrongPtr *, uint32_t);
    using TxSetPosFn = void *(*)(void *, const StrongPtr *, float, float);
    using TxSetCropFn = void *(*)(void *, const StrongPtr *, const int32_t *);
    using TxSetAlphaFn = void *(*)(void *, const StrongPtr *, float);
    using TxSetFlagsFn = void *(*)(void *, const StrongPtr *, uint32_t, uint32_t);
    using TxSetTrustedFn = void *(*)(void *, const StrongPtr *, bool);
    using TxShowFn = void *(*)(void *, const StrongPtr *);
    using TxApplyFn = int32_t (*)(void *, bool, bool);

    PsSelfFn ps_self = nullptr; PsStartPoolFn ps_start_pool = nullptr;
    String8CtorFn str8_ctor = nullptr; IncStrongFn inc_strong = nullptr;
    SccCtorFn scc_ctor = nullptr; MetaCtorFn meta_ctor = nullptr;
    CreateSurfaceCheckedFn create_checked = nullptr; GetSurfaceFn get_surface = nullptr;
    TxCtorFn tx_ctor = nullptr; TxSetLayerFn tx_set_layer = nullptr;
    TxSetLayerStackFn tx_set_stack = nullptr; TxSetPosFn tx_set_pos = nullptr;
    TxSetCropFn tx_set_crop = nullptr; TxSetAlphaFn tx_set_alpha = nullptr;
    TxSetFlagsFn tx_set_flags = nullptr; TxSetTrustedFn tx_set_trusted = nullptr;
    TxShowFn tx_show = nullptr; TxApplyFn tx_apply = nullptr;

    bool ok = true;
    ok &= load_sym(libbinder, "_ZN7android12ProcessState4selfEv", ps_self);
    ok &= load_sym(libbinder, "_ZN7android12ProcessState15startThreadPoolEv", ps_start_pool);
    ok &= load_sym(libutils,  "_ZN7android7String8C1EPKc", str8_ctor);
    ok &= load_sym(libutils,  "_ZNK7android7RefBase9incStrongEPKv", inc_strong);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClientC1Ev", scc_ctor);
    ok &= load_sym(libgui,    "_ZN7android3gui13LayerMetadataC1Ev", meta_ctor);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7String8EjjiPNS_2spINS_14SurfaceControlEEEiRKNS4_INS_7IBinderEEENS_3gui13LayerMetadataEPj", create_checked);
    ok &= load_sym(libgui, "_ZN7android14SurfaceControl10getSurfaceEv", get_surface);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11TransactionC1Ev", tx_ctor);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi", tx_set_layer);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction13setLayerStackERKNS_2spINS_14SurfaceControlEEENS_2ui10LayerStackE", tx_set_stack);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction11setPositionERKNS_2spINS_14SurfaceControlEEEff", tx_set_pos);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction7setCropERKNS_2spINS_14SurfaceControlEEERKNS_4RectE", tx_set_crop);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setAlphaERKNS_2spINS_14SurfaceControlEEEf", tx_set_alpha);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction8setFlagsERKNS_2spINS_14SurfaceControlEEEjj", tx_set_flags);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction17setTrustedOverlayERKNS_2spINS_14SurfaceControlEEEb", tx_set_trusted);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2spINS_14SurfaceControlEEE", tx_show);
    ok &= load_sym(libgui, "_ZN7android21SurfaceComposerClient11Transaction5applyEbb", tx_apply);
    if (!ok) { touch_proxy_stop(); printf("FAIL: missing SurfaceFlinger symbols\n"); return 1; }

    StrongPtr ps = ps_self();
    if (ps.ptr) ps_start_pool(ps.ptr);
    void *client = calloc(1, 1024); scc_ctor(client); inc_strong(client, client);
    alignas(8) uint8_t name_buf[64] = {0}; str8_ctor(name_buf, "kdisp_ovl");
    alignas(16) uint8_t meta_buf[256] = {0}; meta_ctor(meta_buf);

    constexpr uint32_t kSurfW = 2560, kSurfH = 1600;
    StrongPtr sc{}, no_parent{};
    if (create_checked(client, name_buf, kSurfW, kSurfH, WINDOW_FORMAT_RGBA_8888, &sc, 0, &no_parent, meta_buf, nullptr) != 0 || !sc.ptr) {
        touch_proxy_stop(); printf("FAIL: createSurfaceChecked failed\n"); return 1;
    }

    const int32_t crop[4] = {0, 0, static_cast<int32_t>(kSurfW), static_cast<int32_t>(kSurfH)};
    void *tx = calloc(1, 4096); tx_ctor(tx);
    tx_set_layer(tx, &sc, 0x7fffffff); tx_set_stack(tx, &sc, 0);
    tx_set_pos(tx, &sc, 0.0f, 0.0f); tx_set_crop(tx, &sc, crop);
    tx_set_alpha(tx, &sc, 1.0f); tx_set_trusted(tx, &sc, true);
    tx_set_flags(tx, &sc, 0, 1); tx_show(tx, &sc); tx_apply(tx, true, false);

    StrongPtr surf = get_surface(sc.ptr);
    ANativeWindow *win = extract_native_window(surf.ptr);
    if (!win) { touch_proxy_stop(); printf("FAIL: ANativeWindow not found\n"); return 1; }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, nullptr, nullptr);
    const EGLint cfg_attribs[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig egl_cfg = nullptr; EGLint num_cfg = 0, fmt = 0;
    eglChooseConfig(dpy, cfg_attribs, &egl_cfg, 1, &num_cfg);
    eglGetConfigAttrib(dpy, egl_cfg, EGL_NATIVE_VISUAL_ID, &fmt);
    ANativeWindow_setBuffersGeometry(win, kSurfW, kSurfH, fmt);

    EGLSurface egl_surf = eglCreateWindowSurface(dpy, egl_cfg, win, nullptr);
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext egl_ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attribs);
    eglMakeCurrent(dpy, egl_surf, egl_surf, egl_ctx);

    EGLint sw = 0, sh = 0;
    eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &sw);
    eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &sh);
    GlRenderer glr{};
    if (!glr.init(sw, sh)) { touch_proxy_stop(); printf("FAIL: GLES2 shader init failed\n"); return 1; }
    printf("EGL Overlay %dx%d active (Ctrl+C to stop)...\n", sw, sh);
    fflush(stdout);
    constexpr float kCenterX = 1280.0f, kCenterY = 800.0f;
    time_t last_log = 0;
while (g_running) {
        if (kill(g_bgmi_pid, 0) != 0) {
            g_bgmi_pid = find_pid("com.pubg.imobile");
            if (g_bgmi_pid > 0) {
                kdisp_mod_req m2{}; m2.pid = g_bgmi_pid;
                strncpy(m2.name, "libUE4.so", sizeof(m2.name) - 1);
                if (ioctl(g_drv_fd, KDISP_IOC_MOD_BASE, &m2) == 0) ue4_base = m2.base;
            }
        }

        glViewport(0, 0, sw, sh);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glr.draw_circle(kCenterX, kCenterY, cfg.fov_px, 0.0f, 1.0f, 0.55f, 0.85f);
        glr.draw_filled(kCenterX - 20.0f, kCenterY - 2.0f, kCenterX + 20.0f, kCenterY + 2.0f, 1.0f, 1.0f, 1.0f, 0.95f);
        glr.draw_filled(kCenterX - 2.0f, kCenterY - 20.0f, kCenterX + 2.0f, kCenterY + 20.0f, 1.0f, 1.0f, 1.0f, 0.95f);

        float best_dx = 0.0f, best_dy = 0.0f, best_fov_dist = cfg.fov_px;
        bool has_target = false;
        int32_t actor_count = 0; int pawns_seen = 0, boxes_drawn = 0;

        if (g_bgmi_pid > 0 && ue4_base != 0) {
            uint64_t gn_p1 = read_val<uint64_t>(ue4_base + 0xEDDC120ULL);
            uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + 0x110ULL) : 0;
            uint64_t gw_p1 = read_val<uint64_t>(ue4_base + 0xF386000ULL);
            uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 - 0x20ULL) : 0;
            uint64_t level = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + 0x30ULL) : 0;
            uint64_t vm_p1 = read_val<uint64_t>(ue4_base + 0xF35CE70ULL);
            uint64_t vbase = is_valid_ptr(vm_p1) ? read_val<uint64_t>(vm_p1 + 0xC0ULL) : 0;
            float vmat[16] = {0};
            bool has_vmat = is_valid_ptr(vbase) && read_mem(vbase + 0x9D0ULL, vmat, sizeof(vmat));
            uint64_t actors = is_valid_ptr(level) ? read_val<uint64_t>(level + 0xA0ULL) : 0;
            actor_count = is_valid_ptr(level) ? read_val<int32_t>(level + 0xA8ULL) : 0;

            if (is_valid_ptr(gnames) && is_valid_ptr(actors) && has_vmat && actor_count > 0 && actor_count <= 15000) {
                for (int i = 0; i < actor_count; ++i) {
                    uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
                    if (!is_valid_ptr(act)) continue;
                    char cname[96];
                    if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), cname, sizeof(cname))) continue;
                    if (!is_pawn_class(cname)) continue;
                    ++pawns_seen;

                    uint64_t root = read_val<uint64_t>(act + 0x150ULL);
                    if (!is_valid_ptr(root)) continue;
                    float pos[3] = {0};
                    if (!read_mem(root + 0x128ULL, pos, sizeof(pos))) continue;
                    float hp = read_val<float>(act + 0xE70ULL);
                    if (hp <= 0.0f || hp > 250.0f) continue;

                    float foot_x = 0.0f, foot_y = 0.0f, foot_depth = 0.0f;
                    float head_x = 0.0f, head_y = 0.0f, head_depth = 0.0f;
                    if (!w2s_landscape(vmat, pos[0], pos[1], pos[2] - 88.0f, foot_x, foot_y, foot_depth)) continue;
                    if (!w2s_landscape(vmat, pos[0], pos[1], pos[2] + 92.0f, head_x, head_y, head_depth)) continue;
                    if (foot_depth < 380.0f) continue;

                    float box_h = fabsf(foot_y - head_y);
                    if (box_h < 6.0f || box_h > 1400.0f) continue;
                    float box_w = box_h * 0.48f;
                    float top_y = (head_y < foot_y) ? head_y : foot_y;
                    float bot_y = (head_y > foot_y) ? head_y : foot_y;
                    float left_x = head_x - box_w * 0.5f, right_x = head_x + box_w * 0.5f;

                    glr.draw_rect(left_x, top_y, right_x, bot_y, 1.0f, 0.2f, 0.2f, 0.95f);
                    float ratio = (hp > 100.0f) ? 1.0f : (hp / 100.0f);
                    float bar_h = (bot_y - top_y) * ratio;
                    glr.draw_filled(left_x - 10.0f, top_y, left_x - 4.0f, bot_y, 0.0f, 0.0f, 0.0f, 0.6f);
                    glr.draw_filled(left_x - 10.0f, bot_y - bar_h, left_x - 4.0f, bot_y, 0.1f, 1.0f, 0.3f, 0.95f);
                    ++boxes_drawn;

                    float dx = head_x - kCenterX;
                    float dy = (top_y + (bot_y - top_y) * (1.0f - cfg.aim_height_ratio)) - kCenterY;
                    float d_fov = hypotf(dx, dy);
                    if (d_fov <= best_fov_dist) { best_fov_dist = d_fov; best_dx = dx; best_dy = dy; has_target = true; }
                }
            }
        }

        if (has_target) {
            apply_soft_aim_delta(best_dx, best_dy, cfg);
        } else if (++g_miss_frames >= 10) {
            release_aim_slot();
        }

        time_t now = time(nullptr);
        if (now - last_log >= 2) {
            printf("[LIVE] actors=%d pawns=%d boxes=%d target=%s\n",
                   actor_count, pawns_seen, boxes_drawn, has_target ? "LOCK" : "NONE");
            fflush(stdout);
            last_log = now;
        }
        eglSwapBuffers(dpy, egl_surf);
        usleep(16600);
    }

    touch_proxy_stop();
    void *tx_hide = calloc(1, 4096); tx_ctor(tx_hide);
    tx_set_flags(tx_hide, &sc, 1, 1); tx_apply(tx_hide, true, false);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, egl_surf); eglDestroyContext(dpy, egl_ctx); eglTerminate(dpy);
    if (g_drv_fd >= 0) close(g_drv_fd);
    printf("Exited cleanly and hid overlay.\n");
    return 0;
}
