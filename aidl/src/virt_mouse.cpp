#include "virt_mouse.h"

#include <android-base/logging.h>
#include <android-base/parseint.h>
#include <android-base/properties.h>
#include <libevdev/libevdev-uinput.h>
#include <utils/Log.h>

#include <cmath>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <iostream>
#include <linux/uinput.h>
#include <string>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

using android::base::CachedProperty;
using android::base::ParseUint;

static float parse_float(const char *value, float default_val) {
    if (value == nullptr || *value == '\0') {
        return default_val;
    }
    try {
        float parsed = std::stof(value);
        if (std::isfinite(parsed)) {
            return parsed;
        }
    } catch (const std::exception &) {
    }
    return default_val;
}

static uint32_t parse_poll(const char *value, uint32_t default_val) {
    if (value == nullptr || *value == '\0') {
        return default_val;
    }
    uint32_t parsed = 0;
    if (ParseUint(value, &parsed) && parsed > 0) {
        return parsed;
    }
    return default_val;
}

virt_mouse::virt_mouse()
    : ready(false), axis_x(0.0f), axis_y(0.0f), sense_x_prop(PROP_SENSE_X),
      sense_y_prop(PROP_SENSE_Y),
      sense_x(parse_float(sense_x_prop.Get(), std::stof(DEFAULT_SENSE_X))),
      sense_y(parse_float(sense_y_prop.Get(), std::stof(DEFAULT_SENSE_Y))),
      virt_evdev(nullptr), uidev(nullptr) {
    int ret;

    // Create a virtual evdev on which the uinput will be based
    virt_evdev = libevdev_new();
    if (!virt_evdev) {
        ALOGE("Failed to create virtual evdev");
        exit(1);
    }

    // Setup evdev device
    libevdev_set_name(virt_evdev, "Joycond Virtual Mouse");
    libevdev_enable_property(virt_evdev, INPUT_PROP_POINTER);

    libevdev_enable_event_type(virt_evdev, EV_KEY);
    libevdev_enable_event_code(virt_evdev, EV_KEY, BTN_MOUSE, NULL);
    libevdev_enable_event_code(virt_evdev, EV_KEY, BTN_LEFT, NULL);

    libevdev_enable_event_type(virt_evdev, EV_REL);
    libevdev_enable_event_code(virt_evdev, EV_REL, REL_X, NULL);
    libevdev_enable_event_code(virt_evdev, EV_REL, REL_Y, NULL);

    libevdev_set_id_vendor(virt_evdev, 0x057e);
    libevdev_set_id_product(virt_evdev, 0x2010);

    libevdev_set_id_bustype(virt_evdev, BUS_USB);
    libevdev_set_id_version(virt_evdev, 0x0000);

    ret = libevdev_uinput_create_from_device(
        virt_evdev, LIBEVDEV_UINPUT_OPEN_MANAGED, &uidev);
    if (ret) {
        ALOGE("Failed to create libevdev_uinput; %d", ret);
        exit(1);
    }

    ALOGI("Successfully registered virtual mouse vid: 0x057e pid: 0x2010");

    ready.store(true);

    if (pthread_create(&mouseThread, NULL, __mouseLoop, this)) {
        ALOGE("pthread_create failed!");
        ready.store(false);
        return;
    }

    pthread_setname_np(mouseThread, "joycond_mouse_thread");
}

virt_mouse::~virt_mouse() {
    if (ready.exchange(false)) {
        pthread_join(mouseThread, NULL);
    }

    libevdev_uinput_destroy(uidev);
    libevdev_free(virt_evdev);
}

void virt_mouse::sync_event(struct input_event ev) {
    libevdev_uinput_write_event(uidev, ev.type, ev.code, ev.value);

    return;
}

bool virt_mouse::relay_mouse_event(struct input_event ev) {
    if (ev.type == EV_ABS) {
        bool changed = false;
        switch (ev.code) {
        case ABS_RX: {
            const char *val = sense_x_prop.Get(&changed);
            if (changed) {
                sense_x = parse_float(val, std::stof(DEFAULT_SENSE_X));
            }
            // store sensitivity-weighted X axis
            axis_x.store(ev.value * sense_x);
            return true;
        }
        case ABS_RY: {
            const char *val = sense_y_prop.Get(&changed);
            if (changed) {
                sense_y = parse_float(val, std::stof(DEFAULT_SENSE_Y));
            }
            // store sensitivity-weighted Y axis
            axis_y.store(ev.value * sense_y);
            return true;
        }
        default:
            return false;
        }
    } else if (ev.type == EV_KEY) {
        switch (ev.code) {
        case BTN_TR2:
            // pass right trigger as click
            libevdev_uinput_write_event(uidev, EV_KEY, BTN_MOUSE, ev.value);
            libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
            return true;
        case BTN_TL2:
            // pass left trigger as right click
            libevdev_uinput_write_event(uidev, EV_KEY, BTN_RIGHT, ev.value);
            libevdev_uinput_write_event(uidev, EV_SYN, SYN_REPORT, 0);
            return true;
        default:
            return false;
        }
    }

    return false; // no we did not consume
}

void *virt_mouse::__mouseLoop(void *args) {
    virt_mouse *const self = static_cast<virt_mouse *>(args);
    CachedProperty dead_x_prop(PROP_DEAD_X);
    CachedProperty dead_y_prop(PROP_DEAD_Y);
    CachedProperty poll_prop(PROP_POLL);
    float dead_x = parse_float(dead_x_prop.Get(), std::stof(DEFAULT_DEAD_X));
    float dead_y = parse_float(dead_y_prop.Get(), std::stof(DEFAULT_DEAD_Y));
    uint32_t poll_us = parse_poll(poll_prop.Get(), DEFAULT_POLL);
    float rem_x = 0.0f;
    float rem_y = 0.0f;

    while (self->ready.load()) {
        bool changed = false;
        const char *val = dead_x_prop.Get(&changed);
        if (changed) {
            dead_x = parse_float(val, std::stof(DEFAULT_DEAD_X));
        }
        val = dead_y_prop.Get(&changed);
        if (changed) {
            dead_y = parse_float(val, std::stof(DEFAULT_DEAD_Y));
        }
        val = poll_prop.Get(&changed);
        if (changed) {
            poll_us = parse_poll(val, DEFAULT_POLL);
        }

        float x = self->axis_x.load();
        float y = self->axis_y.load();

        if (std::fabsf(x) <= dead_x) {
            x = 0.0f;
            rem_x = 0.0f;
        }
        if (std::fabsf(y) <= dead_y) {
            y = 0.0f;
            rem_y = 0.0f;
        }

        rem_x += x;
        rem_y += y;

        int rel_x = static_cast<int>(rem_x);
        int rel_y = static_cast<int>(rem_y);

        rem_x -= rel_x;
        rem_y -= rel_y;

        if (rel_x != 0 || rel_y != 0) {
            if (rel_x != 0) {
                libevdev_uinput_write_event(self->uidev, EV_REL, REL_X, rel_x);
            }
            if (rel_y != 0) {
                libevdev_uinput_write_event(self->uidev, EV_REL, REL_Y, rel_y);
            }
            libevdev_uinput_write_event(self->uidev, EV_SYN, SYN_REPORT, 0);
        }

        // sleep for specified poll period
        usleep(poll_us);
    }

    return NULL;
}
