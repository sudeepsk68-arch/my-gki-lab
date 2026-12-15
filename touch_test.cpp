#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>

static void emit_event(int fd, uint16_t type, uint16_t code, int32_t value) {
    struct input_event ev{};
    gettimeofday(&ev.time, nullptr);
    ev.type = type;
    ev.code = code;
    ev.value = value;
    (void)write(fd, &ev, sizeof(ev));
}

static int open_touchscreen(int &max_x, int &max_y) {
    char path[64];
    char name[128];
    for (int i = 0; i < 32; ++i) {
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;

        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0) {
            if (strstr(name, "NVTCapacitiveTouchScreen") != nullptr) {
                struct input_absinfo abs_x{}, abs_y{};
                if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x) == 0 &&
                    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y) == 0 &&
                    abs_x.maximum > 0 && abs_y.maximum > 0) {
                    max_x = abs_x.maximum;
                    max_y = abs_y.maximum;
                    printf("Connected: %s (%s) max=%dx%d\n", name, path, max_x, max_y);
                    return fd;
                }
            }
        }
        close(fd);
    }
    return -1;
}

static void smooth_swipe(int fd, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int steps, int step_us) {
    uint8_t key_bits[(KEY_MAX + 7) / 8] = {0};
    bool btn_already_down = false;
    if (ioctl(fd, EVIOCGKEY(sizeof(key_bits)), key_bits) >= 0) {
        btn_already_down = (key_bits[BTN_TOUCH / 8] & (1 << (BTN_TOUCH % 8))) != 0;
    }

    int32_t slot = btn_already_down ? 9 : 0;
    int32_t track_id = btn_already_down ? 9001 : 5001;

    // Contact down (matches exact NVTCapacitiveTouchScreen event order)
    emit_event(fd, EV_ABS, ABS_MT_SLOT, slot);
    emit_event(fd, EV_ABS, ABS_MT_TRACKING_ID, track_id);
    emit_event(fd, EV_ABS, ABS_MT_POSITION_X, x0);
    emit_event(fd, EV_ABS, ABS_MT_POSITION_Y, y0);
    emit_event(fd, EV_ABS, ABS_MT_TOUCH_MAJOR, 6);
    emit_event(fd, EV_ABS, ABS_MT_PRESSURE, 1);
    if (!btn_already_down) {
        emit_event(fd, EV_KEY, BTN_TOUCH, 1);
    }
    emit_event(fd, EV_SYN, SYN_REPORT, 0);

    // Smoothstep curved drag (~140 Hz)
    for (int i = 1; i <= steps; ++i) {
        usleep(step_us);
        float t = static_cast<float>(i) / static_cast<float>(steps);
        float s = t * t * (3.0f - 2.0f * t);
        int32_t cx = static_cast<int32_t>(lroundf(x0 + (x1 - x0) * s));
        int32_t cy = static_cast<int32_t>(lroundf(y0 + (y1 - y0) * s));

        emit_event(fd, EV_ABS, ABS_MT_SLOT, slot);
        emit_event(fd, EV_ABS, ABS_MT_POSITION_X, cx);
        emit_event(fd, EV_ABS, ABS_MT_POSITION_Y, cy);
        emit_event(fd, EV_ABS, ABS_MT_TOUCH_MAJOR, 6);
        emit_event(fd, EV_ABS, ABS_MT_PRESSURE, 1);
        emit_event(fd, EV_SYN, SYN_REPORT, 0);
    }

    // Contact up
    usleep(step_us);
    emit_event(fd, EV_ABS, ABS_MT_SLOT, slot);
    emit_event(fd, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    emit_event(fd, EV_ABS, ABS_MT_PRESSURE, 0);
    emit_event(fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    if (!btn_already_down) {
        emit_event(fd, EV_KEY, BTN_TOUCH, 0);
    }
    emit_event(fd, EV_SYN, SYN_REPORT, 0);
}

int main(int argc, char **argv) {
    int max_x = 0, max_y = 0;
    int fd = open_touchscreen(max_x, max_y);
    if (fd < 0) {
        printf("FAIL: Could not open NVTCapacitiveTouchScreen\n");
        return 1;
    }

    bool horizontal = (argc > 1 && strcmp(argv[1], "h") == 0);
    int delay_sec = horizontal ? 4 : 2;
    printf("Starting smooth %s swipe in %d seconds (keep hands off screen)...\n",
           horizontal ? "horizontal (landscape)" : "vertical scroll (landscape)",
           delay_sec);
    sleep(delay_sec);

    if (horizontal) {
        smooth_swipe(fd, max_x / 2, static_cast<int32_t>(max_y * 0.65f),
                     max_x / 2, static_cast<int32_t>(max_y * 0.35f), 50, 7000);
    } else {
        smooth_swipe(fd, static_cast<int32_t>(max_x * 0.35f), max_y / 2,
                     static_cast<int32_t>(max_x * 0.65f), max_y / 2, 50, 7000);
    }

    printf("Swipe complete (PASS)\n");
    close(fd);
    return 0;
}
