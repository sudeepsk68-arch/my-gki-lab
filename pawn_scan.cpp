#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct kdisp_read_req {
    int32_t pid;
    uint32_t size;
    uint64_t addr;
    uint64_t buf;
};

struct kdisp_mod_req {
    int32_t pid;
    uint32_t reserved;
    uint64_t base;
    char name[64];
};

#define KDISP_IOC_MAGIC 'K'
#define KDISP_IOC_READ_MEM _IOWR(KDISP_IOC_MAGIC, 1, struct kdisp_read_req)
#define KDISP_IOC_MOD_BASE _IOWR(KDISP_IOC_MAGIC, 2, struct kdisp_mod_req)

static int g_fd = -1;
static pid_t g_pid = -1;

static uint64_t clean_ptr(uint64_t p) {
    return p & 0x00FFFFFFFFFFFFFFULL;
}

static bool is_valid_ptr(uint64_t p) {
    uint64_t c = clean_ptr(p);
    return (c >= 0x10000000ULL && c <= 0x00007FFFFFFFFFFFULL);
}

static bool read_mem(uint64_t addr, void *out, uint32_t size) {
    uint64_t c = clean_ptr(addr);
    if (!is_valid_ptr(c) || size == 0) return false;
    auto *dst = reinterpret_cast<uint8_t *>(out);
    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = (size - done > 2048) ? 2048 : (size - done);
        kdisp_read_req req{};
        req.pid = g_pid;
        req.size = chunk;
        req.addr = c + done;
        req.buf = reinterpret_cast<uint64_t>(dst + done);
        if (ioctl(g_fd, KDISP_IOC_READ_MEM, &req) != 0) return false;
        done += chunk;
    }
    return true;
}

template <typename T>
static T read_val(uint64_t addr) {
    T val{};
    read_mem(addr, &val, sizeof(T));
    return val;
}

static pid_t find_pid(const char *pkg) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    struct dirent *ent = nullptr;
    while ((ent = readdir(dir)) != nullptr) {
        char *end = nullptr;
        long pid = strtol(ent->d_name, &end, 10);
        if (!end || *end != '\0' || pid <= 0) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        char cmd[256] = {0};
        ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (n > 0 && strcmp(cmd, pkg) == 0) {
            closedir(dir);
            return static_cast<pid_t>(pid);
        }
    }
    closedir(dir);
    return -1;
}

static bool read_fname(uint64_t gnames_arr, uint32_t id, char *out, size_t max_len) {
    out[0] = '\0';
    if (!is_valid_ptr(gnames_arr) || id == 0 || id > 450000) return false;
    uint64_t chunk = read_val<uint64_t>(gnames_arr + static_cast<uint64_t>(id / 0x4000) * 8ULL);
    if (!is_valid_ptr(chunk)) return false;
    uint64_t entry = read_val<uint64_t>(chunk + static_cast<uint64_t>(id % 0x4000) * 8ULL);
    if (!is_valid_ptr(entry)) return false;
    if (!read_mem(entry + 0x0CULL, out, static_cast<uint32_t>(max_len - 1))) return false;
    out[max_len - 1] = '\0';
    size_t len = strlen(out);
    if (len < 3) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isprint(static_cast<unsigned char>(out[i]))) return false;
    }
    return true;
}

static bool is_boring_actor(const char *n) {
    const char *skip[] = {
        "Light", "Fog", "Volume", "Foliage", "Water", "NavMesh", "Sky",
        "Decal", "Camera", "Particle", "Audio", "Sound", "Brush", "Trigger",
        "Spline", "Reflection", "WorldSettings", "StaticMesh", "Emitter",
        "Ambient", "PostProcess", "Landscape", "LevelSequence", "Plane"
    };
    for (const char *s : skip) {
        if (strstr(n, s) != nullptr) return true;
    }
    return false;
}

