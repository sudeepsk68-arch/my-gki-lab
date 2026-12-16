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
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct kdisp_read_req { int32_t pid; uint32_t size; uint64_t addr; uint64_t buf; };
struct kdisp_mod_req  { int32_t pid; uint32_t reserved; uint64_t base; char name[64]; };
#define KDISP_IOC_MAGIC    'K'
#define KDISP_IOC_READ_MEM _IOWR(KDISP_IOC_MAGIC, 1, struct kdisp_read_req)
#define KDISP_IOC_MOD_BASE _IOWR(KDISP_IOC_MAGIC, 2, struct kdisp_mod_req)

struct StrongPtr {
    void *ptr;
    StrongPtr() : ptr(nullptr) {}
    StrongPtr(const StrongPtr &o) : ptr(o.ptr) {}
    ~StrongPtr() {}
};

struct Vec3 {
    float x, y, z;
};

struct FTransform {
    float rot[4];   // x, y, z, w
    float trans[3]; // x, y, z
    float scale[3]; // x, y, z
};

struct MbConfig {
    float fov_px = 220.0f;
    float max_dist_m = 350.0f;
    int head_bone_idx = 8;      // Upper neck/head bone in BoneArray (count=65)
    int chest_bone_idx = 5;     // Mid/upper torso bone
    bool prefer_head = true;
    bool draw_bones = true;
};

enum FNameTag : uint8_t {
    FN_UNKNOWN = 0,
    FN_IGNORE  = 1,
    FN_PAWN    = 2,
    FN_PC      = 3
};

struct FNameCacheEntry {
    uint32_t id;
    uint8_t tag;
};

struct ActorMetaCache {
    uint64_t pawn;
    int32_t team_id;
    char name[36];
    time_t updated_at;
};

static constexpr int kFNameCacheSize = 2048;
static constexpr int kActorCacheSize = 128;
static FNameCacheEntry g_fn_cache[kFNameCacheSize] = {};
static ActorMetaCache  g_actor_cache[kActorCacheSize] = {};
static uint32_t g_c2w_offset = 0;

static volatile sig_atomic_t g_running = 1;
static int   g_drv_fd   = -1;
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
    for (uint32_t done = 0; done < size; ) {
        uint32_t chunk = (size - done > 2048) ? 2048 : (size - done);
        kdisp_read_req req{g_bgmi_pid, chunk, c + done, reinterpret_cast<uint64_t>(dst + done)};
        if (ioctl(g_drv_fd, KDISP_IOC_READ_MEM, &req) != 0) return false;
        done += chunk;
    }
    return true;
}

template <typename T>
static T read_val(uint64_t addr) { T v{}; read_mem(addr, &v, sizeof(v)); return v; }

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
    if (!is_valid_ptr(entry) || !read_mem(entry + 0x0CULL, out, static_cast<uint32_t>(max_len - 1))) return false;
    out[max_len - 1] = '\0';
    size_t len = strlen(out);
    if (len < 3) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isprint(static_cast<unsigned char>(out[i]))) return false;
    }
    return true;
}

static uint8_t classify_actor_id(uint64_t gnames_arr, uint32_t id) {
    if (id == 0 || id > 2000000) return FN_IGNORE;
    uint32_t slot = id % kFNameCacheSize;
    if (g_fn_cache[slot].id == id && g_fn_cache[slot].tag != FN_UNKNOWN) {
        return g_fn_cache[slot].tag;
    }

    char n[96];
    uint8_t tag = FN_IGNORE;
    if (read_fname(gnames_arr, id, n, sizeof(n))) {
        if (strstr(n, "PlayerController") != nullptr) {
            tag = FN_PC;
        } else if (!strstr(n, "Mgr") && !strstr(n, "Manager") && !strstr(n, "Component") &&
                   !strstr(n, "Controller") && !strstr(n, "State") && !strstr(n, "Mode") &&
                   !strstr(n, "HUD") && !strstr(n, "Spawner") && !strstr(n, "Proxy") &&
                   !strstr(n, "Data") && !strstr(n, "Camera") && !strstr(n, "Anim") &&
                   !strstr(n, "Bullet")) {
            if (strstr(n, "BP_PlayerPawn") || strstr(n, "STExtraPlayer") ||
                strstr(n, "PlayerCharacter") || strstr(n, "TrainingAI") ||
                strstr(n, "AICharacter") || strstr(n, "BotPawn")) {
                tag = FN_PAWN;
            }
        }
    }

    g_fn_cache[slot].id = id;
    g_fn_cache[slot].tag = tag;
    return tag;
}

