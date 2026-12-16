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
    if (g_fd < 0 || g_pid <= 0) return false;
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
        char path[64], cmd[256] = {0};
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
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
    if (!is_valid_ptr(gnames_arr) || id == 0 || id > 2000000) return false;
    uint64_t chunk = read_val<uint64_t>(gnames_arr + static_cast<uint64_t>(id / 0x4000) * 8ULL);
    if (!is_valid_ptr(chunk)) return false;
    uint64_t entry = read_val<uint64_t>(chunk + static_cast<uint64_t>(id % 0x4000) * 8ULL);
    if (!is_valid_ptr(entry) || !read_mem(entry + 0x0CULL, out, static_cast<uint32_t>(max_len - 1))) {
        return false;
    }
    out[max_len - 1] = '\0';
    size_t len = strlen(out);
    if (len < 3) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isprint(static_cast<unsigned char>(out[i]))) return false;
    }
    return true;
}

static bool looks_like_ftransform(const uint8_t *b) {
    float q[4], t[3], s[3];
    memcpy(q, b + 0x00, sizeof(q));
    memcpy(t, b + 0x10, sizeof(t));
    memcpy(s, b + 0x20, sizeof(s));
    for (int i = 0; i < 4; ++i) if (!std::isfinite(q[i])) return false;
    for (int i = 0; i < 3; ++i) if (!std::isfinite(t[i]) || !std::isfinite(s[i])) return false;
    float qlen = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    return (fabsf(qlen - 1.0f) < 0.08f &&
            fabsf(s[0] - 1.0f) < 0.15f &&
            fabsf(s[1] - 1.0f) < 0.15f &&
            fabsf(s[2] - 1.0f) < 0.15f);
}

static void probe_pc(uint64_t gnames, uint64_t pc) {
    printf("\n--- PlayerController (0x%llX) ---\n", static_cast<unsigned long long>(clean_ptr(pc)));
    uint8_t pbuf[0x800] = {0};
    if (!read_mem(pc, pbuf, sizeof(pbuf))) {
        printf("  WARN: failed to read PlayerController memory\n");
        return;
    }

    // Scan plausible FRotator (Pitch, Yaw, Roll in degrees) candidates
    for (uint32_t off = 0x380; off <= 0x620; off += 4) {
        float rot[3];
        memcpy(rot, pbuf + off, sizeof(rot));
        if (std::isfinite(rot[0]) && std::isfinite(rot[1]) && std::isfinite(rot[2]) &&
            fabsf(rot[0]) <= 90.5f && fabsf(rot[1]) <= 180.5f && fabsf(rot[2]) <= 90.5f &&
            (fabsf(rot[0]) > 0.01f || fabsf(rot[1]) > 0.01f)) {
            printf("  Rotator candidate +0x%X: pitch=%.2f yaw=%.2f roll=%.2f\n",
                   off, rot[0], rot[1], rot[2]);
        }
    }

    // Scan pointer fields that point to objects with recognizable FNames
    for (uint32_t off = 0x400; off <= 0x680; off += 8) {
        uint64_t ptr = 0;
        memcpy(&ptr, pbuf + off, sizeof(ptr));
        if (!is_valid_ptr(ptr)) continue;
        uint32_t fid = read_val<uint32_t>(ptr + 0x18ULL);
        char cname[96];
        if (read_fname(gnames, fid, cname, sizeof(cname))) {
            if (strstr(cname, "Pawn") || strstr(cname, "Camera") ||
                strstr(cname, "Weapon") || strstr(cname, "Shoot") || strstr(cname, "Character")) {
                printf("  PC ptr +0x%X -> 0x%llX (%s)\n",
                       off, static_cast<unsigned long long>(clean_ptr(ptr)), cname);
            }
        }
    }
}

static void probe_weapon_refs(uint64_t gnames, uint64_t local_pawn) {
    printf("\n--- LocalPawn Weapon / Component Scan (0x%llX) ---\n",
           static_cast<unsigned long long>(clean_ptr(local_pawn)));
    uint8_t abuf[0x1600] = {0};
    if (!read_mem(local_pawn, abuf, sizeof(abuf))) {
        printf("  WARN: failed to read LocalPawn memory\n");
        return;
    }

    for (uint32_t off = 0x500; off < sizeof(abuf) - 8; off += 8) {
        uint64_t ptr = 0;
        memcpy(&ptr, abuf + off, sizeof(ptr));
        if (!is_valid_ptr(ptr)) continue;
        uint32_t fid = read_val<uint32_t>(ptr + 0x18ULL);
        char cname[96];
        if (read_fname(gnames, fid, cname, sizeof(cname))) {
            if (strstr(cname, "Weapon") || strstr(cname, "Gun") || strstr(cname, "Fire") ||
                strstr(cname, "Shoot") || strstr(cname, "Bullet") || strstr(cname, "Ballistic")) {
                printf("  Pawn ptr +0x%X -> 0x%llX (%s)\n",
                       off, static_cast<unsigned long long>(clean_ptr(ptr)), cname);
            }
        }
    }
}