static bool is_real_pawn(const char *n) {
    if (strstr(n, "Mgr") || strstr(n, "Manager") || strstr(n, "Component") ||
        strstr(n, "Controller") || strstr(n, "State") || strstr(n, "Mode") ||
        strstr(n, "HUD") || strstr(n, "Spawner") || strstr(n, "Proxy")) {
        return false;
    }
    return (strstr(n, "PlayerPawn") != nullptr ||
            strstr(n, "BP_Player") != nullptr ||
            strstr(n, "STExtraPlayer") != nullptr ||
            strstr(n, "STExtraBaseCharacter") != nullptr ||
            strstr(n, "TrainingAI") != nullptr ||
            strstr(n, "ShooterCharacter") != nullptr ||
            strstr(n, "AICharacter") != nullptr ||
            strstr(n, "BotPawn") != nullptr);
}

static bool w2s(const float m[16], float x, float y, float z, float &sx, float &sy) {
    float cx = x * m[0] + y * m[4] + z * m[8]  + m[12];
    float cy = x * m[1] + y * m[5] + z * m[9]  + m[13];
    float cw = x * m[3] + y * m[7] + z * m[11] + m[15];
    if (cw < 0.01f) return false;
    float inv = 1.0f / cw;
    sx = 1280.0f + (cx * inv) * 1280.0f;
    sy = 800.0f  - (cy * inv) * 800.0f;
    return true;
}

static bool looks_like_ftransform(const uint8_t *b) {
    float q[4], t[3], s[3];
    memcpy(q, b + 0x00, sizeof(q));
    memcpy(t, b + 0x10, sizeof(t));
    memcpy(s, b + 0x20, sizeof(s));
    for (int i = 0; i < 4; ++i) if (!std::isfinite(q[i])) return false;
    for (int i = 0; i < 3; ++i) if (!std::isfinite(t[i]) || !std::isfinite(s[i])) return false;
    float qlen = q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3];
    return (fabsf(qlen - 1.0f) < 0.06f &&
            fabsf(s[0] - 1.0f) < 0.08f &&
            fabsf(s[1] - 1.0f) < 0.08f &&
            fabsf(s[2] - 1.0f) < 0.08f);
}

