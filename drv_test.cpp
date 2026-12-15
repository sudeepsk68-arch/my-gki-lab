#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

int main() {
    int fd = open("/dev/kdisp_sync", O_RDWR);
    if (fd < 0) {
        printf("FAIL: open /dev/kdisp_sync failed: %s\n", strerror(errno));
        return 1;
    }

    pid_t my_pid = getpid();
    volatile uint32_t secret = 0x1337CAFE;
    uint32_t out_val = 0;

    kdisp_read_req rreq{};
    rreq.pid = my_pid;
    rreq.size = sizeof(out_val);
    rreq.addr = reinterpret_cast<uint64_t>(&secret);
    rreq.buf = reinterpret_cast<uint64_t>(&out_val);

    if (ioctl(fd, KDISP_IOC_READ_MEM, &rreq) != 0) {
        printf("FAIL: READ_MEM ioctl failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    printf("Memory Read Test: 0x%X (%s)\n",
           out_val, (out_val == 0x1337CAFE) ? "PASS" : "FAIL");

    kdisp_mod_req mreq{};
    mreq.pid = my_pid;
    strncpy(mreq.name, "libc.so", sizeof(mreq.name) - 1);

    if (ioctl(fd, KDISP_IOC_MOD_BASE, &mreq) != 0) {
        printf("FAIL: MOD_BASE ioctl failed: %s\n", strerror(errno));
        close(fd);
        return 1;
    }
    printf("libc.so Base: 0x%llX (PASS)\n",
           static_cast<unsigned long long>(mreq.base));

    uint8_t elf[4] = {0};
    kdisp_read_req ereq{};
    ereq.pid = my_pid;
    ereq.size = sizeof(elf);
    ereq.addr = mreq.base;
    ereq.buf = reinterpret_cast<uint64_t>(elf);

    if (ioctl(fd, KDISP_IOC_READ_MEM, &ereq) == 0 &&
        elf[0] == 0x7F && elf[1] == 'E' && elf[2] == 'L' && elf[3] == 'F') {
        printf("ELF Header Read: 7F 45 4C 46 (PASS)\n");
    } else {
        printf("FAIL: ELF header mismatch\n");
    }

    close(fd);
    return 0;
}