static int32_t read_team_id_raw(uint64_t pawn) {
    int32_t tid = read_val<int32_t>(pawn + 0x938ULL);
    if (tid > 0 && tid < 10000) return tid;
    int32_t alt = read_val<int32_t>(pawn + 0x9A8ULL);
    return (alt > 0 && alt < 1000) ? alt : 0;
}

static void read_player_name_raw(uint64_t pawn, char *out, size_t max_len) {
    uint64_t data = read_val<uint64_t>(pawn + 0x960ULL);
    int32_t count = read_val<int32_t>(pawn + 0x968ULL);
    int32_t maxc  = read_val<int32_t>(pawn + 0x96CULL);
    if (is_valid_ptr(data) && count >= 2 && count <= 32 && maxc >= count && maxc <= 64) {
        uint16_t raw[33] = {0};
        if (read_mem(data, raw, static_cast<uint32_t>(count * 2))) {
            size_t pos = 0;
            for (int i = 0; i < count && pos + 1 < max_len; ++i) {
                if (raw[i] == 0) break;
                out[pos++] = (raw[i] >= 32 && raw[i] <= 126) ? static_cast<char>(raw[i]) : '?';
            }
            out[pos] = '\0';
            if (pos >= 2) return;
        }
    }
    strncpy(out, "PLAYER", max_len - 1);
    out[max_len - 1] = '\0';
}

static const ActorMetaCache &get_cached_meta(uint64_t pawn, time_t now) {
    int slot = -1, oldest_slot = 0;
    for (int i = 0; i < kActorCacheSize; ++i) {
        if (g_actor_cache[i].pawn == pawn) { slot = i; break; }
        if (g_actor_cache[i].pawn == 0 && slot < 0) slot = i;
        if (g_actor_cache[i].updated_at < g_actor_cache[oldest_slot].updated_at) oldest_slot = i;
    }
    if (slot < 0) slot = oldest_slot;
    ActorMetaCache &entry = g_actor_cache[slot];
    if (entry.pawn != pawn || (now - entry.updated_at) >= 1) {
        entry.pawn = pawn;
        entry.team_id = read_team_id_raw(pawn);
        read_player_name_raw(pawn, entry.name, sizeof(entry.name));
        entry.updated_at = now;
    }
    return entry;
}

static bool is_valid_ftransform(const FTransform &ft) {
    for (int i = 0; i < 4; ++i) if (!std::isfinite(ft.rot[i])) return false;
    for (int i = 0; i < 3; ++i) if (!std::isfinite(ft.trans[i]) || !std::isfinite(ft.scale[i])) return false;
    float qlen = ft.rot[0] * ft.rot[0] + ft.rot[1] * ft.rot[1] +
                 ft.rot[2] * ft.rot[2] + ft.rot[3] * ft.rot[3];
    return (fabsf(qlen - 1.0f) < 0.08f &&
            fabsf(ft.scale[0] - 1.0f) < 0.15f &&
            fabsf(ft.scale[1] - 1.0f) < 0.15f &&
            fabsf(ft.scale[2] - 1.0f) < 0.15f);
}

static uint32_t resolve_c2w_offset(uint64_t mesh, const Vec3 &root_pos) {
    if (g_c2w_offset != 0) return g_c2w_offset;
    uint8_t mbuf[0x280] = {0};
    if (!read_mem(mesh, mbuf, sizeof(mbuf))) return 0;

    for (uint32_t off = 0x180; off <= 0x240; off += 0x10) {
        FTransform ft{};
        memcpy(&ft, mbuf + off, sizeof(ft));
        if (is_valid_ftransform(ft) &&
            fabsf(ft.trans[0] - root_pos.x) < 250.0f &&
            fabsf(ft.trans[1] - root_pos.y) < 250.0f) {
            g_c2w_offset = off;
            printf("[OK] Resolved Mesh ComponentToWorld at +0x%X\n", g_c2w_offset);
            fflush(stdout);
            return g_c2w_offset;
        }
    }
    return 0;
}

static Vec3 transform_point(const FTransform &c2w, const Vec3 &local) {
    float sx = local.x * c2w.scale[0];
    float sy = local.y * c2w.scale[1];
    float sz = local.z * c2w.scale[2];

    float qx = c2w.rot[0], qy = c2w.rot[1], qz = c2w.rot[2], qw = c2w.rot[3];
    float tx = 2.0f * (qy * sz - qz * sy);
    float ty = 2.0f * (qz * sx - qx * sz);
    float tz = 2.0f * (qx * sy - qy * sx);

    return {
        c2w.trans[0] + sx + qw * tx + (qy * tz - qz * ty),
        c2w.trans[1] + sy + qw * ty + (qz * tx - qx * tz),
        c2w.trans[2] + sz + qw * tz + (qx * ty - qy * tx)
    };
}