static void dump_pawn_fields(uint64_t act, const char *name, const float vmat[16]) {
    printf("\n=== REAL PAWN: %s (0x%llX) ===\n",
           name, static_cast<unsigned long long>(clean_ptr(act)));
    uint8_t abuf[0x1000] = {0};
    if (!read_mem(act, abuf, sizeof(abuf))) return;

    float bx = 0.0f, by = 0.0f;
    bool has_pos = false;

    for (uint32_t roff = 0x130; roff <= 0x240 && !has_pos; roff += 8) {
        uint64_t root = 0;
        memcpy(&root, abuf + roff, sizeof(root));
        if (!is_valid_ptr(root)) continue;
        uint8_t rbuf[0x280] = {0};
        if (!read_mem(root, rbuf, sizeof(rbuf))) continue;

        for (uint32_t poff = 0x120; poff <= 0x240; poff += 4) {
            float xyz[3];
            memcpy(xyz, rbuf + poff, sizeof(xyz));
            if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) continue;
            float d = fabsf(xyz[0]) + fabsf(xyz[1]) + fabsf(xyz[2]);
            if (d < 100.0f || d > 1500000.0f) continue;

            float sx = 0.0f, sy = 0.0f;
            if (w2s(vmat, xyz[0], xyz[1], xyz[2], sx, sy) &&
                sx >= -800.0f && sx <= 3360.0f && sy >= -800.0f && sy <= 2400.0f) {
                printf("  Root+0x%X -> Pos+0x%X: (%.1f, %.1f, %.1f) scr=(%.0f, %.0f)\n",
                       roff, poff, xyz[0], xyz[1], xyz[2], sx, sy);
                bx = xyz[0]; by = xyz[1]; has_pos = true;
                break;
            }
        }
    }

    printf("  TeamID:");
    int t_shown = 0;
    for (uint32_t toff = 0x850; toff <= 0xA50 && t_shown < 12; toff += 4) {
        int32_t tid = 0;
        memcpy(&tid, abuf + toff, sizeof(tid));
        if (tid >= 1 && tid <= 105) {
            printf(" +0x%X=%d", toff, tid);
            ++t_shown;
        }
    }
    printf("\n");

    int h_shown = 0;
    for (uint32_t hoff = 0xC50; hoff <= 0xF80 && h_shown < 6; hoff += 4) {
        float hp[2];
        memcpy(hp, abuf + hoff, sizeof(hp));
        if (std::isfinite(hp[0]) && std::isfinite(hp[1]) &&
            hp[0] > 0.0f && hp[0] <= 200.0f &&
            hp[1] >= 99.0f && hp[1] <= 200.0f && hp[0] <= hp[1]) {
            printf("  Health+0x%X: %.1f / %.1f\n", hoff, hp[0], hp[1]);
            ++h_shown;
        }
    }

    for (uint32_t moff = 0x3B0; moff <= 0x550; moff += 8) {
        uint64_t mesh = 0;
        memcpy(&mesh, abuf + moff, sizeof(mesh));
        if (!is_valid_ptr(mesh)) continue;
        uint8_t mbuf[0xA00] = {0};
        if (!read_mem(mesh, mbuf, sizeof(mbuf))) continue;

        int c2w_off = -1;
        for (uint32_t coff = 0x180; coff <= 0x260; coff += 0x10) {
            if (looks_like_ftransform(mbuf + coff)) {
                float t[3];
                memcpy(t, mbuf + coff + 0x10, sizeof(t));
                if (!has_pos || (fabsf(t[0] - bx) < 300.0f && fabsf(t[1] - by) < 300.0f)) {
                    c2w_off = static_cast<int>(coff);
                    break;
                }
            }
        }
        if (c2w_off < 0) continue;

        for (uint32_t boff = 0x760; boff <= 0x9B0; boff += 8) {
            uint64_t bptr = 0;
            int32_t bcnt = 0, bmax = 0;
            memcpy(&bptr, mbuf + boff, sizeof(bptr));
            memcpy(&bcnt, mbuf + boff + 8, sizeof(bcnt));
            memcpy(&bmax, mbuf + boff + 12, sizeof(bmax));
            if (!is_valid_ptr(bptr) || bcnt < 40 || bcnt > 160 || bmax < bcnt || bmax > 256) continue;
            uint8_t bone0[0x30] = {0};
            if (read_mem(bptr, bone0, sizeof(bone0)) && looks_like_ftransform(bone0)) {
                printf("  Mesh+0x%X -> C2W+0x%X, BoneArray+0x%X (count=%d)\n",
                       moff, c2w_off, boff, bcnt);
                return;
            }
        }
    }
}

