#pragma once
/* EVIOCGRAB + /dev/uinput passthrough proxy: intercepts only Vol+/Vol-/Mute when active */
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define EVBIT_TEST(arr, bit) (((arr)[(bit) / 8] >> ((bit) % 8)) & 1)

struct EvdevProxy {
    int in_fd = -1;
    int uinput_fd = -1;
    bool grabbed = false;

    static int create_uinput_clone(int src_fd) {
        int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (ufd < 0) return -1;

        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        if (ioctl(src_fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) {
            close(ufd);
            return -1;
        }

        auto copy_bits = [&](int ev_type, int ui_setbit, int max_code) {
            if (!EVBIT_TEST(evbits, ev_type)) return;
            ioctl(ufd, UI_SET_EVBIT, ev_type);
            uint8_t bits[128] = {0};
            int bytes = (max_code + 7) / 8;
            if (bytes > (int)sizeof(bits)) bytes = (int)sizeof(bits);
            if (ioctl(src_fd, EVIOCGBIT(ev_type, bytes), bits) >= 0) {
                for (int c = 0; c <= max_code; c++) {
                    if (EVBIT_TEST(bits, c)) ioctl(ufd, ui_setbit, c);
                }
            }
        };

        copy_bits(EV_KEY, UI_SET_KEYBIT, KEY_MAX);
        copy_bits(EV_REL, UI_SET_RELBIT, REL_MAX);
        copy_bits(EV_MSC, UI_SET_MSCBIT, MSC_MAX);
        copy_bits(EV_LED, UI_SET_LEDBIT, LED_MAX);
        copy_bits(EV_SW,  UI_SET_SWBIT,  SW_MAX);
        if (EVBIT_TEST(evbits, EV_REP)) ioctl(ufd, UI_SET_EVBIT, EV_REP);

        struct uinput_user_dev uidev{};
        char name[80] = "earc-proxy";
        ioctl(src_fd, EVIOCGNAME(sizeof(name)), name);
        snprintf(uidev.name, sizeof(uidev.name), "earc-%s", name);
        struct input_id id{};
        if (ioctl(src_fd, EVIOCGID, &id) == 0) uidev.id = id;

        if (EVBIT_TEST(evbits, EV_ABS)) {
            ioctl(ufd, UI_SET_EVBIT, EV_ABS);
            uint8_t absbits[(ABS_MAX + 7) / 8] = {0};
            if (ioctl(src_fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
                for (int c = 0; c <= ABS_MAX; c++) {
                    if (!EVBIT_TEST(absbits, c)) continue;
                    ioctl(ufd, UI_SET_ABSBIT, c);
                    struct input_absinfo ai{};
                    if (ioctl(src_fd, EVIOCGABS(c), &ai) == 0) {
                        uidev.absmin[c] = ai.minimum;
                        uidev.absmax[c] = ai.maximum;
                        uidev.absfuzz[c] = ai.fuzz;
                        uidev.absflat[c] = ai.flat;
                    }
                }
            }
        }

        if (write(ufd, &uidev, sizeof(uidev)) != (ssize_t)sizeof(uidev) ||
            ioctl(ufd, UI_DEV_CREATE) < 0) {
            close(ufd);
            return -1;
        }
        return ufd;
    }

    bool open_and_grab(const char *path) {
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;

        uint8_t evbits[(EV_MAX + 7) / 8] = {0};
        uint8_t keybits[(KEY_MAX + 7) / 8] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
            !EVBIT_TEST(evbits, EV_KEY) ||
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
            close(fd);
            return false;
        }
        if (!EVBIT_TEST(keybits, KEY_VOLUMEUP) &&
            !EVBIT_TEST(keybits, KEY_VOLUMEDOWN) &&
            !EVBIT_TEST(keybits, KEY_MUTE)) {
            close(fd);
            return false;
        }

        in_fd = fd;
        uinput_fd = create_uinput_clone(fd);
        if (uinput_fd >= 0) {
            if (ioctl(fd, EVIOCGRAB, 1) == 0) {
                grabbed = true;
            } else {
                ioctl(uinput_fd, UI_DEV_DESTROY);
                close(uinput_fd);
                uinput_fd = -1;
            }
        }
        return true;
    }

    void forward_event(const struct input_event &ev) const {
        if (grabbed && uinput_fd >= 0) {
            write(uinput_fd, &ev, sizeof(ev));
        }
    }

    void release() {
        if (grabbed && in_fd >= 0) {
            ioctl(in_fd, EVIOCGRAB, 0);
            grabbed = false;
        }
        if (uinput_fd >= 0) {
            ioctl(uinput_fd, UI_DEV_DESTROY);
            close(uinput_fd);
            uinput_fd = -1;
        }
        if (in_fd >= 0) {
            close(in_fd);
            in_fd = -1;
        }
    }
};