static bool read_bone_world_pos(uint64_t mesh, const FTransform &c2w, int bone_idx, Vec3 &out_world) {
    if (!is_valid_ptr(mesh) || bone_idx < 0) return false;
    uint64_t bone_arr = read_val<uint64_t>(mesh + 0xA30ULL);
    int32_t bone_cnt = read_val<int32_t>(mesh + 0xA38ULL);
    if (!is_valid_ptr(bone_arr) || bone_idx >= bone_cnt || bone_cnt > 256) return false;

    FTransform bone{};
    if (!read_mem(bone_arr + static_cast<uint64_t>(bone_idx) * sizeof(FTransform), &bone, sizeof(bone))) {
        return false;
    }

    Vec3 comp_pos{bone.trans[0], bone.trans[1], bone.trans[2]};
    out_world = transform_point(c2w, comp_pos);
    return std::isfinite(out_world.x) && std::isfinite(out_world.y) && std::isfinite(out_world.z);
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

static const uint8_t *get_glyph_5x7(char c) {
    c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    static const uint8_t kSpace[7] = {0,0,0,0,0,0,0};
    static const uint8_t kDigits[10][7] = {
        {14,17,19,21,25,17,14},{4,12,4,4,4,4,14},{14,17,1,2,4,8,31},
        {31,2,4,2,1,17,14},{2,6,10,18,31,2,2},{31,16,30,1,1,17,14},
        {6,8,16,30,17,17,14},{31,1,2,4,8,8,8},{14,17,17,14,17,17,14},{14,17,17,15,1,2,12}
    };
    static const uint8_t kAlpha[26][7] = {
        {14,17,17,31,17,17,17},{30,17,17,30,17,17,30},{14,17,16,16,16,17,14},
        {28,18,17,17,17,18,28},{31,16,16,30,16,16,31},{31,16,16,30,16,16,16},
        {14,17,16,23,17,17,15},{17,17,17,31,17,17,17},{14,4,4,4,4,4,14},
        {7,2,2,2,2,18,12},{17,18,20,24,20,18,17},{16,16,16,16,16,16,31},
        {17,27,21,21,17,17,17},{17,25,21,19,17,17,17},{14,17,17,17,17,17,14},
        {30,17,17,30,16,16,16},{14,17,17,17,21,18,13},{30,17,17,30,20,18,17},
        {15,16,16,14,1,1,30},{31,4,4,4,4,4,4},{17,17,17,17,17,17,14},
        {17,17,17,17,17,10,4},{17,17,17,21,21,27,17},{17,17,10,4,10,17,17},
        {17,17,10,4,4,4,4},{31,1,2,4,8,16,31}
    };
    static const uint8_t kColon[7]  = {0,4,4,0,4,4,0};
    static const uint8_t kDash[7]   = {0,0,0,14,0,0,0};
    static const uint8_t kLBrack[7] = {14,8,8,8,8,8,14};
    static const uint8_t kRBrack[7] = {14,2,2,2,2,2,14};
    static const uint8_t kQMark[7]  = {14,17,1,2,4,0,4};

    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    if (c >= 'A' && c <= 'Z') return kAlpha[c - 'A'];
    if (c == ':') return kColon;
    if (c == '-') return kDash;
    if (c == '[') return kLBrack;
    if (c == ']') return kRBrack;
    if (c == ' ') return kSpace;
    return kQMark;
}

struct BatchVert {
    float x, y;
    float r, g, b, a;
};

struct GlRenderer {
    GLuint prog = 0;
    GLint loc_pos = -1, loc_col = -1;

    static constexpr int kMaxTriVerts  = 16384;
    static constexpr int kMaxLineVerts = 8192;
    BatchVert tri_buf[kMaxTriVerts];
    BatchVert line_buf[kMaxLineVerts];
    int tri_count  = 0;
    int line_count = 0;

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
            "attribute vec2 aPos;\n"
            "attribute vec4 aCol;\n"
            "uniform vec2 uScale;\n"
            "varying vec4 vCol;\n"
            "void main(){ vCol = aCol; gl_Position = vec4(aPos.x*uScale.x-1.0, 1.0-aPos.y*uScale.y, 0.0, 1.0); }\n";
        const char *fs =
            "precision mediump float;\n"
            "varying vec4 vCol;\n"
            "void main(){ gl_FragColor = vCol; }\n";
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
        loc_col = glGetAttribLocation(prog, "aCol");
        GLint loc_scale = glGetUniformLocation(prog, "uScale");
        if (loc_pos < 0 || loc_col < 0) return false;
        glUseProgram(prog);
        glUniform2f(loc_scale, 2.0f / static_cast<float>(w), 2.0f / static_cast<float>(h));
        glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
        glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glLineWidth(2.0f);
        return true;
    }

    void begin_frame() {
        tri_count = 0;
        line_count = 0;
    }

    void push_tri(float x, float y, float r, float g, float b, float a) {
        if (tri_count < kMaxTriVerts) tri_buf[tri_count++] = {x, y, r, g, b, a};
    }

    void push_line_v(float x, float y, float r, float g, float b, float a) {
        if (line_count < kMaxLineVerts) line_buf[line_count++] = {x, y, r, g, b, a};
    }

    void draw_filled(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        x0 = roundf(x0); y0 = roundf(y0);
        x1 = roundf(x1); y1 = roundf(y1);
        push_tri(x0, y0, r, g, b, a); push_tri(x1, y0, r, g, b, a); push_tri(x1, y1, r, g, b, a);
        push_tri(x0, y0, r, g, b, a); push_tri(x1, y1, r, g, b, a); push_tri(x0, y1, r, g, b, a);
    }

    void draw_line(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        push_line_v(floorf(x0) + 0.5f, floorf(y0) + 0.5f, r, g, b, a);
        push_line_v(floorf(x1) + 0.5f, floorf(y1) + 0.5f, r, g, b, a);
    }

    void draw_circle(float cx, float cy, float radius, float r, float g, float b, float a) {
        constexpr int kSegs = 64;
        for (int i = 0; i < kSegs; ++i) {
            float a0 = (6.2831853f * static_cast<float>(i)) / static_cast<float>(kSegs);
            float a1 = (6.2831853f * static_cast<float>(i + 1)) / static_cast<float>(kSegs);
            draw_line(cx + cosf(a0) * radius, cy + sinf(a0) * radius,
                      cx + cosf(a1) * radius, cy + sinf(a1) * radius, r, g, b, a);
        }
    }

    void draw_corners(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        float cw = roundf((x1 - x0) * 0.26f);
        float ch = roundf((y1 - y0) * 0.20f);
        draw_line(x0, y0, x0 + cw, y0, r, g, b, a); draw_line(x0, y0, x0, y0 + ch, r, g, b, a);
        draw_line(x1, y0, x1 - cw, y0, r, g, b, a); draw_line(x1, y0, x1, y0 + ch, r, g, b, a);
        draw_line(x0, y1, x0 + cw, y1, r, g, b, a); draw_line(x0, y1, x0, y1 - ch, r, g, b, a);
        draw_line(x1, y1, x1 - cw, y1, r, g, b, a); draw_line(x1, y1, x1, y1 - ch, r, g, b, a);
    }

    void draw_text(float x, float y, float scale, const char *str, float r, float g, float b, float a) {
        float cx = x;
        for (size_t idx = 0; str[idx] != '\0'; ++idx) {
            const uint8_t *rows = get_glyph_5x7(str[idx]);
            for (int row = 0; row < 7; ++row) {
                uint8_t bits = rows[row];
                for (int col = 0; col < 5; ++col) {
                    if (bits & (1 << (4 - col))) {
                        float px = cx + col * scale;
                        float py = y + row * scale;
                        draw_filled(px, py, px + scale, py + scale, r, g, b, a);
                    }
                }
            }
            cx += 6.0f * scale;
        }
    }

    void flush() {
        if (!prog) return;
        glUseProgram(prog);
        glEnableVertexAttribArray(loc_pos);
        glEnableVertexAttribArray(loc_col);
        if (tri_count > 0) {
            glVertexAttribPointer(loc_pos, 2, GL_FLOAT, GL_FALSE, sizeof(BatchVert), &tri_buf[0].x);
            glVertexAttribPointer(loc_col, 4, GL_FLOAT, GL_FALSE, sizeof(BatchVert), &tri_buf[0].r);
            glDrawArrays(GL_TRIANGLES, 0, tri_count);
        }
        if (line_count > 0) {
            glVertexAttribPointer(loc_pos, 2, GL_FLOAT, GL_FALSE, sizeof(BatchVert), &line_buf[0].x);
            glVertexAttribPointer(loc_col, 4, GL_FLOAT, GL_FALSE, sizeof(BatchVert), &line_buf[0].r);
            glDrawArrays(GL_LINES, 0, line_count);
        }
        glDisableVertexAttribArray(loc_pos);
        glDisableVertexAttribArray(loc_col);
    }
};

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

    MbConfig cfg{};
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--fov") == 0 && i + 1 < argc) cfg.fov_px = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--dist") == 0 && i + 1 < argc) cfg.max_dist_m = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--bone") == 0 && i + 1 < argc) cfg.head_bone_idx = atoi(argv[++i]);
        else if (strcmp(argv[i], "--chest") == 0) cfg.prefer_head = false;
        else if (strcmp(argv[i], "--no-bones") == 0) cfg.draw_bones = false;
    }

    g_drv_fd = open("/dev/kdisp_sync", O_RDWR);
    if (g_drv_fd < 0) {
        printf("[ERR] open /dev/kdisp_sync failed: %s\n", strerror(errno));
        return 1;
    }

    void *libbinder = dlopen("/system/lib64/libbinder.so", RTLD_NOW);
    void *libutils  = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    void *libgui    = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    if (!libbinder || !libutils || !libgui) {
        printf("[ERR] dlopen failed: %s\n", dlerror());
        close(g_drv_fd);
        return 1;
    }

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
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient20createSurfaceCheckedERKNS_7String8EjjiPNS_2spINS_14SurfaceControlEEEiRKNS4_INS_7IBinderEEENS_3gui13LayerMetadataEPj", create_checked);
    ok &= load_sym(libgui,    "_ZN7android14SurfaceControl10getSurfaceEv", get_surface);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11TransactionC1Ev", tx_ctor);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction8setLayerERKNS_2spINS_14SurfaceControlEEEi", tx_set_layer);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction13setLayerStackERKNS_2spINS_14SurfaceControlEEENS_2ui10LayerStackE", tx_set_stack);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction11setPositionERKNS_2spINS_14SurfaceControlEEEff", tx_set_pos);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction7setCropERKNS_2spINS_14SurfaceControlEEERKNS_4RectE", tx_set_crop);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction8setAlphaERKNS_2spINS_14SurfaceControlEEEf", tx_set_alpha);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction8setFlagsERKNS_2spINS_14SurfaceControlEEEjj", tx_set_flags);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction17setTrustedOverlayERKNS_2spINS_14SurfaceControlEEEb", tx_set_trusted);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction4showERKNS_2spINS_14SurfaceControlEEE", tx_show);
    ok &= load_sym(libgui,    "_ZN7android21SurfaceComposerClient11Transaction5applyEbb", tx_apply);
    if (!ok) {
        printf("[ERR] missing libgui/libbinder symbols\n");
        close(g_drv_fd);
        return 1;
    }

    StrongPtr ps = ps_self();
    if (ps.ptr) ps_start_pool(ps.ptr);
    void *client = calloc(1, 1024); scc_ctor(client); inc_strong(client, client);
    alignas(8) uint8_t name_buf[64] = {0}; str8_ctor(name_buf, "SurfaceView");
    alignas(16) uint8_t meta_buf[256] = {0}; meta_ctor(meta_buf);

    constexpr uint32_t kSurfW = 2560, kSurfH = 1600;
    StrongPtr sc{}, no_parent{};
    if (create_checked(client, name_buf, kSurfW, kSurfH, WINDOW_FORMAT_RGBA_8888, &sc, 0, &no_parent, meta_buf, nullptr) != 0 || !sc.ptr) {
        printf("[ERR] createSurfaceChecked failed\n");
        close(g_drv_fd);
        return 1;
    }

    const int32_t crop[4] = {0, 0, static_cast<int32_t>(kSurfW), static_cast<int32_t>(kSurfH)};
    void *tx = calloc(1, 4096); tx_ctor(tx);
    tx_set_layer(tx, &sc, 0x7fffffff); tx_set_stack(tx, &sc, 0);
    tx_set_pos(tx, &sc, 0.0f, 0.0f); tx_set_crop(tx, &sc, crop);
    tx_set_alpha(tx, &sc, 1.0f); tx_set_trusted(tx, &sc, true);
    tx_set_flags(tx, &sc, 0, 1); tx_show(tx, &sc); tx_apply(tx, true, false);

    StrongPtr surf = get_surface(sc.ptr);
    ANativeWindow *win = extract_native_window(surf.ptr);
    if (!win) {
        printf("[ERR] ANativeWindow not found\n");
        close(g_drv_fd);
        return 1;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, nullptr, nullptr);
    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig egl_cfg = nullptr; EGLint num_cfg = 0, fmt = 0;
    eglChooseConfig(dpy, cfg_attribs, &egl_cfg, 1, &num_cfg);
    eglGetConfigAttrib(dpy, egl_cfg, EGL_NATIVE_VISUAL_ID, &fmt);
    ANativeWindow_setBuffersGeometry(win, kSurfW, kSurfH, fmt);

    EGLSurface egl_surf = eglCreateWindowSurface(dpy, egl_cfg, win, nullptr);
    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext egl_ctx = eglCreateContext(dpy, egl_cfg, EGL_NO_CONTEXT, ctx_attribs);
    eglMakeCurrent(dpy, egl_surf, egl_surf, egl_ctx);
    eglSwapInterval(dpy, 1);

    EGLint sw = 0, sh = 0;
    eglQuerySurface(dpy, egl_surf, EGL_WIDTH, &sw);
    eglQuerySurface(dpy, egl_surf, EGL_HEIGHT, &sh);
    GlRenderer glr{};
    if (!glr.init(sw, sh)) {
        printf("[ERR] GLES2 shader init failed\n");
        close(g_drv_fd);
        return 1;
    }

    uint64_t ue4_base = 0;
    time_t last_status = 0;
    constexpr float kCenterX = 1280.0f, kCenterY = 800.0f;

    while (g_running) {
        if (g_bgmi_pid <= 0 || kill(g_bgmi_pid, 0) != 0) {
            g_bgmi_pid = find_pid("com.pubg.imobile");
            ue4_base = 0;
            g_c2w_offset = 0;
            memset(g_fn_cache, 0, sizeof(g_fn_cache));
            memset(g_actor_cache, 0, sizeof(g_actor_cache));
            if (g_bgmi_pid > 0) {
                kdisp_mod_req m2{}; m2.pid = g_bgmi_pid;
                strncpy(m2.name, "libUE4.so", sizeof(m2.name) - 1);
                if (ioctl(g_drv_fd, KDISP_IOC_MOD_BASE, &m2) == 0) {
                    ue4_base = m2.base;
                    printf("[OK] Attached BGMI PID=%d libUE4=0x%llX\n",
                           g_bgmi_pid, static_cast<unsigned long long>(ue4_base));
                    fflush(stdout);
                }
            }
        }

        glViewport(0, 0, sw, sh);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glr.begin_frame();
        glr.draw_circle(kCenterX, kCenterY, cfg.fov_px, 0.25f, 0.90f, 1.0f, 0.65f);

        if (g_bgmi_pid <= 0 || ue4_base == 0) {
            glr.flush();
            eglSwapBuffers(dpy, egl_surf);
            usleep(250000);
            continue;
        }

        int enemy_count = 0, visible_count = 0;
        bool has_lock = false;
        float best_fov = cfg.fov_px;
        float lock_sx = 0.0f, lock_sy = 0.0f;
        Vec3 lock_world{};
        time_t now = time(nullptr);

        uint64_t gn_p1  = read_val<uint64_t>(ue4_base + 0xEDDC120ULL);
        uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + 0x110ULL) : 0;
        uint64_t gw_p1  = read_val<uint64_t>(ue4_base + 0xF386000ULL);
        uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 - 0x20ULL) : 0;
        uint64_t level  = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + 0x30ULL) : 0;
        uint64_t vm_p1  = read_val<uint64_t>(ue4_base + 0xF35CE70ULL);
        uint64_t vbase  = is_valid_ptr(vm_p1) ? read_val<uint64_t>(vm_p1 + 0xC0ULL) : 0;

        float vmat[16] = {0};
        bool has_vmat = is_valid_ptr(vbase) && read_mem(vbase + 0x9D0ULL, vmat, sizeof(vmat));
        uint64_t actors = is_valid_ptr(level) ? read_val<uint64_t>(level + 0xA0ULL) : 0;
        int32_t actor_count = is_valid_ptr(level) ? read_val<int32_t>(level + 0xA8ULL) : 0;

        uint64_t local_pawn = 0;
        Vec3 cam_loc{0.0f, 0.0f, 0.0f};
        bool has_cam = false;

        if (is_valid_ptr(gnames) && is_valid_ptr(actors) && actor_count > 0 && actor_count <= 15000) {
            for (int i = 0; i < actor_count; ++i) {
                uint64_t act = clean_ptr(read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL));
                if (!is_valid_ptr(act)) continue;
                uint32_t fid = read_val<uint32_t>(act + 0x18ULL);
                if (classify_actor_id(gnames, fid) == FN_PC) {
                    local_pawn = clean_ptr(read_val<uint64_t>(act + 0x4B8ULL));
                    uint64_t cam_mgr = read_val<uint64_t>(act + 0x548ULL);
                    if (is_valid_ptr(cam_mgr)) {
                        has_cam = read_mem(cam_mgr + 0x530ULL, &cam_loc, sizeof(cam_loc));
                    }
                    break;
                }
            }

            int32_t local_team = is_valid_ptr(local_pawn) ? read_team_id_raw(local_pawn) : 0;
            if (!has_cam && is_valid_ptr(local_pawn)) {
                uint64_t lroot = read_val<uint64_t>(local_pawn + 0x150ULL);
                if (is_valid_ptr(lroot)) has_cam = read_mem(lroot + 0x128ULL, &cam_loc, sizeof(cam_loc));
            }

            if (has_vmat) {
                for (int i = 0; i < actor_count; ++i) {
                    uint64_t act = clean_ptr(read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL));
                    if (!is_valid_ptr(act) || act == local_pawn) continue;

                    uint32_t fid = read_val<uint32_t>(act + 0x18ULL);
                    if (classify_actor_id(gnames, fid) != FN_PAWN) continue;

                    uint64_t mesh = read_val<uint64_t>(act + 0x510ULL);
                    if (!is_valid_ptr(mesh)) continue;

                    float hp = read_val<float>(act + 0xE70ULL);
                    if (hp <= 0.0f || hp > 250.0f) continue;

                    const ActorMetaCache &meta = get_cached_meta(act, now);
                    if (local_team > 0 && meta.team_id == local_team) continue;

                    uint64_t root = read_val<uint64_t>(act + 0x150ULL);
                    if (!is_valid_ptr(root)) continue;
                    Vec3 pos{};
                    if (!read_mem(root + 0x128ULL, &pos, sizeof(pos))) continue;

                    float dist_m = 0.0f;
                    if (has_cam) {
                        float dx = pos.x - cam_loc.x;
                        float dy = pos.y - cam_loc.y;
                        float dz = pos.z - cam_loc.z;
                        dist_m = sqrtf(dx * dx + dy * dy + dz * dz) / 100.0f;
                        if (dist_m > cfg.max_dist_m) continue;
                    }

                    ++enemy_count;
                    float last_submit = read_val<float>(mesh + 0x484ULL);
                    float last_render = read_val<float>(mesh + 0x48CULL);
                    bool is_vis = (last_render > 0.0f) && (fabsf(last_submit - last_render) < 0.06f);
                    if (is_vis) ++visible_count;

                    float foot_x = 0.0f, foot_y = 0.0f, foot_depth = 0.0f;
                    float head_x = 0.0f, head_y = 0.0f, head_depth = 0.0f;
                    if (!w2s_landscape(vmat, pos.x, pos.y, pos.z - 88.0f, foot_x, foot_y, foot_depth)) continue;
                    if (!w2s_landscape(vmat, pos.x, pos.y, pos.z + 92.0f, head_x, head_y, head_depth)) continue;
                    if (foot_depth < 40.0f) continue;
                    if (!has_cam) dist_m = foot_depth / 100.0f;

                    float box_h = fabsf(foot_y - head_y);
                    if (box_h < 6.0f || box_h > 1400.0f) continue;
                    float box_w = box_h * 0.48f;
                    float top_y = (head_y < foot_y) ? head_y : foot_y;
                    float bot_y = (head_y > foot_y) ? head_y : foot_y;
                    float left_x = head_x - box_w * 0.5f, right_x = head_x + box_w * 0.5f;

                    float cr = is_vis ? 0.15f : 1.0f;
                    float cg = is_vis ? 1.0f  : 0.22f;
                    float cb = is_vis ? 0.35f : 0.22f;

                    glr.draw_corners(left_x, top_y, right_x, bot_y, cr, cg, cb, 0.95f);

                    float ratio = (hp > 100.0f) ? 1.0f : (hp / 100.0f);
                    float bar_h = (bot_y - top_y) * ratio;
                    glr.draw_filled(left_x - 8.0f, top_y, left_x - 3.0f, bot_y, 0.0f, 0.0f, 0.0f, 0.65f);
                    glr.draw_filled(left_x - 8.0f, bot_y - bar_h, left_x - 3.0f, bot_y, 0.1f, 1.0f, 0.3f, 0.95f);

                    uint32_t c2w_off = resolve_c2w_offset(mesh, pos);
                    FTransform c2w{};
                    bool has_c2w = (c2w_off != 0) && read_mem(mesh + c2w_off, &c2w, sizeof(c2w));

                    Vec3 aim_bone{};
                    int chosen_idx = cfg.prefer_head ? cfg.head_bone_idx : cfg.chest_bone_idx;
                    bool got_bone = has_c2w && read_bone_world_pos(mesh, c2w, chosen_idx, aim_bone);
                    if (!got_bone) {
                        aim_bone = {pos.x, pos.y, pos.z + (cfg.prefer_head ? 75.0f : 42.0f)};
                    }

                    if (cfg.draw_bones && has_c2w) {
                        Vec3 b_pelvis{}, b_chest{}, b_head{};
                        float p_sx = 0, p_sy = 0, p_d = 0;
                        float c_sx = 0, c_sy = 0, c_d = 0;
                        float h_sx = 0, h_sy = 0, h_d = 0;
                        if (read_bone_world_pos(mesh, c2w, 1, b_pelvis) &&
                            read_bone_world_pos(mesh, c2w, cfg.chest_bone_idx, b_chest) &&
                            read_bone_world_pos(mesh, c2w, cfg.head_bone_idx, b_head) &&
                            w2s_landscape(vmat, b_pelvis.x, b_pelvis.y, b_pelvis.z, p_sx, p_sy, p_d) &&
                            w2s_landscape(vmat, b_chest.x, b_chest.y, b_chest.z, c_sx, c_sy, c_d) &&
                            w2s_landscape(vmat, b_head.x, b_head.y, b_head.z, h_sx, h_sy, h_d)) {
                            glr.draw_line(p_sx, p_sy, c_sx, c_sy, 1.0f, 0.85f, 0.20f, 0.85f);
                            glr.draw_line(c_sx, c_sy, h_sx, h_sy, 1.0f, 0.85f, 0.20f, 0.85f);
                        }
                    }

                    float aim_sx = 0.0f, aim_sy = 0.0f, aim_d = 0.0f;
                    if (w2s_landscape(vmat, aim_bone.x, aim_bone.y, aim_bone.z, aim_sx, aim_sy, aim_d)) {
                        float fov_dist = hypotf(aim_sx - kCenterX, aim_sy - kCenterY);
                        if (fov_dist <= best_fov) {
                            best_fov = fov_dist;
                            has_lock = true;
                            lock_sx = aim_sx;
                            lock_sy = aim_sy;
                            lock_world = aim_bone;
                        }
                    }

                    char header_txt[52] = {0};
                    if (meta.team_id > 0) snprintf(header_txt, sizeof(header_txt), "[%d] %s", meta.team_id, meta.name);
                    else snprintf(header_txt, sizeof(header_txt), "%s", meta.name);

                    float h_w = static_cast<float>(strlen(header_txt)) * 12.0f;
                    float hx = head_x - h_w * 0.5f;
                    glr.draw_filled(hx - 4.0f, top_y - 22.0f, hx + h_w + 4.0f, top_y - 4.0f, 0.05f, 0.05f, 0.08f, 0.72f);
                    glr.draw_text(hx, top_y - 19.0f, 2.0f, header_txt, 1.0f, 1.0f, 1.0f, 0.98f);

                    char dist_txt[20] = {0};
                    snprintf(dist_txt, sizeof(dist_txt), "%dM", static_cast<int>(dist_m + 0.5f));
                    float d_w = static_cast<float>(strlen(dist_txt)) * 12.0f;
                    glr.draw_text(head_x - d_w * 0.5f, bot_y + 5.0f, 2.0f, dist_txt, 1.0f, 0.9f, 0.25f, 0.98f);
                }
            }
        }

        if (has_lock) {
            glr.draw_line(kCenterX, kCenterY, lock_sx, lock_sy, 1.0f, 0.20f, 0.85f, 0.95f);
            glr.draw_circle(lock_sx, lock_sy, 8.0f, 1.0f, 0.20f, 0.85f, 0.95f);
        }

        char banner[64] = {0};
        snprintf(banner, sizeof(banner), "EN:%d VIS:%d TGT:%s",
                 enemy_count, visible_count, has_lock ? "LOCK" : "IDLE");
        float bw = static_cast<float>(strlen(banner)) * 15.0f;
        float bx = 1280.0f - bw * 0.5f;
        glr.draw_filled(bx - 14.0f, 12.0f, bx + bw + 14.0f, 42.0f, 0.06f, 0.07f, 0.10f, 0.80f);
        glr.draw_text(bx, 18.0f, 2.5f, banner, 1.0f, 0.30f, 0.30f, 0.98f);

        if (now - last_status >= 5) {
            if (has_lock) {
                printf("[LIVE] actors=%d enemies=%d bone_world=(%.1f,%.1f,%.1f)\n",
                       actor_count, enemy_count, lock_world.x, lock_world.y, lock_world.z);
            } else {
                printf("[LIVE] actors=%d enemies=%d target=NONE\n", actor_count, enemy_count);
            }
            fflush(stdout);
            last_status = now;
        }

        glr.flush();
        eglSwapBuffers(dpy, egl_surf);
    }

    void *tx_hide = calloc(1, 4096); tx_ctor(tx_hide);
    tx_set_flags(tx_hide, &sc, 1, 1); tx_apply(tx_hide, true, false);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, egl_surf); eglDestroyContext(dpy, egl_ctx); eglTerminate(dpy);
    if (g_drv_fd >= 0) close(g_drv_fd);
    printf("[OK] Cleanly stopped and hid overlay\n");
    return 0;
}
