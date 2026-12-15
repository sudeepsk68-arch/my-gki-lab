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
    if (!is_valid_ptr(c) || size == 0 || size > 4096) return false;
    kdisp_read_req req{};
    req.pid = g_pid;
    req.size = size;
    req.addr = c;
    req.buf = reinterpret_cast<uint64_t>(out);
    return ioctl(g_fd, KDISP_IOC_READ_MEM, &req) == 0;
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

static bool read_fname(uint64_t gnames_arr, uint32_t id, uint32_t str_off, char *out, size_t max_len) {
    out[0] = '\0';
    if (!is_valid_ptr(gnames_arr) || id > 500000) return false;
    uint64_t chunk = read_val<uint64_t>(gnames_arr + static_cast<uint64_t>(id / 0x4000) * 8ULL);
    if (!is_valid_ptr(chunk)) return false;
    uint64_t entry = read_val<uint64_t>(chunk + static_cast<uint64_t>(id % 0x4000) * 8ULL);
    if (!is_valid_ptr(entry)) return false;
    if (!read_mem(entry + str_off, out, static_cast<uint32_t>(max_len - 1))) return false;
    out[max_len - 1] = '\0';
    if (out[0] == '\0') return false;
    for (size_t i = 0; out[i] != '\0'; ++i) {
        if (!isprint(static_cast<unsigned char>(out[i]))) return false;
    }
    return true;
}

static bool probe_gnames(uint64_t ue4_base, uint64_t &out_arr, uint32_t &out_stroff) {
    const uint64_t offsets[] = {0xEDDC120ULL, 0xEDB0120ULL};
    const uint32_t str_offs[] = {0x10, 0x0C, 0x0E};

    for (uint64_t off : offsets) {
        uint64_t p1 = read_val<uint64_t>(ue4_base + off);
        if (!is_valid_ptr(p1)) continue;

        uint64_t candidates[3] = {
            read_val<uint64_t>(p1 + 0x110ULL),
            p1 + 0x110ULL,
            p1
        };
        const char *labels[3] = {
            "*( *(UE4+off) + 0x110 )",
            "*(UE4+off) + 0x110",
            "*(UE4+off)"
        };

        for (int c = 0; c < 3; ++c) {
            if (!is_valid_ptr(candidates[c])) continue;
            for (uint32_t so : str_offs) {
                char n0[64], n1[64], n2[64];
                if (read_fname(candidates[c], 0, so, n0, sizeof(n0)) &&
                    read_fname(candidates[c], 1, so, n1, sizeof(n1)) &&
                    read_fname(candidates[c], 2, so, n2, sizeof(n2))) {
                    if (strcmp(n0, "None") == 0 || strstr(n1, "Property") != nullptr) {
                        printf("GNames PASS: off=0x%llX chain=[%s] strOff=0x%X -> [0]=%s [1]=%s [2]=%s\n",
                               static_cast<unsigned long long>(off), labels[c], so, n0, n1, n2);
                        out_arr = candidates[c];
                        out_stroff = so;
                        return true;
                    }
                }
            }
        }
    }
    printf("GNames FAIL: none of the candidate chains resolved None/ByteProperty\n");
    return false;
}

