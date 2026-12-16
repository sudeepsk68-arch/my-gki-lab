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

struct Vec3 { float x, y, z; };
struct Rot3 { float pitch, yaw, roll; };

struct FTransform {
    float rot[4];
    float trans[3];
    float scale[3];
};

struct VizConfig {
    float max_dist_m    = 350.0f;
    float radar_range_m = 120.0f;
    bool draw_boxes     = true;
    bool full_box       = false;
    bool draw_bones     = true;
    bool draw_lines     = true;
    bool draw_radar     = true;
    bool draw_arrows    = true;
    bool draw_health    = true;
    bool draw_labels    = true;
};

struct EngineOffsets {
    uint64_t gnames_ptr      = 0x0;
    uint64_t gnames_arr_off  = 0x110;
    uint64_t gworld_ptr      = 0x0;
    int64_t  uworld_bias     = -0x20;
    uint64_t level_off       = 0x30;
    uint64_t actors_off      = 0xA0;
    uint64_t actor_cnt_off   = 0xA8;
    uint64_t vmatrix_ptr     = 0x0;
    uint64_t vmatrix_base    = 0xC0;
    uint64_t vmatrix_off     = 0x9D0;
    uint64_t fname_id_off    = 0x18;
    uint64_t root_comp_off   = 0x150;
    uint64_t root_pos_off    = 0x128;
    uint64_t mesh_off        = 0x510;
    uint64_t bone_arr_off    = 0xA30;
    uint64_t bone_cnt_off    = 0xA38;
    uint64_t last_submit_off = 0x484;
    uint64_t last_render_off = 0x48C;
    uint64_t health_off      = 0xE70;
    uint64_t team_off        = 0x938;
    uint64_t team_alt_off    = 0x9A8;
    uint64_t name_ptr_off    = 0x960;
    uint64_t name_alt1_off   = 0x950;
    uint64_t name_alt2_off   = 0x978;
    uint64_t ack_pawn_off    = 0x4B8;
    uint64_t cam_mgr_off     = 0x548;
    uint64_t cam_loc_off     = 0x530;
    uint64_t cam_rot_off     = 0x53C;
};

enum EntityKind : uint8_t {
    ENT_NONE   = 0,
    ENT_IGNORE = 1,
    ENT_PC     = 2,
    ENT_PLAYER = 3,
    ENT_BOT    = 4
};

struct FNameCacheEntry { uint32_t id; uint8_t kind; };
struct ActorMetaCache  { uint64_t pawn; int32_t team_id; char name[40]; time_t updated_at; };
struct VisStateCache   { uint64_t pawn; int8_t vis_streak; bool stable_vis; };

static constexpr int kFNameCacheSize = 2048;
static constexpr int kActorCacheSize = 128;
static constexpr int kVisCacheSize   = 128;
static constexpr int kMaxActorsRead  = 4096;

static FNameCacheEntry g_fn_cache[kFNameCacheSize]    = {};
static ActorMetaCache  g_actor_cache[kActorCacheSize] = {};
static VisStateCache   g_vis_cache[kVisCacheSize]     = {};
static uint64_t        g_actor_ptrs[kMaxActorsRead]   = {};
static uint32_t        g_c2w_offset                   = 0;
static int32_t         g_bone_arr_rel                 = 0;

static volatile sig_atomic_t g_running = 1;
static int   g_drv_fd  = -1;
static pid_t g_tgt_pid = -1;

static void on_sigint(int) { g_running = 0; }
static uint64_t clean_ptr(uint64_t p) { return p & 0x00FFFFFFFFFFFFFFULL; }
static bool is_valid_ptr(uint64_t p) {
    uint64_t c = clean_ptr(p);
    return (c >= 0x10000000ULL && c <= 0x00007FFFFFFFFFFFULL);
}

