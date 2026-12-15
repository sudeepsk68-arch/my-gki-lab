#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <elf.h>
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

static bool drv_read(int fd, pid_t pid, uint64_t addr, void *out, uint32_t size) {
    kdisp_read_req req{};
    req.pid = pid;
    req.size = size;
    req.addr = addr;
    req.buf = reinterpret_cast<uint64_t>(out);
    return ioctl(fd, KDISP_IOC_READ_MEM, &req) == 0;
}

int main(int argc, char **argv) {
    const char *pkg = (argc > 1) ? argv[1] : "com.pubg.imobile";
    pid_t pid = find_pid(pkg);
    if (pid <= 0) {
        printf("FAIL: %s is not running (open BGMI to lobby first)\n", pkg);
        return 1;
    }
    printf("Target: %s (PID %d)\n", pkg, pid);

    int fd = open("/dev/kdisp_sync", O_RDWR);
    if (fd < 0) {
        printf("FAIL: open /dev/kdisp_sync failed (%s) - run insmod first\n", strerror(errno));
        return 1;
    }

    kdisp_mod_req mreq{};
    mreq.pid = pid;
    strncpy(mreq.name, "libUE4.so", sizeof(mreq.name) - 1);
    if (ioctl(fd, KDISP_IOC_MOD_BASE, &mreq) != 0) {
        printf("FAIL: libUE4.so base lookup failed (%s)\n", strerror(errno));
        close(fd);
        return 1;
    }
    printf("libUE4.so Base: 0x%llX (PASS)\n", static_cast<unsigned long long>(mreq.base));

    Elf64_Ehdr ehdr{};
    if (!drv_read(fd, pid, mreq.base, &ehdr, sizeof(ehdr))) {
        printf("FAIL: Could not read ELF header at base\n");
        close(fd);
        return 1;
    }

    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0) {
        printf("FAIL: Invalid ELF magic: %02X %02X %02X %02X\n",
               ehdr.e_ident[0], ehdr.e_ident[1], ehdr.e_ident[2], ehdr.e_ident[3]);
        close(fd);
        return 1;
    }

    printf("ELF Header: %s, phnum=%u (PASS)\n",
           (ehdr.e_ident[EI_CLASS] == ELFCLASS64) ? "ELF64 (arm64)" : "ELF32 (arm32)",
           ehdr.e_phnum);

    if (ehdr.e_ident[EI_CLASS] == ELFCLASS64 && ehdr.e_phentsize == sizeof(Elf64_Phdr)) {
        uint16_t count = (ehdr.e_phnum < 64) ? ehdr.e_phnum : 64;
        for (uint16_t i = 0; i < count; ++i) {
            Elf64_Phdr phdr{};
            uint64_t ph_addr = mreq.base + ehdr.e_phoff + static_cast<uint64_t>(i) * ehdr.e_phentsize;
            if (!drv_read(fd, pid, ph_addr, &phdr, sizeof(phdr))) continue;
            if (phdr.p_type == PT_LOAD) {
                printf("  LOAD %c%c%c offset=+0x%llX memsz=0x%llX\n",
                       (phdr.p_flags & PF_R) ? 'R' : '-',
                       (phdr.p_flags & PF_W) ? 'W' : '-',
                       (phdr.p_flags & PF_X) ? 'X' : '-',
                       static_cast<unsigned long long>(phdr.p_vaddr),
                       static_cast<unsigned long long>(phdr.p_memsz));
            }
        }
    }

    close(fd);
    return 0;
}