static void probe_gworld(uint64_t ue4_base, uint64_t gnames_arr, uint32_t str_off) {
    struct Candidate { const char *label; uint64_t uworld; };
    uint64_t pA = read_val<uint64_t>(ue4_base + 0xF386000ULL);
    uint64_t pB = read_val<uint64_t>(ue4_base + 0xF357168ULL);

    Candidate cands[] = {
        {"*( *(UE4+0xF386000) - 0x20 )", is_valid_ptr(pA) ? read_val<uint64_t>(pA - 0x20ULL) : 0},
        {"*(UE4+0xF386000) - 0x20",      is_valid_ptr(pA) ? (pA - 0x20ULL) : 0},
        {"*(UE4+0xF386000)",             pA},
        {"*( *(UE4+0xF357168) - 0x20 )", is_valid_ptr(pB) ? read_val<uint64_t>(pB - 0x20ULL) : 0},
        {"*(UE4+0xF357168)",             pB}
    };

    for (const auto &c : cands) {
        if (!is_valid_ptr(c.uworld)) continue;
        uint64_t level = read_val<uint64_t>(c.uworld + 0x30ULL);
        if (!is_valid_ptr(level)) continue;

        const uint32_t actor_offs[] = {0xA0, 0x98, 0xA8};
        for (uint32_t aoff : actor_offs) {
            uint64_t actors = read_val<uint64_t>(level + aoff);
            int32_t count = read_val<int32_t>(level + aoff + 8ULL);
            if (is_valid_ptr(actors) && count >= 5 && count <= 15000) {
                printf("GWorld PASS: [%s] UWorld=0x%llX Level=0x%llX Actors(+0x%X)=0x%llX Count=%d\n",
                       c.label,
                       static_cast<unsigned long long>(clean_ptr(c.uworld)),
                       static_cast<unsigned long long>(clean_ptr(level)),
                       aoff,
                       static_cast<unsigned long long>(clean_ptr(actors)),
                       count);

                if (is_valid_ptr(gnames_arr)) {
                    int shown = 0;
                    for (int i = 0; i < count && shown < 8; ++i) {
                        uint64_t act = read_val<uint64_t>(actors + static_cast<uint64_t>(i) * 8ULL);
                        if (!is_valid_ptr(act)) continue;
                        uint32_t fid = read_val<uint32_t>(act + 0x18ULL);
                        char name[64];
                        if (read_fname(gnames_arr, fid, str_off, name, sizeof(name))) {
                            printf("  Actor[%d]: %s\n", i, name);
                            ++shown;
                        }
                    }
                }
                return;
            }
        }
    }
    printf("GWorld FAIL: no valid PersistentLevel/ActorArray found\n");
}

static bool looks_like_matrix(const float m[16]) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(m[i]) || fabsf(m[i]) > 1e7f) return false;
    }
    float col3_len = fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]);
    float col0_len = fabsf(m[0]) + fabsf(m[4]) + fabsf(m[8]);
    return (col3_len > 0.2f && col3_len < 4.0f && col0_len > 0.1f && col0_len < 20.0f);
}

static void probe_vmatrix(uint64_t ue4_base) {
    uint64_t p1 = read_val<uint64_t>(ue4_base + 0xF35CE70ULL);
    uint64_t vbase = is_valid_ptr(p1) ? read_val<uint64_t>(p1 + 0xC0ULL) : 0;
    if (!is_valid_ptr(vbase)) {
        printf("VMatrix FAIL: base pointer invalid (p1=0x%llX)\n",
               static_cast<unsigned long long>(p1));
        return;
    }
    printf("VMatrix Base (UE4+0xF35CE70->+0xC0): 0x%llX\n",
           static_cast<unsigned long long>(clean_ptr(vbase)));

    const uint32_t mat_offs[] = {0x980, 0x9D0, 0x7C0, 0x6D0, 0x9B0, 0x510};
    for (uint32_t moff : mat_offs) {
        float m[16] = {0};
        if (read_mem(vbase + moff, m, sizeof(m)) && looks_like_matrix(m)) {
            printf("VMatrix PASS at +0x%X: m[0..3]=(%.3f, %.3f, %.3f, %.3f) m[12..15]=(%.1f, %.1f, %.1f, %.1f)\n",
                   moff, m[0], m[1], m[2], m[3], m[12], m[13], m[14], m[15]);
            return;
        }
    }
    printf("VMatrix WARN: base resolved, but standard matrix offsets did not match (try inside Training Ground)\n");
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
    printf("BGMI PID=%d libUE4=0x%llX\n", g_pid, static_cast<unsigned long long>(mreq.base));

    uint64_t gnames_arr = 0;
    uint32_t str_off = 0x10;
    probe_gnames(mreq.base, gnames_arr, str_off);
    probe_gworld(mreq.base, gnames_arr, str_off);
    probe_vmatrix(mreq.base);

    close(g_fd);
    return 0;
}