static bool read_mem(uint64_t addr, void *out, uint32_t size) {
    if (g_drv_fd < 0 || g_tgt_pid <= 0) return false;
    uint64_t c = clean_ptr(addr);
    if (!is_valid_ptr(c) || size == 0) return false;
    auto *dst = reinterpret_cast<uint8_t *>(out);
    for (uint32_t done = 0; done < size; ) {
        uint32_t chunk = (size - done > 4096) ? 4096 : (size - done);
        kdisp_read_req req{g_tgt_pid, chunk, c + done, reinterpret_cast<uint64_t>(dst + done)};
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
    if (id == 0 || id > 2000000) return ENT_IGNORE;
    uint32_t slot = id % kFNameCacheSize;
    if (g_fn_cache[slot].id == id && g_fn_cache[slot].kind != ENT_NONE) {
        return g_fn_cache[slot].kind;
    }

    char n[96];
    uint8_t kind = ENT_IGNORE;
    if (read_fname(gnames_arr, id, n, sizeof(n))) {
        if (strstr(n, "PlayerController") != nullptr) {
            kind = ENT_PC;
        } else if (!strstr(n, "Mgr") && !strstr(n, "Manager") && !strstr(n, "Component") &&
                   !strstr(n, "Controller") && !strstr(n, "State") && !strstr(n, "Mode") &&
                   !strstr(n, "HUD") && !strstr(n, "Spawner") && !strstr(n, "Proxy") &&
                   !strstr(n, "Data") && !strstr(n, "Camera") && !strstr(n, "Anim") &&
                   !strstr(n, "Bullet") && !strstr(n, "Vehicle") && !strstr(n, "Weapon")) {
            if (strstr(n, "TrainingAI") || strstr(n, "AICharacter") || strstr(n, "BotPawn")) {
                kind = ENT_BOT;
            } else if (strstr(n, "BP_PlayerPawn") || strstr(n, "STExtraPlayer") ||
                       strstr(n, "PlayerCharacter") || strstr(n, "Pawn")) {
                kind = ENT_PLAYER;
            }
        }
    }

    g_fn_cache[slot].id = id;
    g_fn_cache[slot].kind = kind;
    return kind;
}

static bool get_smoothed_vis(uint64_t pawn, bool raw_vis) {
    int slot = -1, oldest = 0;
    for (int i = 0; i < kVisCacheSize; ++i) {
        if (g_vis_cache[i].pawn == pawn) { slot = i; break; }
        if (g_vis_cache[i].pawn == 0 && slot < 0) slot = i;
    }
    if (slot < 0) slot = oldest;
    VisStateCache &v = g_vis_cache[slot];
    if (v.pawn != pawn) {
        v.pawn = pawn;
        v.vis_streak = 0;
        v.stable_vis = raw_vis;
        return v.stable_vis;
    }
    if (raw_vis) {
        v.vis_streak = (v.vis_streak < 6) ? static_cast<int8_t>(v.vis_streak + 1) : 6;
        if (v.vis_streak >= 4) v.stable_vis = true;
    } else {
        v.vis_streak = (v.vis_streak > -6) ? static_cast<int8_t>(v.vis_streak - 1) : -6;
        if (v.vis_streak <= -3) v.stable_vis = false;
    }
    return v.stable_vis;
}

static int32_t read_team_id_any(uint64_t pawn, const EngineOffsets &off) {
    int32_t tid = read_val<int32_t>(pawn + off.team_off);
    if (tid > 0 && tid < 10000) return tid;
    int32_t alt = read_val<int32_t>(pawn + off.team_alt_off);
    if (alt > 0 && alt < 10000) return alt;
    return 0;
}

static bool try_read_fstring(uint64_t base_addr, char *out, size_t max_len) {
    struct FStrHeader {
        uint64_t data;
        int32_t count;
        int32_t max_count;
    } hdr{};

    if (!read_mem(base_addr, &hdr, sizeof(hdr))) return false;
    if (!is_valid_ptr(hdr.data) || hdr.count < 2 || hdr.count > 36 ||
        hdr.max_count < hdr.count || hdr.max_count > 128) {
        return false;
    }

    uint16_t wbuf[37] = {0};
    if (!read_mem(hdr.data, wbuf, static_cast<uint32_t>(hdr.count * 2))) return false;

    size_t pos = 0;
    int valid_chars = 0;
    for (int i = 0; i < hdr.count && pos + 1 < max_len; ++i) {
        uint16_t ch = wbuf[i];
        if (ch == 0) break;
        if (ch >= 32 && ch <= 126) {
            out[pos++] = static_cast<char>(ch);
            ++valid_chars;
        }
    }
    out[pos] = '\0';
    if (valid_chars >= 2) return true;

    const auto *cbuf = reinterpret_cast<const uint8_t *>(wbuf);
    pos = 0;
    valid_chars = 0;
    for (int i = 0; i < hdr.count && pos + 1 < max_len; ++i) {
        uint8_t ch = cbuf[i];
        if (ch == 0) break;
        if (ch >= 32 && ch <= 126) {
            out[pos++] = static_cast<char>(ch);
            ++valid_chars;
        }
    }
    out[pos] = '\0';
    return (valid_chars >= 2);
}

static void read_entity_label(uint64_t pawn, uint8_t kind, const EngineOffsets &off, char *out, size_t max_len) {
    const uint64_t candidates[] = {off.name_ptr_off, off.name_alt1_off, off.name_alt2_off};
    for (uint64_t noff : candidates) {
        if (noff != 0 && try_read_fstring(pawn + noff, out, max_len)) {
            return;
        }
    }

    if (kind == ENT_BOT) {
        strncpy(out, "BOT", max_len - 1);
    } else {
        snprintf(out, max_len, "PLAYER_%03llX",
                 static_cast<unsigned long long>(clean_ptr(pawn) & 0xFFFULL));
    }
    out[max_len - 1] = '\0';
}

static const ActorMetaCache &get_cached_meta(uint64_t pawn, uint8_t kind, const EngineOffsets &off, time_t now) {
    int slot = -1, oldest = 0;
    for (int i = 0; i < kActorCacheSize; ++i) {
        if (g_actor_cache[i].pawn == pawn) { slot = i; break; }
        if (g_actor_cache[i].pawn == 0 && slot < 0) slot = i;
        if (g_actor_cache[i].updated_at < g_actor_cache[oldest].updated_at) oldest = i;
    }
    if (slot < 0) slot = oldest;
    ActorMetaCache &e = g_actor_cache[slot];
    if (e.pawn != pawn || (now - e.updated_at) >= 1) {
        e.pawn = pawn;
        e.team_id = read_team_id_any(pawn, off);
        read_entity_label(pawn, kind, off, e.name, sizeof(e.name));
        e.updated_at = now;
    }
    return e;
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

static bool read_bone_world(uint64_t bone_arr, int32_t bone_cnt, const FTransform &c2w, int idx, Vec3 &out) {
    if (!is_valid_ptr(bone_arr) || idx < 0 || idx >= bone_cnt || bone_cnt > 128) return false;
    FTransform b{};
    if (!read_mem(bone_arr + static_cast<uint64_t>(idx) * sizeof(FTransform), &b, sizeof(b))) return false;
    if (!std::isfinite(b.trans[0]) || !std::isfinite(b.trans[1]) || !std::isfinite(b.trans[2])) return false;
    if (fabsf(b.trans[0]) > 600.0f || fabsf(b.trans[1]) > 600.0f || fabsf(b.trans[2]) > 600.0f) return false;
    out = transform_point(c2w, {b.trans[0], b.trans[1], b.trans[2]});
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

static bool w2s_project(const float m[16], const Vec3 &w, float half_w, float half_h,
                        float &sx, float &sy, float &depth_cm) {
    float cx = w.x * m[0] + w.y * m[4] + w.z * m[8]  + m[12];
    float cy = w.x * m[1] + w.y * m[5] + w.z * m[9]  + m[13];
    float cw = w.x * m[3] + w.y * m[7] + w.z * m[11] + m[15];
    depth_cm = cw;
    if (fabsf(cw) < 0.01f) return false;
    float inv = 1.0f / fabsf(cw);
    sx = half_w + (cx * inv) * half_w;
    sy = half_h - (cy * inv) * half_h;
    if (cw < 0.0f) {
        sx = half_w * 2.0f - sx;
        sy = half_h * 2.0f - sy;
        return false;
    }
    return (sx >= -300.0f && sx <= half_w * 2.0f + 300.0f &&
            sy >= -300.0f && sy <= half_h * 2.0f + 300.0f);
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
    static const uint8_t kUnder[7]  = {0,0,0,0,0,0,31};
    static const uint8_t kLBrack[7] = {14,8,8,8,8,8,14};
    static const uint8_t kRBrack[7] = {14,2,2,2,2,2,14};
    static const uint8_t kQMark[7]  = {14,17,1,2,4,0,4};

    if (c >= '0' && c <= '9') return kDigits[c - '0'];
    if (c >= 'A' && c <= 'Z') return kAlpha[c - 'A'];
    if (c == ':') return kColon;
    if (c == '-') return kDash;
    if (c == '_') return kUnder;
    if (c == '[') return kLBrack;
    if (c == ']') return kRBrack;
    if (c == ' ') return kSpace;
    return kQMark;
}

struct BatchVert { float x, y, r, g, b, a; };

struct GlRenderer {
    GLuint prog = 0;
    GLint loc_pos = -1, loc_col = -1;
    static constexpr int kMaxTriVerts  = 24576;
    static constexpr int kMaxLineVerts = 12288;
    BatchVert tri_buf[kMaxTriVerts];
    BatchVert line_buf[kMaxLineVerts];
    int tri_count = 0, line_count = 0;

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
            "attribute vec2 aPos;\nattribute vec4 aCol;\nuniform vec2 uScale;\nvarying vec4 vCol;\n"
            "void main(){ vCol = aCol; gl_Position = vec4(aPos.x*uScale.x-1.0, 1.0-aPos.y*uScale.y, 0.0, 1.0); }\n";
        const char *fs =
            "precision mediump float;\nvarying vec4 vCol;\nvoid main(){ gl_FragColor = vCol; }\n";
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
        glLineWidth(1.5f);
        return true;
    }

    void begin_frame() { tri_count = 0; line_count = 0; }
    void push_tri(float x, float y, float r, float g, float b, float a) {
        if (tri_count < kMaxTriVerts) tri_buf[tri_count++] = {x, y, r, g, b, a};
    }
    void push_line_v(float x, float y, float r, float g, float b, float a) {
        if (line_count < kMaxLineVerts) line_buf[line_count++] = {x, y, r, g, b, a};
    }

    void draw_filled(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        x0 = roundf(x0); y0 = roundf(y0); x1 = roundf(x1); y1 = roundf(y1);
        push_tri(x0, y0, r, g, b, a); push_tri(x1, y0, r, g, b, a); push_tri(x1, y1, r, g, b, a);
        push_tri(x0, y0, r, g, b, a); push_tri(x1, y1, r, g, b, a); push_tri(x0, y1, r, g, b, a);
    }

    void draw_triangle(float x0, float y0, float x1, float y1, float x2, float y2,
                       float r, float g, float b, float a) {
        push_tri(x0, y0, r, g, b, a); push_tri(x1, y1, r, g, b, a); push_tri(x2, y2, r, g, b, a);
    }

    void draw_line(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        push_line_v(x0, y0, r, g, b, a);
        push_line_v(x1, y1, r, g, b, a);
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

    void draw_box_rect(float x0, float y0, float x1, float y1, float r, float g, float b, float a) {
        draw_line(x0, y0, x1, y0, r, g, b, a);
        draw_line(x1, y0, x1, y1, r, g, b, a);
        draw_line(x1, y1, x0, y1, r, g, b, a);
        draw_line(x0, y1, x0, y0, r, g, b, a);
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

static bool resolve_bone_array(uint64_t mesh, const EngineOffsets &off, uint64_t &out_arr, int32_t &out_cnt) {
    if (g_bone_arr_rel != 0) {
        uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(mesh + off.bone_arr_off) + g_bone_arr_rel);
        uint64_t arr = clean_ptr(read_val<uint64_t>(addr));
        int32_t cnt = read_val<int32_t>(addr + 8ULL);
        if (is_valid_ptr(arr) && cnt >= 12 && cnt <= 128) {
            out_arr = arr;
            out_cnt = cnt;
            return true;
        }
    }

    for (int32_t d = -0x40; d <= 0x60; d += 0x8) {
        uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(mesh + off.bone_arr_off) + d);
        uint64_t arr = clean_ptr(read_val<uint64_t>(addr));
        int32_t cnt = read_val<int32_t>(addr + 8ULL);
        if (is_valid_ptr(arr) && cnt >= 12 && cnt <= 128) {
            g_bone_arr_rel = d;
            out_arr = arr;
            out_cnt = cnt;
            return true;
        }
    }
    return false;
}

static bool project_bone_bounded(const float vmat[16], float half_w, float half_h,
                                 uint64_t bone_arr, int32_t bone_cnt, const FTransform &c2w,
                                 int idx, float min_x, float max_x, float min_y, float max_y,
                                 float &out_x, float &out_y) {
    Vec3 bw{};
    float sx = 0.0f, sy = 0.0f, bd = 0.0f;
    if (!read_bone_world(bone_arr, bone_cnt, c2w, idx, bw)) return false;
    if (!w2s_project(vmat, bw, half_w, half_h, sx, sy, bd)) return false;
    float pad_x = (max_x - min_x) * 0.45f + 24.0f;
    float pad_y = (max_y - min_y) * 0.12f + 16.0f;
    if (sx < min_x - pad_x || sx > max_x + pad_x || sy < min_y - pad_y || sy > max_y + pad_y) {
        return false;
    }
    out_x = sx;
    out_y = sy;
    return true;
}

static void draw_bone_chain(GlRenderer &glr, const float vmat[16], float half_w, float half_h,
                            uint64_t bone_arr, int32_t bone_cnt, const FTransform &c2w,
                            const int *indices, int count,
                            float min_x, float max_x, float min_y, float max_y,
                            float r, float g, float b, float a) {
    float prev_x = 0.0f, prev_y = 0.0f;
    bool has_prev = false;
    for (int i = 0; i < count; ++i) {
        float bsx = 0.0f, bsy = 0.0f;
        if (project_bone_bounded(vmat, half_w, half_h, bone_arr, bone_cnt, c2w, indices[i],
                                 min_x, max_x, min_y, max_y, bsx, bsy)) {
            if (has_prev) {
                glr.draw_line(prev_x, prev_y, bsx, bsy, r, g, b, a);
            }
            prev_x = bsx;
            prev_y = bsy;
            has_prev = true;
        } else {
            has_prev = false;
        }
    }
}

static void draw_full_body_skeleton(GlRenderer &glr, const float vmat[16], float half_w, float half_h,
                                    uint64_t mesh, const EngineOffsets &off, const FTransform &c2w,
                                    float left_x, float right_x, float top_y, float bot_y) {
    uint64_t bone_arr = 0;
    int32_t bone_cnt = 0;
    if (!resolve_bone_array(mesh, off, bone_arr, bone_cnt)) return;

    static const int kSpineHead[] = {0, 1, 2, 4, 5, 6, 8};
    static const int kLeftArm[]   = {5, 11, 12, 13};
    static const int kRightArm[]  = {5, 17, 18, 19};
    static const int kLeftLeg[]   = {0, 22, 23, 24};
    static const int kRightLeg[]  = {0, 26, 27, 28};

    draw_bone_chain(glr, vmat, half_w, half_h, bone_arr, bone_cnt, c2w, kSpineHead, 7,
                    left_x, right_x, top_y, bot_y, 1.0f, 0.90f, 0.25f, 0.90f);
    draw_bone_chain(glr, vmat, half_w, half_h, bone_arr, bone_cnt, c2w, kLeftArm, 4,
                    left_x, right_x, top_y, bot_y, 0.40f, 0.90f, 1.00f, 0.88f);
    draw_bone_chain(glr, vmat, half_w, half_h, bone_arr, bone_cnt, c2w, kRightArm, 4,
                    left_x, right_x, top_y, bot_y, 0.40f, 0.90f, 1.00f, 0.88f);
    draw_bone_chain(glr, vmat, half_w, half_h, bone_arr, bone_cnt, c2w, kLeftLeg, 4,
                    left_x, right_x, top_y, bot_y, 0.85f, 0.72f, 1.00f, 0.88f);
    draw_bone_chain(glr, vmat, half_w, half_h, bone_arr, bone_cnt, c2w, kRightLeg, 4,
                    left_x, right_x, top_y, bot_y, 0.85f, 0.72f, 1.00f, 0.88f);
}

int main(int argc, char **argv) {
    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    VizConfig cfg{};
    EngineOffsets off{};
    const char *target_pkg = "com.example.ue4demo";

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--pkg") == 0 && i + 1 < argc) target_pkg = argv[++i];
        else if (strcmp(argv[i], "--gnames") == 0 && i + 1 < argc) off.gnames_ptr = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--gworld") == 0 && i + 1 < argc) off.gworld_ptr = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--vmatrix") == 0 && i + 1 < argc) off.vmatrix_ptr = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--dist") == 0 && i + 1 < argc) cfg.max_dist_m = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--radar-range") == 0 && i + 1 < argc) cfg.radar_range_m = strtof(argv[++i], nullptr);
        else if (strcmp(argv[i], "--full-box") == 0) cfg.full_box = true;
        else if (strcmp(argv[i], "--no-boxes") == 0) cfg.draw_boxes = false;
        else if (strcmp(argv[i], "--no-bones") == 0) cfg.draw_bones = false;
        else if (strcmp(argv[i], "--no-lines") == 0) cfg.draw_lines = false;
        else if (strcmp(argv[i], "--no-radar") == 0) cfg.draw_radar = false;
        else if (strcmp(argv[i], "--no-arrows") == 0) cfg.draw_arrows = false;
    }

    printf("[INFO] Package=%s GNames=0x%llX GWorld=0x%llX VMatrix=0x%llX\n",
           target_pkg,
           static_cast<unsigned long long>(off.gnames_ptr),
           static_cast<unsigned long long>(off.gworld_ptr),
           static_cast<unsigned long long>(off.vmatrix_ptr));
    if (off.gnames_ptr == 0 || off.gworld_ptr == 0 || off.vmatrix_ptr == 0) {
        printf("[WARN] One or more EngineOffsets are 0x0; pass --gnames/--gworld/--vmatrix or populate EngineOffsets.\n");
    }
    fflush(stdout);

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
    if (!ok) { printf("[ERR] missing libgui/libbinder symbols\n"); close(g_drv_fd); return 1; }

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
    if (!win) { printf("[ERR] ANativeWindow not found\n"); close(g_drv_fd); return 1; }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    eglInitialize(dpy, nullptr, nullptr);
    const EGLint cfg_attribs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE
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
    float half_w = static_cast<float>(sw) * 0.5f;
    float half_h = static_cast<float>(sh) * 0.5f;

    GlRenderer glr{};
    if (!glr.init(sw, sh)) { printf("[ERR] GLES2 init failed\n"); close(g_drv_fd); return 1; }

    uint64_t mod_base = 0;
    uint64_t cached_local_pawn = 0;
    uint64_t cached_cam_mgr = 0;
    int pc_rescan_tick = 0;
    time_t last_log = 0;

    while (g_running) {
        if (g_tgt_pid <= 0 || kill(g_tgt_pid, 0) != 0) {
            g_tgt_pid = find_pid(target_pkg);
            mod_base = 0;
            g_c2w_offset = 0;
            g_bone_arr_rel = 0;
            cached_local_pawn = 0;
            cached_cam_mgr = 0;
            pc_rescan_tick = 0;
            memset(g_fn_cache, 0, sizeof(g_fn_cache));
            memset(g_actor_cache, 0, sizeof(g_actor_cache));
            memset(g_vis_cache, 0, sizeof(g_vis_cache));
            if (g_tgt_pid > 0) {
                kdisp_mod_req m2{}; m2.pid = g_tgt_pid;
                strncpy(m2.name, "libUE4.so", sizeof(m2.name) - 1);
                if (ioctl(g_drv_fd, KDISP_IOC_MOD_BASE, &m2) == 0) {
                    mod_base = m2.base;
                    printf("[OK] Attached PID=%d libUE4=0x%llX\n",
                           g_tgt_pid, static_cast<unsigned long long>(mod_base));
                    fflush(stdout);
                }
            }
        }

        glViewport(0, 0, sw, sh);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glr.begin_frame();

        constexpr float kRadarX = 140.0f, kRadarY = 140.0f, kRadarR = 100.0f;
        if (cfg.draw_radar) {
            glr.draw_circle(kRadarX, kRadarY, kRadarR, 0.35f, 0.85f, 1.0f, 0.70f);
            glr.draw_circle(kRadarX, kRadarY, kRadarR * 0.5f, 0.35f, 0.85f, 1.0f, 0.30f);
            glr.draw_line(kRadarX - kRadarR, kRadarY, kRadarX + kRadarR, kRadarY, 0.35f, 0.85f, 1.0f, 0.25f);
            glr.draw_line(kRadarX, kRadarY - kRadarR, kRadarX, kRadarY + kRadarR, 0.35f, 0.85f, 1.0f, 0.25f);
            glr.draw_filled(kRadarX - 3.0f, kRadarY - 3.0f, kRadarX + 3.0f, kRadarY + 3.0f, 1.0f, 1.0f, 1.0f, 0.95f);
        }

        int enemy_count = 0, bot_count = 0, actor_count = 0;
        time_t now = time(nullptr);

        bool ready = (g_tgt_pid > 0 && mod_base != 0 &&
                      off.gnames_ptr != 0 && off.gworld_ptr != 0 && off.vmatrix_ptr != 0);

        if (ready) {
            uint64_t gn_p1  = read_val<uint64_t>(mod_base + off.gnames_ptr);
            uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + off.gnames_arr_off) : 0;
            uint64_t gw_p1  = read_val<uint64_t>(mod_base + off.gworld_ptr);
            uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 + off.uworld_bias) : 0;
            uint64_t level  = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + off.level_off) : 0;
            uint64_t vm_p1  = read_val<uint64_t>(mod_base + off.vmatrix_ptr);
            uint64_t vbase  = is_valid_ptr(vm_p1) ? read_val<uint64_t>(vm_p1 + off.vmatrix_base) : 0;

            float vmat[16] = {0};
            bool has_vmat = is_valid_ptr(vbase) && read_mem(vbase + off.vmatrix_off, vmat, sizeof(vmat));
            uint64_t actors = is_valid_ptr(level) ? read_val<uint64_t>(level + off.actors_off) : 0;
            actor_count = is_valid_ptr(level) ? read_val<int32_t>(level + off.actor_cnt_off) : 0;

            int read_n = actor_count;
            if (read_n > kMaxActorsRead) read_n = kMaxActorsRead;

            if (is_valid_ptr(gnames) && is_valid_ptr(actors) && read_n > 0 &&
                read_mem(actors, g_actor_ptrs, static_cast<uint32_t>(read_n * 8))) {
                if (!is_valid_ptr(cached_cam_mgr) || (pc_rescan_tick % 45) == 0) {
                    cached_local_pawn = 0;
                    cached_cam_mgr = 0;
                    for (int i = 0; i < read_n; ++i) {
                        uint64_t act = clean_ptr(g_actor_ptrs[i]);
                        if (!is_valid_ptr(act)) continue;
                        uint32_t fid = read_val<uint32_t>(act + off.fname_id_off);
                        if (classify_actor_id(gnames, fid) == ENT_PC) {
                            cached_local_pawn = clean_ptr(read_val<uint64_t>(act + off.ack_pawn_off));
                            cached_cam_mgr = clean_ptr(read_val<uint64_t>(act + off.cam_mgr_off));
                            break;
                        }
                    }
                }
                ++pc_rescan_tick;

                Vec3 cam_loc{0.0f, 0.0f, 0.0f};
                Rot3 cam_rot{0.0f, 0.0f, 0.0f};
                bool has_cam = false;
                if (is_valid_ptr(cached_cam_mgr)) {
                    has_cam = read_mem(cached_cam_mgr + off.cam_loc_off, &cam_loc, sizeof(cam_loc));
                    read_mem(cached_cam_mgr + off.cam_rot_off, &cam_rot, sizeof(cam_rot));
                }

                int32_t local_team = is_valid_ptr(cached_local_pawn) ? read_team_id_any(cached_local_pawn, off) : 0;

                if (has_vmat) {
                    for (int i = 0; i < read_n; ++i) {
                        uint64_t act = clean_ptr(g_actor_ptrs[i]);
                        if (!is_valid_ptr(act) || act == cached_local_pawn) continue;

                        uint32_t fid = read_val<uint32_t>(act + off.fname_id_off);
                        uint8_t kind = classify_actor_id(gnames, fid);
                        if (kind != ENT_PLAYER && kind != ENT_BOT) continue;

                        uint64_t mesh = read_val<uint64_t>(act + off.mesh_off);
                        if (!is_valid_ptr(mesh)) continue;

                        float hp = read_val<float>(act + off.health_off);
                        if (hp <= 0.0f || hp > 250.0f) continue;

                        const ActorMetaCache &meta = get_cached_meta(act, kind, off, now);
                        if (local_team > 0 && meta.team_id > 0 && meta.team_id == local_team) continue;

                        uint64_t root = read_val<uint64_t>(act + off.root_comp_off);
                        if (!is_valid_ptr(root)) continue;
                        Vec3 pos{};
                        if (!read_mem(root + off.root_pos_off, &pos, sizeof(pos))) continue;

                        float dx = pos.x - cam_loc.x, dy = pos.y - cam_loc.y, dz = pos.z - cam_loc.z;
                        float dist_m = has_cam ? (sqrtf(dx * dx + dy * dy + dz * dz) / 100.0f) : 0.0f;
                        if (has_cam && dist_m > cfg.max_dist_m) continue;

                        if (kind == ENT_BOT) ++bot_count;
                        else ++enemy_count;

                        float last_submit = read_val<float>(mesh + off.last_submit_off);
                        float last_render = read_val<float>(mesh + off.last_render_off);
                        bool raw_vis = (last_render > 0.0f) && (last_submit > 0.0f) &&
                                       (fabsf(last_submit - last_render) < 0.025f);
                        bool is_vis = get_smoothed_vis(act, raw_vis);

                        float cr = is_vis ? 0.15f : 1.0f;
                        float cg = is_vis ? 1.0f  : 0.22f;
                        float cb = is_vis ? 0.35f : 0.22f;

                        if (cfg.draw_radar && has_cam && dist_m <= cfg.radar_range_m) {
                            float yaw_rad = cam_rot.yaw * 0.01745329f;
                            float rel_x = (dx * sinf(yaw_rad) - dy * cosf(yaw_rad)) / 100.0f;
                            float rel_y = (dx * cosf(yaw_rad) + dy * sinf(yaw_rad)) / 100.0f;
                            float rx = kRadarX + (rel_x / cfg.radar_range_m) * (kRadarR - 6.0f);
                            float ry = kRadarY - (rel_y / cfg.radar_range_m) * (kRadarR - 6.0f);
                            glr.draw_filled(rx - 3.5f, ry - 3.5f, rx + 3.5f, ry + 3.5f, cr, cg, cb, 0.95f);
                        }

                        float foot_x = 0, foot_y = 0, foot_d = 0;
                        float head_x = 0, head_y = 0, head_d = 0;
                        bool on_foot = w2s_project(vmat, {pos.x, pos.y, pos.z - 88.0f}, half_w, half_h, foot_x, foot_y, foot_d);
                        bool on_head = w2s_project(vmat, {pos.x, pos.y, pos.z + 92.0f}, half_w, half_h, head_x, head_y, head_d);

                        if (!on_foot || !on_head || foot_d < 40.0f) {
                            if (cfg.draw_arrows) {
                                float vx = head_x - half_w, vy = head_y - half_h;
                                float len = hypotf(vx, vy);
                                if (len > 1.0f) {
                                    vx /= len; vy /= len;
                                    float ex = half_w + vx * (half_w - 48.0f);
                                    float ey = half_h + vy * (half_h - 48.0f);
                                    glr.draw_triangle(ex + vx * 14.0f, ey + vy * 14.0f,
                                                      ex - vy * 8.0f,  ey + vx * 8.0f,
                                                      ex + vy * 8.0f,  ey - vx * 8.0f,
                                                      cr, cg, cb, 0.90f);
                                }
                            }
                            continue;
                        }

                        float box_h = fabsf(foot_y - head_y);
                        if (box_h < 6.0f || box_h > 1400.0f) continue;
                        float box_w = box_h * 0.48f;
                        float top_y = (head_y < foot_y) ? head_y : foot_y;
                        float bot_y = (head_y > foot_y) ? head_y : foot_y;
                        float left_x = head_x - box_w * 0.5f, right_x = head_x + box_w * 0.5f;

                        if (cfg.draw_lines) {
                            glr.draw_line(half_w, 48.0f, head_x, top_y, cr, cg, cb, 0.55f);
                        }
                        if (cfg.draw_boxes) {
                            if (cfg.full_box) glr.draw_box_rect(left_x, top_y, right_x, bot_y, cr, cg, cb, 0.95f);
                            else glr.draw_corners(left_x, top_y, right_x, bot_y, cr, cg, cb, 0.95f);
                        }
                        if (cfg.draw_health) {
                            float ratio = (hp > 100.0f) ? 1.0f : (hp / 100.0f);
                            float bar_h = (bot_y - top_y) * ratio;
                            float hr = (ratio < 0.5f) ? 1.0f : (1.0f - ratio) * 2.0f;
                            float hg = (ratio > 0.5f) ? 1.0f : ratio * 2.0f;
                            glr.draw_filled(left_x - 8.0f, top_y, left_x - 3.0f, bot_y, 0.0f, 0.0f, 0.0f, 0.65f);
                            glr.draw_filled(left_x - 8.0f, bot_y - bar_h, left_x - 3.0f, bot_y, hr, hg, 0.2f, 0.95f);
                        }

                        uint32_t c2w_off = resolve_c2w_offset(mesh, pos);
                        FTransform c2w{};
                        if (cfg.draw_bones && c2w_off != 0 && read_mem(mesh + c2w_off, &c2w, sizeof(c2w))) {
                            draw_full_body_skeleton(glr, vmat, half_w, half_h, mesh, off, c2w,
                                                    left_x, right_x, top_y, bot_y);
                        }

                        if (cfg.draw_labels) {
                            char hdr[68] = {0};
                            if (meta.team_id > 0) {
                                snprintf(hdr, sizeof(hdr), "[%d] %s", meta.team_id, meta.name);
                            } else {
                                snprintf(hdr, sizeof(hdr), "%s", meta.name);
                            }
                            float hw = static_cast<float>(strlen(hdr)) * 12.0f;
                            float hx = head_x - hw * 0.5f;
                            glr.draw_filled(hx - 4.0f, top_y - 22.0f, hx + hw + 4.0f, top_y - 4.0f, 0.05f, 0.05f, 0.08f, 0.72f);
                            glr.draw_text(hx, top_y - 19.0f, 2.0f, hdr, 1.0f, 1.0f, 1.0f, 0.98f);

                            char dtxt[16] = {0};
                            snprintf(dtxt, sizeof(dtxt), "%dM", static_cast<int>(dist_m + 0.5f));
                            float dw = static_cast<float>(strlen(dtxt)) * 12.0f;
                            glr.draw_text(head_x - dw * 0.5f, bot_y + 5.0f, 2.0f, dtxt, 1.0f, 0.9f, 0.25f, 0.98f);
                        }
                    }
                }
            }
        }

        const char *state_tag = (g_tgt_pid <= 0) ? "WAIT_PID" : (!ready ? "NO_OFFSETS" : "ACTIVE");
        char banner[72] = {0};
        snprintf(banner, sizeof(banner), "ENEMIES:%d  BOTS:%d  [%s]",
                 enemy_count, bot_count, state_tag);
        float bw = static_cast<float>(strlen(banner)) * 14.0f;
        float bx = half_w - bw * 0.5f;
        glr.draw_filled(bx - 14.0f, 12.0f, bx + bw + 14.0f, 42.0f, 0.06f, 0.07f, 0.10f, 0.80f);
        glr.draw_text(bx, 18.0f, 2.4f, banner, 1.0f, 0.30f, 0.30f, 0.98f);

        if (now - last_log >= 5) {
            printf("[STATUS] state=%s pid=%d actors=%d enemies=%d bots=%d\n",
                   state_tag, g_tgt_pid, actor_count, enemy_count, bot_count);
            fflush(stdout);
            last_log = now;
        }

        glr.flush();
        eglSwapBuffers(dpy, egl_surf);
    }

    void *tx_hide = calloc(1, 4096); tx_ctor(tx_hide);
    tx_set_flags(tx_hide, &sc, 1, 1); tx_apply(tx_hide, true, false);
    free(tx_hide); free(tx); free(client);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(dpy, egl_surf); eglDestroyContext(dpy, egl_ctx); eglTerminate(dpy);
    if (g_drv_fd >= 0) close(g_drv_fd);
    printf("[OK] Cleanly stopped\n");
    return 0;
}