int main() {
    g_pid = find_pid("com.pubg.imobile");
    if (g_pid <= 0) {
        printf("FAIL: BGMI not running\n");
        return 1;
    }
    g_fd = open("/dev/kdisp_sync", O_RDWR);
    if (g_fd < 0) {
        printf("FAIL: open /dev/kdisp_sync (%s)\n", strerror(errno));
        return 1;
    }

    kdisp_mod_req mreq{};
    mreq.pid = g_pid;
    strncpy(mreq.name, "libUE4.so", sizeof(mreq.name) - 1);
    if (ioctl(g_fd, KDISP_IOC_MOD_BASE, &mreq) != 0) {
        printf("FAIL: libUE4.so not found\n");
        close(g_fd);
        return 1;
    }

    uint64_t gn_p1 = read_val<uint64_t>(mreq.base + 0xEDDC120ULL);
    uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + 0x110ULL) : 0;

    uint64_t gw_p1 = read_val<uint64_t>(mreq.base + 0xF386000ULL);
    uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 - 0x20ULL) : 0;
    uint64_t level = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + 0x30ULL) : 0;

    uint64_t vm_p1 = read_val<uint64_t>(mreq.base + 0xF35CE70ULL);
    uint64_t vbase = is_valid_ptr(vm_p1) ? read_val<uint64_t>(vm_p1 + 0xC0ULL) : 0;
    float vmat[16] = {0};
    if (is_valid_ptr(vbase)) {
        read_mem(vbase + 0x9D0ULL, vmat, sizeof(vmat));
    }

    if (!is_valid_ptr(gnames) || !is_valid_ptr(uworld) || !is_valid_ptr(level)) {
        printf("FAIL: invalid GNames/UWorld/Level\n");
        close(g_fd);
        return 1;
    }

    char wname[96];
    if (read_fname(gnames, read_val<uint32_t>(uworld + 0x18ULL), wname, sizeof(wname))) {
        printf("UWorld: %s (0x%llX)\n", wname, static_cast<unsigned long long>(clean_ptr(uworld)));
    }

    // 1. Inspect key UWorld UObject pointers (GameState, NetDriver, GameInstance, etc.)
    for (uint32_t off = 0x30; off <= 0x200; off += 8) {
        uint64_t obj = read_val<uint64_t>(uworld + off);
        if (!is_valid_ptr(obj)) continue;
        char oname[96];
        if (read_fname(gnames, read_val<uint32_t>(obj + 0x18ULL), oname, sizeof(oname))) {
            if (strstr(oname, "Level") || strstr(oname, "Game") || strstr(oname, "Net") ||
                strstr(oname, "State") || strstr(oname, "Inst") || strstr(oname, "Mode")) {
                printf("  UWorld+0x%X: %s\n", off, oname);
            }
        }
    }

    // 2. Locate UWorld->Levels (TArray<ULevel*> where Levels[0] == PersistentLevel)
    uint64_t levels_arr = 0;
    int32_t levels_cnt = 0;
    for (uint32_t loff = 0x100; loff <= 0x200; loff += 8) {
        uint64_t lptr = read_val<uint64_t>(uworld + loff);
        int32_t lcnt = read_val<int32_t>(uworld + loff + 8ULL);
        int32_t lmax = read_val<int32_t>(uworld + loff + 12ULL);
        if (is_valid_ptr(lptr) && lcnt >= 1 && lcnt <= 64 && lmax >= lcnt && lmax <= 128) {
            uint64_t lvl0 = read_val<uint64_t>(lptr);
            if (clean_ptr(lvl0) == clean_ptr(level)) {
                levels_arr = lptr;
                levels_cnt = lcnt;
                printf("Levels(+0x%X): count=%d\n", loff, lcnt);
                break;
            }
        }
    }

    // 3. Scan PersistentLevel + any streaming SubLevels
    int pawns_dumped = 0;
    int shown_names = 0;
    int total_levels = (levels_cnt > 0) ? levels_cnt : 1;

    for (int lv = 0; lv < total_levels; ++lv) {
        uint64_t cur_lvl = (levels_cnt > 0)
            ? read_val<uint64_t>(levels_arr + static_cast<uint64_t>(lv) * 8ULL)
            : level;
        if (!is_valid_ptr(cur_lvl)) continue;

        uint64_t actors = read_val<uint64_t>(cur_lvl + 0xA0ULL);
        int32_t count = read_val<int32_t>(cur_lvl + 0xA8ULL);
        if (!is_valid_ptr(actors) || count <= 0 || count > 15000) continue;

        if (lv == 0 || count > 20) {
            printf("Level[%d] actors=%d\n", lv, count);
        }

        for (int i = 0; i < count; ++i) {
            uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
            if (!is_valid_ptr(act)) continue;
            char name[96];
            if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), name, sizeof(name))) continue;

            if (is_real_pawn(name)) {
                if (pawns_dumped < 2) {
                    dump_pawn_fields(act, name, vmat);
                    ++pawns_dumped;
                }
            } else if (lv == 0 && shown_names < 18 && !is_boring_actor(name)) {
                printf("  L0[%d]: %s\n", i, name);
                ++shown_names;
            }
        }
    }

    close(g_fd);
    return 0;
}