static void probe_bones(uint64_t pawn, const char *label) {
    printf("\n--- Bone Probe: %s (0x%llX) ---\n",
           label, static_cast<unsigned long long>(clean_ptr(pawn)));
    uint64_t mesh = read_val<uint64_t>(pawn + 0x510ULL);
    if (!is_valid_ptr(mesh)) {
        printf("  WARN: Mesh at +0x510 invalid\n");
        return;
    }

    uint8_t mbuf[0xB00] = {0};
    if (!read_mem(mesh, mbuf, sizeof(mbuf))) {
        printf("  WARN: failed to read Mesh\n");
        return;
    }

    for (uint32_t boff = 0x700; boff <= 0xA80; boff += 8) {
        uint64_t bptr = 0;
        int32_t bcnt = 0, bmax = 0;
        memcpy(&bptr, mbuf + boff, sizeof(bptr));
        memcpy(&bcnt, mbuf + boff + 8, sizeof(bcnt));
        memcpy(&bmax, mbuf + boff + 12, sizeof(bmax));
        if (!is_valid_ptr(bptr) || bcnt < 30 || bcnt > 220 || bmax < bcnt || bmax > 300) continue;

        uint8_t bone0[0x30] = {0};
        if (read_mem(bptr, bone0, sizeof(bone0)) && looks_like_ftransform(bone0)) {
            printf("  BoneArray candidate at Mesh+0x%X (ptr=0x%llX, count=%d, max=%d)\n",
                   boff, static_cast<unsigned long long>(clean_ptr(bptr)), bcnt, bmax);

            // Sample indices commonly near pelvis/spine/neck/head in UE4/BGMI skeletons
            const int sample_idx[] = {0, 1, 2, 4, 5, 6, 8, 12, 15, 20, 30, 50};
            for (int idx : sample_idx) {
                if (idx >= bcnt) continue;
                uint8_t bbuf[0x30] = {0};
                if (read_mem(bptr + static_cast<uint64_t>(idx) * 0x30ULL, bbuf, sizeof(bbuf))) {
                    float t[3];
                    memcpy(t, bbuf + 0x10, sizeof(t));
                    printf("    bone[%2d]: (%.1f, %.1f, %.1f)\n", idx, t[0], t[1], t[2]);
                }
            }
            return;
        }
    }
    printf("  INFO: no BoneArray FTransform array matched in Mesh+0x700..0xA80\n");
}

int main() {
    g_pid = find_pid("com.pubg.imobile");
    if (g_pid <= 0) {
        printf("FAIL: com.pubg.imobile not running\n");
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
        printf("FAIL: libUE4.so lookup failed\n");
        close(g_fd);
        return 1;
    }

    uint64_t ue4_base = mreq.base;
    uint64_t gn_p1 = read_val<uint64_t>(ue4_base + 0xEDDC120ULL);
    uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + 0x110ULL) : 0;
    uint64_t gw_p1 = read_val<uint64_t>(ue4_base + 0xF386000ULL);
    uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 - 0x20ULL) : 0;
    uint64_t level = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + 0x30ULL) : 0;
    uint64_t actors = is_valid_ptr(level) ? read_val<uint64_t>(level + 0xA0ULL) : 0;
    int32_t count = is_valid_ptr(level) ? read_val<int32_t>(level + 0xA8ULL) : 0;

    printf("BGMI PID=%d libUE4=0x%llX actors=%d\n",
           g_pid, static_cast<unsigned long long>(ue4_base), count);

    if (!is_valid_ptr(gnames) || !is_valid_ptr(actors) || count <= 0 || count > 15000) {
        printf("FAIL: invalid GNames or ActorArray\n");
        close(g_fd);
        return 1;
    }

    uint64_t pc = 0, local_pawn = 0, sample_enemy = 0;
    for (int i = 0; i < count; ++i) {
        uint64_t act = clean_ptr(read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL));
        if (!is_valid_ptr(act)) continue;
        char cname[96];
        if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), cname, sizeof(cname))) continue;

        if (!pc && strstr(cname, "PlayerController") != nullptr) {
            pc = act;
            local_pawn = clean_ptr(read_val<uint64_t>(pc + 0x4B8ULL));
        } else if (!sample_enemy &&
                   (strstr(cname, "BP_PlayerPawn") || strstr(cname, "STExtraPlayer") ||
                    strstr(cname, "TrainingAI") || strstr(cname, "BotPawn"))) {
            if (act != local_pawn) sample_enemy = act;
        }
        if (pc && local_pawn && sample_enemy) break;
    }

    if (is_valid_ptr(pc)) probe_pc(gnames, pc);
    if (is_valid_ptr(local_pawn)) probe_weapon_refs(gnames, local_pawn);
    if (is_valid_ptr(sample_enemy)) probe_bones(sample_enemy, "SAMPLE_PAWN");
    else if (is_valid_ptr(local_pawn)) probe_bones(local_pawn, "LOCAL_PAWN");

    close(g_fd);
    return 0;
}
