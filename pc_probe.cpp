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

struct kdisp_read_req { int32_t pid; uint32_t size; uint64_t addr; uint64_t buf; };
struct kdisp_mod_req { int32_t pid; uint32_t reserved; uint64_t base; char name[64]; };
#define KDISP_IOC_MAGIC 'K'
#define KDISP_IOC_READ_MEM _IOWR(KDISP_IOC_MAGIC, 1, struct kdisp_read_req)
#define KDISP_IOC_MOD_BASE _IOWR(KDISP_IOC_MAGIC, 2, struct kdisp_mod_req)

static int g_fd = -1;
static pid_t g_pid = -1;

static uint64_t clean_ptr(uint64_t p) { return p & 0x00FFFFFFFFFFFFFFULL; }
static bool is_valid_ptr(uint64_t p) {
    uint64_t c = clean_ptr(p);
    return (c >= 0x10000000ULL && c <= 0x00007FFFFFFFFFFFULL);
}

static bool read_mem(uint64_t addr, void *out, uint32_t size) {
    uint64_t c = clean_ptr(addr);
    if (!is_valid_ptr(c) || size == 0) return false;
    auto *dst = reinterpret_cast<uint8_t *>(out);
    for (uint32_t done = 0; done < size; ) {
        uint32_t chunk = (size - done > 2048) ? 2048 : (size - done);
        kdisp_read_req req{g_pid, chunk, c + done, reinterpret_cast<uint64_t>(dst + done)};
        if (ioctl(g_fd, KDISP_IOC_READ_MEM, &req) != 0) return false;
        done += chunk;
    }
    return true;
}

template <typename T>
static T read_val(uint64_t addr) { T v{}; read_mem(addr, &v, sizeof(T)); return v; }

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

static bool read_fname(uint64_t gnames, uint32_t id, char *out, size_t len) {
    out[0] = '\0';
    if (!is_valid_ptr(gnames) || id == 0 || id > 2000000) return false;
    uint64_t chunk = read_val<uint64_t>(gnames + static_cast<uint64_t>(id / 0x4000) * 8ULL);
    if (!is_valid_ptr(chunk)) return false;
    uint64_t entry = read_val<uint64_t>(chunk + static_cast<uint64_t>(id % 0x4000) * 8ULL);
    if (!is_valid_ptr(entry) || !read_mem(entry + 0x0CULL, out, static_cast<uint32_t>(len - 1))) return false;
    out[len - 1] = '\0';
    return strlen(out) >= 3 && isprint(static_cast<unsigned char>(out[0]));
}

int main() {
    g_pid = find_pid("com.pubg.imobile");
    g_fd = open("/dev/kdisp_sync", O_RDWR);
    if (g_pid <= 0 || g_fd < 0) { printf("FAIL: BGMI or /dev/kdisp_sync missing\n"); return 1; }

    kdisp_mod_req mreq{g_pid, 0, 0, "libUE4.so"};
    if (ioctl(g_fd, KDISP_IOC_MOD_BASE, &mreq) != 0) { printf("FAIL: libUE4.so\n"); return 1; }

    uint64_t gnames = read_val<uint64_t>(read_val<uint64_t>(mreq.base + 0xEDDC120ULL) + 0x110ULL);
    uint64_t uworld = read_val<uint64_t>(read_val<uint64_t>(mreq.base + 0xF386000ULL) - 0x20ULL);
    uint64_t level  = read_val<uint64_t>(uworld + 0x30ULL);
    uint64_t actors = read_val<uint64_t>(level + 0xA0ULL);
    int32_t count   = read_val<int32_t>(level + 0xA8ULL);

    uint64_t pc = 0, pawn = 0;
    for (int i = 0; i < count && i < 15000; ++i) {
        uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
        char cn[96];
        if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), cn, sizeof(cn))) continue;
        if (!pc && strstr(cn, "PlayerController")) pc = act;
        if (!pawn && strstr(cn, "BP_PlayerPawn")) pawn = act;
    }

    // 1. CameraLocation inside CameraManager (PC+0x548)
    float ppos[3] = {0};
    uint64_t root = read_val<uint64_t>(pawn + 0x150ULL);
    read_mem(root + 0x128ULL, ppos, sizeof(ppos));
    uint64_t cam = read_val<uint64_t>(pc + 0x548ULL);
    if (is_valid_ptr(cam)) {
        uint8_t cbuf[0x1800] = {0};
        if (read_mem(cam, cbuf, sizeof(cbuf))) {
            for (uint32_t off = 0x300; off <= 0x17E0; off += 4) {
                float v[3]; memcpy(v, cbuf + off, sizeof(v));
                if (fabsf(v[0] - ppos[0]) < 500.0f && fabsf(v[1] - ppos[1]) < 500.0f && fabsf(v[2] - ppos[2]) < 500.0f &&
                    (fabsf(v[0]) + fabsf(v[1]) > 100.0f)) {
                    printf("CamLoc +0x%X: (%.1f, %.1f, %.1f)\n", off, v[0], v[1], v[2]);
                    off += 0x18;
                }
            }
        }
    }

    // 2. Mesh + LastRenderTime (visibility check)
    for (uint32_t off = 0x3B0; off <= 0x520; off += 8) {
        uint64_t m = read_val<uint64_t>(pawn + off);
        char mn[96];
        if (read_fname(gnames, read_val<uint32_t>(m + 0x18ULL), mn, sizeof(mn)) && strstr(mn, "Mesh")) {
            printf("Mesh Pawn+0x%X -> %s\n", off, mn);
            uint8_t mbuf[0x480] = {0};
            if (read_mem(m, mbuf, sizeof(mbuf))) {
                for (uint32_t roff = 0x200; roff <= 0x450; roff += 4) {
                    float t[2]; memcpy(t, mbuf + roff, sizeof(t));
                    if (t[0] > 5.0f && t[0] < 50000.0f && fabsf(t[0] - t[1]) < 0.5f) {
                        printf("  VisTime Mesh+0x%X: %.2f / %.2f\n", roff, t[0], t[1]);
                    }
                }
            }
            break;
        }
    }

    // 3. CurrentWeapon inside CharacterWeaponManager (Pawn+0x2768)
    uint64_t wmgr = read_val<uint64_t>(pawn + 0x2768ULL);
    if (is_valid_ptr(wmgr)) {
        for (uint32_t off = 0x100; off <= 0x600; off += 8) {
            uint64_t w = read_val<uint64_t>(wmgr + off);
            char wn[96];
            if (read_fname(gnames, read_val<uint32_t>(w + 0x18ULL), wn, sizeof(wn)) &&
                (strstr(wn, "Weapon") || strstr(wn, "Rifle") || strstr(wn, "Shoot") || strstr(wn, "BP_"))) {
                printf("Weapon WMgr+0x%X -> %s\n", off, wn);
            }
        }
    }
    close(g_fd);
    return 0;
}
