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
    uint32_t done = 0;
    while (done < size) {
        uint32_t chunk = (size - done > 2048) ? 2048 : (size - done);
        kdisp_read_req req{g_pid, chunk, c + done, reinterpret_cast<uint64_t>(dst + done)};
        if (ioctl(g_fd, KDISP_IOC_READ_MEM, &req) != 0) return false;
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

int main() {
    g_pid = find_pid("com.pubg.imobile");
    if (g_pid <= 0) { printf("FAIL: BGMI not running\n"); return 1; }
    g_fd = open("/dev/kdisp_sync", O_RDWR);
    if (g_fd < 0) { printf("FAIL: open /dev/kdisp_sync (%s)\n", strerror(errno)); return 1; }

    kdisp_mod_req mreq{};
    mreq.pid = g_pid;
    strncpy(mreq.name, "libUE4.so", sizeof(mreq.name) - 1);
    if (ioctl(g_fd, KDISP_IOC_MOD_BASE, &mreq) != 0) { printf("FAIL: libUE4.so not found\n"); return 1; }

    uint64_t gn_p1 = read_val<uint64_t>(mreq.base + 0xEDDC120ULL);
    uint64_t gnames = is_valid_ptr(gn_p1) ? read_val<uint64_t>(gn_p1 + 0x110ULL) : 0;
    uint64_t gw_p1 = read_val<uint64_t>(mreq.base + 0xF386000ULL);
    uint64_t uworld = is_valid_ptr(gw_p1) ? read_val<uint64_t>(gw_p1 - 0x20ULL) : 0;
    uint64_t level = is_valid_ptr(uworld) ? read_val<uint64_t>(uworld + 0x30ULL) : 0;
    uint64_t actors = is_valid_ptr(level) ? read_val<uint64_t>(level + 0xA0ULL) : 0;
    int32_t count = is_valid_ptr(level) ? read_val<int32_t>(level + 0xA8ULL) : 0;

    if (!is_valid_ptr(gnames) || !is_valid_ptr(actors) || count <= 0 || count > 15000) {
        printf("FAIL: invalid UWorld/Actors\n");
        return 1;
    }

    uint64_t pc = 0, pawn = 0;
    for (int i = 0; i < count; ++i) {
        uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
        if (!is_valid_ptr(act)) continue;
        char cname[96];
        if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), cname, sizeof(cname))) continue;
        if (!pc && strstr(cname, "PlayerController")) {
            pc = act;
            printf("Found PC: %s (0x%llX)\n", cname, static_cast<unsigned long long>(clean_ptr(pc)));
        }
        if (!pawn && strstr(cname, "BP_PlayerPawn")) {
            pawn = act;
            printf("Found Pawn: %s (0x%llX)\n", cname, static_cast<unsigned long long>(clean_ptr(pawn)));
        }
    }

    if (pc) {
        uint8_t buf[0x600] = {0};
        if (read_mem(pc, buf, sizeof(buf))) {
            printf("\n--- ControlRotation candidates (Pitch, Yaw, Roll) ---\n");
            for (uint32_t off = 0x380; off <= 0x520; off += 4) {
                float r[3];
                memcpy(r, buf + off, sizeof(r));
                if (!std::isfinite(r[0]) || !std::isfinite(r[1]) || !std::isfinite(r[2])) continue;
                bool pitch_ok = (fabsf(r[0]) <= 89.9f || (r[0] >= 270.0f && r[0] <= 360.0f));
                bool yaw_ok = (fabsf(r[1]) > 0.5f && fabsf(r[1]) <= 360.0f);
                bool roll_ok = (fabsf(r[2]) < 1.0f);
                if (pitch_ok && yaw_ok && roll_ok) {
                    printf("  PC+0x%X: (%.2f, %.2f, %.2f)\n", off, r[0], r[1], r[2]);
                }
            }
            printf("\n--- PC Camera/Pawn pointers ---\n");
            for (uint32_t off = 0x380; off <= 0x580; off += 8) {
                uint64_t ptr = 0;
                memcpy(&ptr, buf + off, sizeof(ptr));
                if (!is_valid_ptr(ptr)) continue;
                char oname[96];
                if (read_fname(gnames, read_val<uint32_t>(ptr + 0x18ULL), oname, sizeof(oname))) {
                    if (strstr(oname, "Camera") || strstr(oname, "Pawn") || strstr(oname, "Character")) {
                        printf("  PC+0x%X -> %s\n", off, oname);
                    }
                }
            }
        }
    }

    if (pawn) {
        uint8_t pbuf[0x2800] = {0};
        if (read_mem(pawn, pbuf, sizeof(pbuf))) {
            printf("\n--- Pawn WeaponManager / ShootWeapon pointers ---\n");
            for (uint32_t off = 0x1800; off <= 0x27F0; off += 8) {
                uint64_t ptr = 0;
                memcpy(&ptr, pbuf + off, sizeof(ptr));
                if (!is_valid_ptr(ptr)) continue;
                char oname[96];
                if (read_fname(gnames, read_val<uint32_t>(ptr + 0x18ULL), oname, sizeof(oname))) {
                    if (strstr(oname, "Weapon") || strstr(oname, "Shoot")) {
                        printf("  Pawn+0x%X -> %s\n", off, oname);
                    }
                }
            }
        }
    }

    close(g_fd);
    return 0;
}
