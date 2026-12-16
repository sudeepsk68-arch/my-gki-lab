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

static bool read_fstring(uint64_t pawn_addr, uint32_t off, char *out, size_t out_sz) {
    uint64_t data = read_val<uint64_t>(pawn_addr + off);
    int32_t count = read_val<int32_t>(pawn_addr + off + 8);
    int32_t maxc  = read_val<int32_t>(pawn_addr + off + 12);
    if (!is_valid_ptr(data) || count < 3 || count > 32 || maxc < count || maxc > 64) return false;
    uint16_t raw[33] = {0};
    if (!read_mem(data, raw, static_cast<uint32_t>(count * 2))) return false;
    size_t pos = 0;
    int valid_chars = 0;
    for (int i = 0; i < count && pos + 1 < out_sz; ++i) {
        if (raw[i] == 0) break;
        if (raw[i] >= 32 && raw[i] <= 126) {
            out[pos++] = static_cast<char>(raw[i]);
            ++valid_chars;
        } else {
            return false;
        }
    }
    out[pos] = '\0';
    return valid_chars >= 3;
}
static void inspect_pawn(const char *tag, uint64_t pawn) {
    printf("\n=== %s (0x%llX) ===\n", tag, static_cast<unsigned long long>(clean_ptr(pawn)));
    uint32_t name_off = 0;
    for (uint32_t off = 0x700; off <= 0xC00; off += 8) {
        char s[40] = {0};
        if (read_fstring(pawn, off, s, sizeof(s))) {
            printf("  FString +0x%X: \"%s\"\n", off, s);
            if (!name_off) name_off = off;
        }
    }

    uint32_t t_start = (name_off > 0x80) ? (name_off - 0x80) : 0x800;
    uint32_t t_end   = (name_off > 0)    ? (name_off + 0x100) : 0xB00;
    printf("  TeamID candidates (0x%X..0x%X):", t_start, t_end);
    for (uint32_t off = t_start; off <= t_end; off += 4) {
        int32_t v = read_val<int32_t>(pawn + off);
        if (v >= 1 && v <= 100) printf(" +0x%X=%d", off, v);
    }
    printf("\n");

    uint64_t mesh = read_val<uint64_t>(pawn + 0x510ULL);
    if (is_valid_ptr(mesh)) {
        uint8_t mbuf[0x720] = {0};
        if (read_mem(mesh, mbuf, sizeof(mbuf))) {
            for (uint32_t roff = 0x200; roff <= 0x6F0; roff += 4) {
                float t[3];
                memcpy(t, mbuf + roff, sizeof(t));
                if (std::isfinite(t[0]) && std::isfinite(t[1]) && std::isfinite(t[2]) &&
                    t[0] > 5.0f && t[0] < 100000.0f &&
                    fabsf(t[0] - t[1]) < 2.0f && fabsf(t[1] - t[2]) < 5.0f) {
                    printf("  MeshVis +0x%X: (%.2f, %.2f, %.2f)\n", roff, t[0], t[1], t[2]);
                    roff += 8;
                }
            }
        }
    }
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

    uint64_t pc = 0, local_pawn = 0;
    uint64_t others[2] = {0, 0};
    int other_cnt = 0;

    for (int i = 0; i < count && i < 15000; ++i) {
        uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
        if (!is_valid_ptr(act)) continue;
        char cn[96];
        if (!read_fname(gnames, read_val<uint32_t>(act + 0x18ULL), cn, sizeof(cn))) continue;
        if (!pc && strstr(cn, "PlayerController")) {
            pc = act;
            local_pawn = clean_ptr(read_val<uint64_t>(pc + 0x4B8ULL));
        }
    }

    for (int i = 0; i < count && i < 15000 && other_cnt < 2; ++i) {
        uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
        uint64_t ca = clean_ptr(act);
        if (!is_valid_ptr(ca) || ca == local_pawn) continue;
        char cn[96];
        if (!read_fname(gnames, read_val<uint32_t>(ca + 0x18ULL), cn, sizeof(cn))) continue;
        if (strstr(cn, "BP_PlayerPawn") || strstr(cn, "TrainingAI") || strstr(cn, "STExtraPlayer")) {
            others[other_cnt++] = ca;
        }
    }

    if (is_valid_ptr(local_pawn)) inspect_pawn("LOCAL_PAWN", local_pawn);
    for (int i = 0; i < other_cnt; ++i) {
        char label[32];
        snprintf(label, sizeof(label), "OTHER_PAWN_%d", i + 1);
        inspect_pawn(label, others[i]);
    }

    close(g_fd);
    return 0;
}
