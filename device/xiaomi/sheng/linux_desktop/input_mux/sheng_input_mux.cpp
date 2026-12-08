/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * sheng-input-mux: Kernel evdev multiplexer for Xiaomi Pad 6S Pro (sheng)
 * Plan D2: Grabs target HID/stylus/trackpad devices ONLY while Android ('A')
 * controller enables grab, forwards normalized events to kwin_wayland_sheng ('K'),
 * intercepts OS-switch / lock / toolbar hotkeys, and passes F20/Vol/Bright/Media
 * keys cleanly to Android via /dev/uinput Sheng-Hotkey-Passthrough.
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

constexpr const char* kDefaultSockPath = "/run/sheng-hwc/input.sock";
constexpr const char* kDefaultWakeSockPath = "/run/sheng-hwc/wake.sock";
constexpr const char* kFallbackWakeSockPath = "/tmp/sheng_hwc/wake.sock";
constexpr const char* kSockDir = "/run/sheng-hwc";
constexpr const char* kInputDir = "/dev/input";
constexpr const char* kPassthroughName = "Sheng-Hotkey-Passthrough";
constexpr size_t kMaxClientKTxBytes = 262144;

constexpr uint32_t kShwcInputMagic = 0x53494E50u; // 'SINP'

enum ShwcInputType : uint16_t {
    SHWC_INPUT_KEY = 1,
    SHWC_INPUT_REL_MOTION = 2,
    SHWC_INPUT_POINTER_BTN = 3,
    SHWC_INPUT_SCROLL = 4,
    SHWC_INPUT_TABLET_TOOL = 5,
    SHWC_INPUT_ABS_MOTION = 6,
};

constexpr uint16_t kTabletFlagInProximity = 0x0001u;
constexpr uint16_t kTabletFlagTipDown = 0x0002u;
constexpr uint16_t kTabletFlagBtn1 = 0x0004u;
constexpr uint16_t kTabletFlagBtn2 = 0x0008u;

constexpr uint32_t kScrollAxisVertical = 0;
constexpr uint32_t kScrollAxisHorizontal = 1;
constexpr uint16_t kScrollSourceWheel = 0;
constexpr uint16_t kScrollSourceFinger = 1;

enum HotkeyId : uint32_t {
    HOTKEY_OS_SWITCH_TO_ANDROID = 1,
    HOTKEY_TOGGLE_KEY_LOCK = 2,
    HOTKEY_TOGGLE_TOOLBAR = 3,
};

struct ShwcInputPacket {
    uint32_t magic;
    uint16_t type;
    uint16_t flags;
    uint32_t code;
    int32_t value;
    float x;
    float y;
    float pressure;
    float tilt_x;
    float tilt_y;
    uint64_t time_usec;
};
static_assert(sizeof(ShwcInputPacket) == 48, "ShwcInputPacket must be 48 bytes");

struct MuxControlMsg {
    uint8_t grab_enable;
    uint8_t reserved[3];
};
static_assert(sizeof(MuxControlMsg) == 4, "MuxControlMsg must be 4 bytes");

struct MuxHotkeyEvent {
    uint32_t hotkey_id;
};
static_assert(sizeof(MuxHotkeyEvent) == 4, "MuxHotkeyEvent must be 4 bytes");

enum DeviceRole {
    ROLE_NONE = 0,
    ROLE_KEYBOARD,
    ROLE_MOUSE,
    ROLE_TOUCHPAD,
    ROLE_CONSUMER,
    ROLE_STYLUS,
    ROLE_GENERIC_HID,
    ROLE_VOLUME_KEYS,
};

#ifndef BITS_PER_LONG
#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#endif
#define NLONGS(x) (((x) + BITS_PER_LONG - 1) / BITS_PER_LONG)

inline bool test_bit(const unsigned long* bits, unsigned int bit) {
    return (bits[bit / BITS_PER_LONG] & (1UL << (bit % BITS_PER_LONG))) != 0;
}

inline uint64_t monotonic_usec() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec / 1000L);
}

inline uint64_t monotonic_msec() {
    return monotonic_usec() / 1000ULL;
}

inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Strict NEVER-GRAB filter checked by EVIOCGNAME and EVIOCGID before anything else.
// NOTE: pmic_pwrkey* (KEY_POWER / bark) is ALWAYS never-grabbed. gpio-keys and pmic_resin
// are ONLY eligible for ROLE_VOLUME_KEYS if capability verification proves they expose
// EXCLUSIVELY volume keys (zero KEY_POWER, zero EV_SW/EV_REL/EV_ABS).
bool is_never_grab_device(const char* name, uint16_t bustype, uint16_t vendor, uint16_t product) {
    (void)bustype;
    if (!name || name[0] == '\0') {
        return true;
    }
    if (strncmp(name, "pmic_pwrkey", 11) == 0) return true;
    if (strcmp(name, "xiaomi-hall") == 0) return true;
    if (strcmp(name, "NVTCapacitiveTouchScreen") == 0) return true;
    if (strcmp(name, "xiaomi keyboard WakeUp") == 0) return true;
    if (strncmp(name, "kalama-mtp-snd-card", 19) == 0) return true;
    if (strcmp(name, "uinput-fpc") == 0) return true;
    if (strcmp(name, kPassthroughName) == 0) return true;

    // Additional ID guards for known internal non-HID devices
    if (vendor == 0x0827 && product == 0x0094) return true; // xiaomi keyboard WakeUp
    if (vendor == 0x0666 && product == 0x0888) return true; // uinput-fpc
    return false;
}

bool is_strict_volume_only_buttons(
    const char* name,
    const unsigned long* ev_bits,
    const unsigned long* key_bits) {
    if (!name || (strcmp(name, "gpio-keys") != 0 && strcmp(name, "pmic_resin") != 0)) {
        return false;
    }
    if (!test_bit(ev_bits, EV_KEY) || test_bit(ev_bits, EV_REL) ||
        test_bit(ev_bits, EV_ABS) || test_bit(ev_bits, EV_SW)) {
        return false;
    }
    bool has_vol_key = false;
    for (unsigned int k = 0; k < KEY_CNT; ++k) {
        if (!test_bit(key_bits, k)) continue;
        if (k == KEY_VOLUMEUP || k == KEY_VOLUMEDOWN) {
            has_vol_key = true;
        } else if (k == KEY_MUTE) {
            continue;
        } else {
            // Any non-volume key (e.g. KEY_POWER, KEY_HOME) strictly disqualifies grabbing!
            return false;
        }
    }
    return has_vol_key;
}

DeviceRole classify_device_caps(
    const char* name,
    const struct input_id& id,
    const unsigned long* ev_bits,
    const unsigned long* key_bits,
    const unsigned long* rel_bits,
    const unsigned long* abs_bits,
    const unsigned long* prop_bits,
    bool* out_is_xiaomi_kbd,
    bool* out_is_apple_hid = nullptr,
    bool* out_remap_back_to_esc = nullptr) {
    *out_is_xiaomi_kbd = false;
    if (out_is_apple_hid) *out_is_apple_hid = false;
    if (out_remap_back_to_esc) *out_remap_back_to_esc = false;

    if (is_never_grab_device(name, id.bustype, id.vendor, id.product)) {
        return ROLE_NONE;
    }

    if (strcmp(name, "gpio-keys") == 0 || strcmp(name, "pmic_resin") == 0) {
        return is_strict_volume_only_buttons(name, ev_bits, key_bits) ? ROLE_VOLUME_KEYS : ROLE_NONE;
    }

    if (strcmp(name, "NVTCapacitivePen") == 0) {
        return ROLE_STYLUS;
    }
    if ((id.vendor == 0x15d9 && id.product == 0x00a3) || strcmp(name, "Xiaomi Keyboard") == 0) {
        *out_is_xiaomi_kbd = true;
        if (out_remap_back_to_esc) *out_remap_back_to_esc = true;
        return ROLE_KEYBOARD;
    }
    if ((id.vendor == 0x15d9 && id.product == 0x00a2) || strcmp(name, "Xiaomi Mouse") == 0) {
        return ROLE_MOUSE;
    }
    if ((id.vendor == 0x15d9 && id.product == 0x00a1) || strcmp(name, "Xiaomi Touch") == 0) {
        return ROLE_TOUCHPAD;
    }
    if ((id.vendor == 0x15d9 && id.product == 0x00a4) || strcmp(name, "Xiaomi Consumer") == 0) {
        if (out_remap_back_to_esc) *out_remap_back_to_esc = true;
        return ROLE_CONSUMER;
    }

    const bool is_verify = (strncmp(name, "VerifyHID", 9) == 0);
    const bool is_ext_bus = (id.bustype == BUS_USB || id.bustype == BUS_BLUETOOTH);
    if (!is_verify && !is_ext_bus) {
        return ROLE_NONE;
    }

    const bool has_ev_key = test_bit(ev_bits, EV_KEY);
    const bool has_ev_rel = test_bit(ev_bits, EV_REL);
    const bool has_ev_abs = test_bit(ev_bits, EV_ABS);
    const bool prop_direct = test_bit(prop_bits, INPUT_PROP_DIRECT);
    const bool prop_pointer = test_bit(prop_bits, INPUT_PROP_POINTER);

    const bool has_pen_tool =
        has_ev_key && (test_bit(key_bits, BTN_DIGI) || test_bit(key_bits, BTN_TOOL_PEN));
    if (prop_direct && !has_pen_tool) {
        // Never grab external direct touchscreens.
        return ROLE_NONE;
    }

    if (has_ev_abs &&
        ((test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y)) ||
         (test_bit(abs_bits, ABS_X) && test_bit(abs_bits, ABS_Y)))) {
        if (has_pen_tool) {
            return ROLE_STYLUS;
        }
        if (prop_pointer || (has_ev_key && test_bit(key_bits, BTN_TOOL_FINGER))) {
            return ROLE_TOUCHPAD;
        }
    }

    if (has_ev_rel || has_ev_key) {
        const bool has_alpha_kbd_keys = has_ev_key &&
            (test_bit(key_bits, KEY_A) || test_bit(key_bits, KEY_ENTER) ||
             test_bit(key_bits, KEY_ESC) || test_bit(key_bits, KEY_SPACE) ||
             test_bit(key_bits, KEY_LEFTCTRL));
        if (id.vendor == 0x05ac && out_is_apple_hid) {
            *out_is_apple_hid = true;
        }
        if (has_alpha_kbd_keys && out_remap_back_to_esc) {
            *out_remap_back_to_esc = true;
        }
        if (is_verify) {
            return ROLE_GENERIC_HID;
        }
        bool has_rel_pointer = has_ev_rel &&
            (test_bit(rel_bits, REL_X) || test_bit(rel_bits, REL_Y) ||
             test_bit(rel_bits, REL_WHEEL) || test_bit(rel_bits, REL_HWHEEL));
        bool has_mouse_btn = has_ev_key &&
            (test_bit(key_bits, BTN_LEFT) || test_bit(key_bits, BTN_RIGHT) ||
             test_bit(key_bits, BTN_MIDDLE));
        bool has_kbd_keys = has_alpha_kbd_keys || (has_ev_key && test_bit(key_bits, KEY_VOLUMEUP));
        if (has_rel_pointer || has_mouse_btn || has_kbd_keys) {
            return ROLE_GENERIC_HID;
        }
    }

    return ROLE_NONE;
}

constexpr int kMaxSlots = 10;

struct TouchSlot {
    bool active = false;
    int32_t tracking_id = -1;
    int32_t x = 0;
    int32_t y = 0;
    int32_t prev_x = 0;
    int32_t prev_y = 0;
    bool has_prev = false;
    int32_t anchor_x = 0;
    int32_t anchor_y = 0;
};

struct TouchpadState {
    int32_t x_min = 0;
    int32_t x_max = 3047;
    int32_t y_min = 0;
    int32_t y_max = 2031;
    bool has_mt = false;
    int cur_slot = 0;
    TouchSlot slots[kMaxSlots];

    // Tap & gesture state
    int prev_active_count = 0;
    bool tap_candidate = false;
    int tap_max_fingers = 0;
    uint64_t tap_start_usec = 0;
    bool two_finger_scroll = false;
    bool physical_btn_down = false;
    uint32_t physical_btn_code = BTN_LEFT;
    uint64_t last_motion_usec = 0;
    float smoothed_speed = 0.0f;
    float scroll_accum_v = 0.0f;
    float scroll_accum_h = 0.0f;

    // Single-touch fallback if a touchpad lacks ABS_MT_SLOT
    bool st_touch_down = false;
    int32_t st_x = 0;
    int32_t st_y = 0;
    bool dirty = false;
};

struct StylusState {
    int32_t x_min = 0;
    int32_t x_max = 20319;
    int32_t y_min = 0;
    int32_t y_max = 30479;
    int32_t p_min = 0;
    int32_t p_max = 8191;
    bool transpose_portrait_to_landscape = false;

    int32_t raw_x = 0;
    int32_t raw_y = 0;
    int32_t raw_pressure = 0;
    int32_t raw_tilt_x = 0;
    int32_t raw_tilt_y = 0;
    bool tool_pen = false;
    bool tip_down = false;
    bool btn1_down = false;
    bool btn2_down = false;
    bool last_in_proximity = false;
    bool dirty = false;
};

struct RelAccumulator {
    int32_t dx = 0;
    int32_t dy = 0;
    int32_t wheel_v = 0;
    int32_t wheel_hi_v = 0;
    int32_t wheel_h = 0;
    int32_t wheel_hi_h = 0;
    bool has_hi_v = false;
    bool has_hi_h = false;
};

struct InputDev {
    int fd = -1;
    std::string path;
    std::string name;
    struct input_id id {};
    DeviceRole role = ROLE_NONE;
    bool is_xiaomi_kbd = false;
    bool is_apple_hid = false;
    bool remap_back_to_esc = false;
    bool has_mono_clock = false;
    bool grabbed = false;
    bool pending_grab = false;
    uint64_t pending_grab_deadline_ms = 0;
    uint64_t grab_mono_usec = 0;
    bool pending_grab_wait_keys[KEY_CNT] {};
    int pending_grab_wait_count = 0;

    bool phys_key_down[KEY_CNT] {};
    bool sent_raw_down[KEY_CNT] {};
    uint16_t translated_key_down[KEY_CNT] {};
    uint16_t sent_key_refs[KEY_CNT] {};
    bool swallowed_key_down[KEY_CNT] {};
    bool passthrough_key_down[KEY_CNT] {};
    bool btn_down[KEY_CNT] {};

    RelAccumulator rel {};
    TouchpadState tp {};
    StylusState stylus {};
};

enum FdKind {
    FD_LISTEN = 1,
    FD_INOTIFY = 2,
    FD_SIGNAL_EFD = 3,
    FD_CLIENT_UNAUTH = 4,
    FD_CLIENT_A = 5,
    FD_CLIENT_K = 6,
    FD_EVDEV = 7,
    FD_SYSCTRL = 8,
};

struct ScopedSyntheticRelease {
    bool& flag;
    bool prev;
    explicit ScopedSyntheticRelease(bool& f) : flag(f), prev(f) {
        flag = true;
    }
    ~ScopedSyntheticRelease() {
        flag = prev;
    }
};

struct EpollTag {
    FdKind kind;
    int fd;
    bool alive;
};

static volatile sig_atomic_t g_stop = 0;
static int g_signal_efd = -1;

void signal_handler(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_signal_efd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_signal_efd, &one, sizeof(one));
        (void)r;
    }
}

bool is_passthrough_key(DeviceRole role, uint32_t code) {
    switch (code) {
        case KEY_F20:
        case KEY_MICMUTE:
        case KEY_KBDILLUMTOGGLE:
        case KEY_KBDILLUMDOWN:
        case KEY_KBDILLUMUP:
            return true;
        case KEY_NEXTSONG:
        case KEY_PLAYPAUSE:
        case KEY_PREVIOUSSONG:
        case KEY_STOPCD:
        case KEY_RECORD:
        case KEY_REWIND:
        case KEY_PLAY:
        case KEY_PAUSE:
        case KEY_PLAYCD:
        case KEY_PAUSECD:
        case KEY_FASTFORWARD:
        case KEY_STOP:
        case KEY_MEDIA:
            return role == ROLE_CONSUMER || role == ROLE_GENERIC_HID;
        default:
            return false;
    }
}

bool is_pointer_button(uint32_t code) {
    return code >= BTN_MOUSE && code <= BTN_TASK;
}

bool is_modifier_key(uint32_t code) {
    switch (code) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:
        case KEY_LEFTALT:
        case KEY_RIGHTALT:
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT:
            return true;
        default:
            return false;
    }
}

void write_sysfs_param_if_needed(const char* path, char expected_char) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char cur[16] {};
    ssize_t n = read(fd, cur, sizeof(cur) - 1);
    close(fd);
    if (n > 0 && cur[0] == expected_char) {
        return;
    }
    int wfd = open(path, O_WRONLY | O_CLOEXEC);
    if (wfd < 0) return;
    char val[2] = {expected_char, '\n'};
    ssize_t r = write(wfd, val, sizeof(val));
    (void)r;
    close(wfd);
}

// Many wireless mechanical keyboards (e.g. T88-2.4G) spoof Apple USB VID:PID 05ac:024f,
// causing kernel hid_apple to default to fnmode=1 (F1..F12 emit media keys) & iso_layout=1.
// Setting fnmode=2 makes F1..F12 emit real F-keys by default (Fn+F1..F12 emit media keys)
// and iso_layout=0 prevents grave/tilde swapping.
void tune_hid_apple_params() {
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/fnmode", '2');
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/iso_layout", '0');
}

// T88 wireless/BT keyboards (e.g. T88-2.4G, 05ac:024f) emit Consumer 0x0c/0x0183 (KEY_CONFIG)
// and 0x0c/0x0192 (KEY_CALC) on Fn+F1/Fn+F2 without asserting Apple Fn byte (0x00ff0003).
// Remap those two scancodes via EVIOCSKEYCODE_V2 to KEY_BRIGHTNESSDOWN / KEY_BRIGHTNESSUP
// so F1..F12 stay standard F-keys under fnmode=2 and Fn+F1/Fn+F2 adjust brightness cleanly.
void remap_t88_consumer_brightness_keys(const std::string& path, int fd, const char* name) {
    if (!name || strncmp(name, "T88", 3) != 0) {
        return;
    }
    struct RemapRule {
        uint32_t scancode;
        uint32_t expected_old;
        uint32_t target_new;
    };
    static const RemapRule kRemaps[2] = {
        { 0x000c0183U, KEY_CONFIG, KEY_BRIGHTNESSDOWN },
        { 0x000c0192U, KEY_CALC,   KEY_BRIGHTNESSUP   },
    };
    bool need[2] = { false, false };
    bool any_needed = false;
    for (int i = 0; i < 2; ++i) {
        struct input_keymap_entry ke {};
        ke.len = sizeof(uint32_t);
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(fd, EVIOCGKEYCODE_V2, &ke) == 0 && ke.keycode == kRemaps[i].expected_old) {
            need[i] = true;
            any_needed = true;
        }
    }
    if (!any_needed) {
        return;
    }
    int ioctl_fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool close_tmp = (ioctl_fd >= 0);
    if (ioctl_fd < 0) {
        ioctl_fd = fd;
    }
    int applied = 0;
    for (int i = 0; i < 2; ++i) {
        if (!need[i]) continue;
        struct input_keymap_entry ke {};
        ke.len = sizeof(uint32_t);
        ke.keycode = kRemaps[i].target_new;
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(ioctl_fd, EVIOCSKEYCODE_V2, &ke) == 0) {
            ++applied;
        }
    }
    if (close_tmp) {
        close(ioctl_fd);
    }
    if (applied > 0) {
        fprintf(stderr,
                "sheng-input-mux: remapped T88 consumer Fn+F1/F2 (0x0c0183->%d, 0x0c0192->%d, applied=%d) on %s (%s)\n",
                KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, applied, path.c_str(), name);
    }
}

// Translates Xiaomi Pad 6S Pro Touchpad Keyboard top-row consumer/action keys
// (and compatible USB/BT consumer/HID action keys, or Apple HID fnmode=1 keys)
// to standard KEY_F1..KEY_F12 when a modifier is held or software Fn-lock is enabled.
// Returns 0 if unmapped.
uint32_t translate_action_key_to_f_row(
    DeviceRole role,
    bool is_xiaomi_kbd,
    uint32_t code,
    bool is_apple_hid = false) {
    if (is_apple_hid) {
        // Exact hid_apple fnmode=1 F1..F12 media table (fallback if kernel fnmode=1)
        switch (code) {
            case KEY_BRIGHTNESSDOWN: return KEY_F1;
            case KEY_BRIGHTNESSUP:   return KEY_F2;
            case KEY_SCALE:          return KEY_F3;
            case KEY_DASHBOARD:      return KEY_F4;
            case KEY_KBDILLUMDOWN:   return KEY_F5;
            case KEY_KBDILLUMUP:     return KEY_F6;
            case KEY_PREVIOUSSONG:   return KEY_F7;
            case KEY_PLAYPAUSE:      return KEY_F8;
            case KEY_NEXTSONG:       return KEY_F9;
            case KEY_MUTE:           return KEY_F10;
            case KEY_VOLUMEDOWN:     return KEY_F11;
            case KEY_VOLUMEUP:       return KEY_F12;
            default:                 return 0;
        }
    }
    switch (code) {
        // F1: Brightness Down / Homepage consumer alias
        case KEY_BRIGHTNESSDOWN:
        case KEY_BRIGHTNESS_MIN:
        case KEY_KBDILLUMDOWN:
        case KEY_HOMEPAGE:
            return KEY_F1;
        // F2: Brightness Up
        case KEY_BRIGHTNESSUP:
        case KEY_BRIGHTNESS_MAX:
        case KEY_KBDILLUMUP:
            return KEY_F2;
        // F3: Mic Mute (F20 on Xiaomi Keyboard 00a3) / Backlight Toggle / Search
        case KEY_MICMUTE:
        case KEY_F20:
        case KEY_KBDILLUMTOGGLE:
        case KEY_SEARCH:
            return KEY_F3;
        // F4: Screenshot / Print / Scale (Overview) / AppSelect / Camera / F19
        case KEY_PRINT:
        case KEY_SCALE:
        case KEY_APPSELECT:
        case KEY_CAMERA:
        case KEY_F19:
            return KEY_F4;
        case KEY_SYSRQ:
            if (is_xiaomi_kbd || role == ROLE_CONSUMER) {
                return KEY_F4;
            }
            return 0;
        // F5: Do Not Disturb / Sleep (F23 on 00a3) / Refresh / AI-Dictate (F22/F24)
        case KEY_DO_NOT_DISTURB:
        case KEY_F23:
        case KEY_SLEEP:
        case KEY_REFRESH:
        case KEY_DICTATE:
        case KEY_VOICECOMMAND:
        case KEY_ASSISTANT:
        case KEY_F22:
        case KEY_F24:
            return KEY_F5;
        // F6: Previous Track / Rewind
        case KEY_PREVIOUSSONG:
        case KEY_PREVIOUS:
        case KEY_REWIND:
            return KEY_F6;
        // F7: Play / Pause / Stop / Media
        case KEY_PLAYPAUSE:
        case KEY_PLAY:
        case KEY_PLAYCD:
        case KEY_PAUSECD:
        case KEY_STOPCD:
        case KEY_STOP:
        case KEY_MEDIA:
            return KEY_F7;
        case KEY_PAUSE:
            if (is_xiaomi_kbd || role == ROLE_CONSUMER) {
                return KEY_F7;
            }
            return 0;
        // F8: Next Track / Fast-Forward
        case KEY_NEXTSONG:
        case KEY_NEXT:
        case KEY_FASTFORWARD:
            return KEY_F8;
        // F9: Audio Mute (Xiaomi Pad 6S Pro Keyboard F9)
        case KEY_MUTE:
            return KEY_F9;
        // F10: Volume Down
        case KEY_VOLUMEDOWN:
            return KEY_F10;
        // F11: Volume Up
        case KEY_VOLUMEUP:
            return KEY_F11;
        // F12: Lock Screen (COFFEE/SCREENSAVER/F21 on 00a3) / Calculator
        case KEY_COFFEE:
        case KEY_SCREENSAVER:
        case KEY_F21:
        case KEY_CALC:
            return KEY_F12;
        default:
            return 0;
    }
}

int run_filter_self_test();

class InputMux {
public:
    InputMux(const std::string& sock_path,
             const std::string& sysctrl_sock_path,
             const std::string& wake_sock_path,
             bool wake_sock_explicit,
             bool enable_uinput,
             bool fn_lock_enabled = false)
        : sock_path_(sock_path),
          sysctrl_sock_path_(sysctrl_sock_path),
          wake_sock_path_(wake_sock_path),
          wake_sock_explicit_(wake_sock_explicit),
          enable_uinput_(enable_uinput),
          fn_lock_enabled_(fn_lock_enabled) {}

    ~InputMux() {
        cleanup();
    }

    bool init() {
        signal_efd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (signal_efd_ < 0) {
            perror("eventfd");
            return false;
        }
        g_signal_efd = signal_efd_;

        epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
        if (epoll_fd_ < 0) {
            perror("epoll_create1");
            return false;
        }

        if (!add_epoll(signal_efd_, EPOLLIN, FD_SIGNAL_EFD)) {
            return false;
        }

        if (enable_uinput_ && !setup_uinput()) {
            fprintf(stderr, "sheng-input-mux: warning: failed to open /dev/uinput (%s)\n",
                    strerror(errno));
        }

        if (!setup_socket()) {
            return false;
        }

        if (!setup_inotify()) {
            return false;
        }

        scan_input_devices();
        return true;
    }

    void run() {
        struct epoll_event events[64];
        while (!g_stop) {
            int timeout_ms = has_pending_grab() ? 15 : -1;
            int n = epoll_wait(epoll_fd_, events, 64, timeout_ms);
            if (n < 0) {
                if (errno == EINTR) continue;
                perror("epoll_wait");
                break;
            }
            for (int i = 0; i < n; ++i) {
                auto* tag = static_cast<EpollTag*>(events[i].data.ptr);
                if (!tag || !tag->alive) continue;
                uint32_t ev = events[i].events;
                switch (tag->kind) {
                    case FD_SIGNAL_EFD: {
                        uint64_t v = 0;
                        ssize_t r = read(signal_efd_, &v, sizeof(v));
                        (void)r;
                        break;
                    }
                    case FD_LISTEN:
                        accept_clients();
                        break;
                    case FD_INOTIFY:
                        handle_inotify();
                        break;
                    case FD_CLIENT_UNAUTH:
                        handle_unauth_client(tag->fd, ev);
                        break;
                    case FD_CLIENT_A:
                        handle_client_a(ev);
                        break;
                    case FD_CLIENT_K:
                        handle_client_k(ev);
                        break;
                    case FD_EVDEV:
                        handle_evdev(tag->fd, ev);
                        break;
                    case FD_SYSCTRL:
                        handle_sysctrl(ev);
                        break;
                }
            }
            process_pending_grabs();
            reap_retired_tags();
        }
        ungrab_all_devices(true);
    }

    void cleanup() {
        ungrab_all_devices(true);
        for (auto* dev : devices_) {
            remove_epoll(dev->fd);
            close(dev->fd);
            delete dev;
        }
        devices_.clear();

        for (auto& uc : unauth_clients_) {
            remove_epoll(uc.fd);
            close(uc.fd);
        }
        unauth_clients_.clear();

        if (client_a_fd_ >= 0) {
            remove_epoll(client_a_fd_);
            close(client_a_fd_);
            client_a_fd_ = -1;
        }
        disconnect_client_k();
        disconnect_sysctrl();
        if (wake_fd_ >= 0) {
            close(wake_fd_);
            wake_fd_ = -1;
        }
        if (listen_fd_ >= 0) {
            remove_epoll(listen_fd_);
            close(listen_fd_);
            listen_fd_ = -1;
            unlink(sock_path_.c_str());
        }
        if (inotify_fd_ >= 0) {
            remove_epoll(inotify_fd_);
            close(inotify_fd_);
            inotify_fd_ = -1;
        }
        if (uinput_fd_ >= 0) {
            ioctl(uinput_fd_, UI_DEV_DESTROY);
            close(uinput_fd_);
            uinput_fd_ = -1;
        }
        if (epoll_fd_ >= 0) {
            close(epoll_fd_);
            epoll_fd_ = -1;
        }
        if (signal_efd_ >= 0) {
            if (g_signal_efd == signal_efd_) g_signal_efd = -1;
            close(signal_efd_);
            signal_efd_ = -1;
        }
        for (auto* t : tags_) {
            delete t;
        }
        tags_.clear();
        reap_retired_tags();
    }

private:
    struct UnauthClient {
        int fd;
    };

    std::string sock_path_;
    std::string sysctrl_sock_path_;
    std::string wake_sock_path_;
    bool wake_sock_explicit_ = false;
    bool enable_uinput_;
    bool fn_lock_enabled_ = false;
    int epoll_fd_ = -1;
    int signal_efd_ = -1;
    int listen_fd_ = -1;
    int inotify_fd_ = -1;
    int inotify_wd_ = -1;
    int uinput_fd_ = -1;
    int wake_fd_ = -1;

    int client_a_fd_ = -1;
    int client_k_fd_ = -1;
    int sysctrl_fd_ = -1;
    uint64_t last_user_activity_ms_ = 0;
    uint64_t last_sysctrl_connect_try_ms_ = 0;
    uint64_t last_wake_usec_ = 0;
    uint64_t last_wake_err_ms_ = 0;
    bool in_synthetic_release_ = false;
    uint8_t ctrl_buf_[4] {};
    size_t ctrl_buf_len_ = 0;
    bool grab_enable_ = false;
    std::vector<uint8_t> k_tx_buf_;
    size_t k_tx_off_ = 0;
    void (*uinput_test_hook_)(uint32_t code, int32_t value, void* ctx) = nullptr;
    void* uinput_test_ctx_ = nullptr;

    friend int run_filter_self_test();

    std::vector<UnauthClient> unauth_clients_;
    std::vector<InputDev*> devices_;
    std::vector<EpollTag*> tags_;
    std::vector<EpollTag*> retired_tags_;

    void reap_retired_tags() {
        for (auto* t : retired_tags_) {
            delete t;
        }
        retired_tags_.clear();
    }

    bool add_epoll(int fd, uint32_t events, FdKind kind) {
        auto* tag = new EpollTag{kind, fd, true};
        struct epoll_event ev {};
        ev.events = events;
        ev.data.ptr = tag;
        if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
            delete tag;
            return false;
        }
        tags_.push_back(tag);
        return true;
    }

    bool update_epoll_kind(int fd, uint32_t events, FdKind new_kind) {
        EpollTag* tag = nullptr;
        for (auto* t : tags_) {
            if (t->alive && t->fd == fd) {
                tag = t;
                break;
            }
        }
        if (!tag) return false;
        tag->kind = new_kind;
        struct epoll_event ev {};
        ev.events = events;
        ev.data.ptr = tag;
        return epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
    }

    void remove_epoll(int fd) {
        if (fd < 0 || epoll_fd_ < 0) return;
        epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
        for (auto it = tags_.begin(); it != tags_.end(); ++it) {
            if ((*it)->fd == fd) {
                (*it)->alive = false;
                (*it)->fd = -1;
                retired_tags_.push_back(*it);
                tags_.erase(it);
                break;
            }
        }
    }

    bool setup_uinput() {
        int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        ioctl(fd, UI_SET_EVBIT, EV_KEY);
        ioctl(fd, UI_SET_EVBIT, EV_SYN);

        static constexpr int kPassKeys[] = {
            KEY_LEFTMETA, KEY_P,
            KEY_F20, KEY_MICMUTE, KEY_KBDILLUMTOGGLE,
            KEY_KBDILLUMDOWN, KEY_KBDILLUMUP, KEY_NEXTSONG, KEY_PLAYPAUSE,
            KEY_PREVIOUSSONG, KEY_STOPCD, KEY_RECORD, KEY_REWIND, KEY_PLAY,
            KEY_PAUSE, KEY_PLAYCD, KEY_PAUSECD, KEY_FASTFORWARD, KEY_STOP,
            KEY_MEDIA,
        };
        for (int k : kPassKeys) {
            ioctl(fd, UI_SET_KEYBIT, k);
        }

        struct uinput_setup usetup {};
        snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "%s", kPassthroughName);
        usetup.id.bustype = BUS_VIRTUAL;
        usetup.id.vendor = 0x0000;
        usetup.id.product = 0x0000;
        usetup.id.version = 1;

        if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
            close(fd);
            return false;
        }
        uinput_fd_ = fd;
        return true;
    }

    void emit_uinput_key(uint32_t code, int32_t value) {
        if (uinput_test_hook_) {
            uinput_test_hook_(code, value, uinput_test_ctx_);
        }
        if (uinput_fd_ < 0) return;
        struct input_event evs[2] {};
        evs[0].type = EV_KEY;
        evs[0].code = static_cast<uint16_t>(code);
        evs[0].value = value;
        evs[1].type = EV_SYN;
        evs[1].code = SYN_REPORT;
        evs[1].value = 0;
        ssize_t r = write(uinput_fd_, evs, sizeof(evs));
        (void)r;
    }

    bool setup_socket() {
        size_t slash = sock_path_.find_last_of('/');
        if (slash != std::string::npos) {
            std::string dir = sock_path_.substr(0, slash);
            if (!dir.empty()) {
                mkdir(dir.c_str(), 0777);
                chmod(dir.c_str(), 0777);
            }
        } else {
            mkdir(kSockDir, 0777);
            chmod(kSockDir, 0777);
        }
        unlink(sock_path_.c_str());

        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            perror("socket");
            return false;
        }
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        if (sock_path_.size() >= sizeof(addr.sun_path)) {
            fprintf(stderr, "socket path too long: %s\n", sock_path_.c_str());
            close(fd);
            return false;
        }
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path_.c_str());
        if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            perror("bind");
            close(fd);
            return false;
        }
        if (listen(fd, 16) < 0) {
            perror("listen");
            close(fd);
            return false;
        }
        chmod(sock_path_.c_str(), 0666);

        listen_fd_ = fd;
        return add_epoll(listen_fd_, EPOLLIN, FD_LISTEN);
    }

    bool setup_inotify() {
        int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (fd < 0) {
            perror("inotify_init1");
            return false;
        }
        int wd = inotify_add_watch(fd, kInputDir, IN_CREATE | IN_ATTRIB | IN_DELETE);
        if (wd < 0) {
            perror("inotify_add_watch");
            close(fd);
            return false;
        }
        inotify_fd_ = fd;
        inotify_wd_ = wd;
        return add_epoll(inotify_fd_, EPOLLIN, FD_INOTIFY);
    }

    void scan_input_devices() {
        DIR* dir = opendir(kInputDir);
        if (!dir) return;
        struct dirent* ent;
        while ((ent = readdir(dir)) != nullptr) {
            if (strncmp(ent->d_name, "event", 5) == 0) {
                std::string path = std::string(kInputDir) + "/" + ent->d_name;
                try_add_evdev(path);
            }
        }
        closedir(dir);
    }

    void handle_inotify() {
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            ssize_t len = read(inotify_fd_, buf, sizeof(buf));
            if (len < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                break;
            }
            if (len == 0) break;
            ssize_t off = 0;
            while (off < len) {
                const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + off);
                if (ev->len > 0 && strncmp(ev->name, "event", 5) == 0) {
                    std::string path = std::string(kInputDir) + "/" + ev->name;
                    if (ev->mask & IN_DELETE) {
                        remove_evdev_by_path(path);
                    } else if (ev->mask & (IN_CREATE | IN_ATTRIB)) {
                        try_add_evdev(path);
                    }
                }
                off += static_cast<ssize_t>(sizeof(struct inotify_event)) + ev->len;
            }
        }
    }

    void try_add_evdev(const std::string& path) {
        for (const auto* dev : devices_) {
            if (dev->path == path) return;
        }

        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return;

        char name[256] {};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            close(fd);
            return;
        }

        struct input_id id {};
        if (ioctl(fd, EVIOCGID, &id) < 0) {
            close(fd);
            return;
        }

        unsigned long ev_bits[NLONGS(EV_CNT)] {};
        unsigned long key_bits[NLONGS(KEY_CNT)] {};
        unsigned long rel_bits[NLONGS(REL_CNT)] {};
        unsigned long abs_bits[NLONGS(ABS_CNT)] {};
        unsigned long prop_bits[NLONGS(INPUT_PROP_CNT)] {};

        ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits);
        if (test_bit(ev_bits, EV_KEY)) {
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits);
        }
        if (test_bit(ev_bits, EV_REL)) {
            ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits);
        }
        if (test_bit(ev_bits, EV_ABS)) {
            ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits);
        }
        ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits);

        bool is_xiaomi_kbd = false;
        bool is_apple_hid = false;
        bool remap_back_to_esc = false;
        DeviceRole role = classify_device_caps(
            name, id, ev_bits, key_bits, rel_bits, abs_bits, prop_bits,
            &is_xiaomi_kbd, &is_apple_hid, &remap_back_to_esc);
        if (role == ROLE_NONE) {
            close(fd);
            return;
        }

        if (is_apple_hid) {
            tune_hid_apple_params();
        }
        if (strncmp(name, "T88", 3) == 0) {
            remap_t88_consumer_brightness_keys(path, fd, name);
        }

        auto* dev = new InputDev();
        dev->fd = fd;
        dev->path = path;
        dev->name = name;
        dev->id = id;
        dev->role = role;
        dev->is_xiaomi_kbd = is_xiaomi_kbd;
        dev->is_apple_hid = is_apple_hid;
        dev->remap_back_to_esc = remap_back_to_esc;
        int mono_clk = CLOCK_MONOTONIC;
        dev->has_mono_clock = (ioctl(fd, EVIOCSCLOCKID, &mono_clk) == 0);

        if (role == ROLE_TOUCHPAD) {
            init_touchpad_axes(dev, abs_bits);
        } else if (role == ROLE_STYLUS) {
            init_stylus_axes(dev, abs_bits);
        }

        if (!add_epoll(fd, EPOLLIN, FD_EVDEV)) {
            close(fd);
            delete dev;
            return;
        }
        devices_.push_back(dev);

        if (client_a_fd_ >= 0 && grab_enable_) {
            attempt_grab_device(dev);
        }
    }

    void init_touchpad_axes(InputDev* dev, const unsigned long* abs_bits) {
        struct input_absinfo info {};
        dev->tp.has_mt = test_bit(abs_bits, ABS_MT_POSITION_X) && test_bit(abs_bits, ABS_MT_POSITION_Y);
        if (dev->tp.has_mt) {
            if (ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_X), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.x_min = info.minimum;
                dev->tp.x_max = info.maximum;
            }
            if (ioctl(dev->fd, EVIOCGABS(ABS_MT_POSITION_Y), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.y_min = info.minimum;
                dev->tp.y_max = info.maximum;
            }
        } else {
            if (ioctl(dev->fd, EVIOCGABS(ABS_X), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.x_min = info.minimum;
                dev->tp.x_max = info.maximum;
            }
            if (ioctl(dev->fd, EVIOCGABS(ABS_Y), &info) == 0 && info.maximum > info.minimum) {
                dev->tp.y_min = info.minimum;
                dev->tp.y_max = info.maximum;
            }
        }
    }

    void init_stylus_axes(InputDev* dev, const unsigned long* abs_bits) {
        struct input_absinfo info {};
        if (test_bit(abs_bits, ABS_X) && ioctl(dev->fd, EVIOCGABS(ABS_X), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.x_min = info.minimum;
            dev->stylus.x_max = info.maximum;
        }
        if (test_bit(abs_bits, ABS_Y) && ioctl(dev->fd, EVIOCGABS(ABS_Y), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.y_min = info.minimum;
            dev->stylus.y_max = info.maximum;
        }
        if (test_bit(abs_bits, ABS_PRESSURE) && ioctl(dev->fd, EVIOCGABS(ABS_PRESSURE), &info) == 0 && info.maximum > info.minimum) {
            dev->stylus.p_min = info.minimum;
            dev->stylus.p_max = info.maximum;
        }
        // NVTCapacitivePen reports portrait digitizer axes (20319 x 30479) on landscape 3048x2032.
        int32_t span_x = dev->stylus.x_max - dev->stylus.x_min;
        int32_t span_y = dev->stylus.y_max - dev->stylus.y_min;
        dev->stylus.transpose_portrait_to_landscape = (span_x < span_y);
    }

    void remove_evdev_by_path(const std::string& path) {
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i]->path == path) {
                remove_evdev_at(i);
                return;
            }
        }
    }

    void remove_evdev_at(size_t idx) {
        InputDev* dev = devices_[idx];
        release_dev_held_to_k(dev);
        release_dev_passthrough_keys(dev);
        if (dev->grabbed) {
            ioctl(dev->fd, EVIOCGRAB, 0);
            dev->grabbed = false;
        }
        remove_epoll(dev->fd);
        close(dev->fd);
        delete dev;
        devices_.erase(devices_.begin() + static_cast<ptrdiff_t>(idx));
    }

    void accept_clients() {
        for (;;) {
            int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
            if (cfd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                break;
            }
            if (!add_epoll(cfd, EPOLLIN, FD_CLIENT_UNAUTH)) {
                close(cfd);
                continue;
            }
            unauth_clients_.push_back(UnauthClient{cfd});
        }
    }

    void handle_unauth_client(int fd, uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            close_unauth_client(fd);
            return;
        }
        char role = 0;
        ssize_t r = recv(fd, &role, 1, 0);
        if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
            close_unauth_client(fd);
            return;
        }
        if (r < 0) return;

        erase_unauth_entry(fd);
        if (role == 'A') {
            if (client_a_fd_ >= 0) {
                ungrab_all_devices(true);
                remove_epoll(client_a_fd_);
                close(client_a_fd_);
            }
            client_a_fd_ = fd;
            ctrl_buf_len_ = 0;
            grab_enable_ = false;
            update_epoll_kind(fd, EPOLLIN, FD_CLIENT_A);
        } else if (role == 'K') {
            disconnect_client_k();
            int sndbuf = 262144;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            client_k_fd_ = fd;
            update_epoll_kind(fd, EPOLLIN, FD_CLIENT_K);
        } else {
            remove_epoll(fd);
            close(fd);
        }
    }

    void close_unauth_client(int fd) {
        erase_unauth_entry(fd);
        remove_epoll(fd);
        close(fd);
    }

    void erase_unauth_entry(int fd) {
        for (size_t i = 0; i < unauth_clients_.size(); ++i) {
            if (unauth_clients_[i].fd == fd) {
                unauth_clients_.erase(unauth_clients_.begin() + static_cast<ptrdiff_t>(i));
                return;
            }
        }
    }

    void handle_client_a(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_client_a();
            return;
        }
        for (;;) {
            ssize_t r = recv(client_a_fd_, ctrl_buf_ + ctrl_buf_len_,
                             sizeof(MuxControlMsg) - ctrl_buf_len_, 0);
            if (r == 0) {
                disconnect_client_a();
                return;
            }
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                disconnect_client_a();
                return;
            }
            ctrl_buf_len_ += static_cast<size_t>(r);
            if (ctrl_buf_len_ == sizeof(MuxControlMsg)) {
                MuxControlMsg msg {};
                memcpy(&msg, ctrl_buf_, sizeof(msg));
                ctrl_buf_len_ = 0;
                if (msg.reserved[0] == 1) {
                    fn_lock_enabled_ = true;
                } else if (msg.reserved[0] == 2) {
                    fn_lock_enabled_ = false;
                }
                apply_grab_enable(msg.grab_enable != 0);
            }
        }
    }

    void disconnect_client_a() {
        ungrab_all_devices(true);
        grab_enable_ = false;
        ctrl_buf_len_ = 0;
        if (client_a_fd_ >= 0) {
            remove_epoll(client_a_fd_);
            close(client_a_fd_);
            client_a_fd_ = -1;
        }
    }

    void handle_client_k(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_client_k();
            return;
        }
        if (ev & EPOLLOUT) {
            flush_client_k_tx();
            if (client_k_fd_ < 0) return;
        }
        char drain[64];
        for (;;) {
            ssize_t r = recv(client_k_fd_, drain, sizeof(drain), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                disconnect_client_k();
                return;
            }
            if (r < 0) break;
        }
    }

    void disconnect_client_k() {
        for (auto* dev : devices_) {
            memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
            memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
            memset(dev->sent_key_refs, 0, sizeof(dev->sent_key_refs));
            memset(dev->btn_down, 0, sizeof(dev->btn_down));
        }
        k_tx_buf_.clear();
        k_tx_off_ = 0;
        if (client_k_fd_ >= 0) {
            remove_epoll(client_k_fd_);
            close(client_k_fd_);
            client_k_fd_ = -1;
        }
    }

    void apply_grab_enable(bool enable) {
        grab_enable_ = enable;
        if (enable && client_a_fd_ >= 0) {
            for (auto* dev : devices_) {
                if (!dev->grabbed) {
                    attempt_grab_device(dev);
                }
            }
        } else {
            ungrab_all_devices(true);
        }
    }

    static uint32_t normalize_key_code(const InputDev* dev, uint32_t raw_code) {
        if ((dev->remap_back_to_esc || dev->is_xiaomi_kbd) && raw_code == KEY_BACK) {
            return KEY_ESC;
        }
        return raw_code;
    }

    bool device_has_phys_keys_down(int fd) {
        if (fd < 0) return false;
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
            return false;
        }
        for (size_t i = 0; i < NLONGS(KEY_CNT); ++i) {
            if (keys[i] != 0) return true;
        }
        return false;
    }

    bool populate_pending_grab_wait_keys(InputDev* dev) {
        memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
        dev->pending_grab_wait_count = 0;
        if (dev->fd < 0) return false;
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (ioctl(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
            return false;
        }
        for (int k = 0; k < KEY_CNT; ++k) {
            if (test_bit(keys, static_cast<unsigned int>(k))) {
                dev->pending_grab_wait_keys[k] = true;
                ++dev->pending_grab_wait_count;
            }
        }
        return dev->pending_grab_wait_count > 0;
    }

    static void drain_evdev_fd(int fd) {
        if (fd < 0) return;
        struct input_event discard[64];
        for (int iter = 0; iter < 64; ++iter) {
            ssize_t r = read(fd, discard, sizeof(discard));
            if (r <= 0) break;
        }
    }

    void sync_phys_keys_from_kernel(InputDev* dev, const unsigned long* keys_override = nullptr) {
        unsigned long keys[NLONGS(KEY_CNT)] {};
        if (keys_override) {
            memcpy(keys, keys_override, sizeof(keys));
        } else {
            if (dev->fd < 0 || ioctl(dev->fd, EVIOCGKEY(sizeof(keys)), keys) < 0) {
                memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
                return;
            }
        }
        memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
        for (int k = 0; k < KEY_CNT; ++k) {
            if (!test_bit(keys, static_cast<unsigned int>(k))) continue;
            if (is_pointer_button(static_cast<uint32_t>(k))) continue;
            if (k >= BTN_MISC && k < KEY_OK) continue;
            uint32_t norm = normalize_key_code(dev, static_cast<uint32_t>(k));
            if (norm < KEY_CNT) {
                dev->phys_key_down[norm] = true;
            }
        }
    }

    void attempt_grab_device(InputDev* dev) {
        if (!grab_enable_ || client_a_fd_ < 0 || dev->grabbed) return;
        // Defer grab briefly if a key (e.g. Win+` or Ctrl+Alt+G trigger key) is still physically
        // held, so Android receives the UP event instead of sticking modifier state.
        if ((dev->role == ROLE_KEYBOARD || dev->role == ROLE_MOUSE ||
             dev->role == ROLE_GENERIC_HID || dev->role == ROLE_VOLUME_KEYS) &&
            populate_pending_grab_wait_keys(dev)) {
            if (!dev->pending_grab) {
                dev->pending_grab = true;
                dev->pending_grab_deadline_ms = monotonic_msec() + 450;
            }
            return;
        }
        do_grab_device(dev, /*drain_existing=*/true);
    }

    void do_grab_device(InputDev* dev, bool drain_existing = true) {
        dev->pending_grab = false;
        memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
        dev->pending_grab_wait_count = 0;
        if (drain_existing && dev->fd >= 0) {
            drain_evdev_fd(dev->fd);
            dev->grab_mono_usec = dev->has_mono_clock ? monotonic_usec() : 0;
        } else {
            dev->grab_mono_usec = 0;
        }
        if (dev->fd < 0 || ioctl(dev->fd, EVIOCGRAB, 1) == 0) {
            dev->grabbed = true;
            if (dev->fd >= 0) {
                sync_phys_keys_from_kernel(dev);
            }
        } else if (errno == ENODEV) {
            // Will be cleaned up on epoll/read.
        }
    }

    bool has_pending_grab() const {
        for (const auto* dev : devices_) {
            if (dev->pending_grab) return true;
        }
        return false;
    }

    void process_pending_grabs() {
        if (!grab_enable_ || client_a_fd_ < 0) return;
        uint64_t now = monotonic_msec();
        for (auto* dev : devices_) {
            if (!dev->pending_grab || dev->grabbed) continue;
            if (!device_has_phys_keys_down(dev->fd) || now >= dev->pending_grab_deadline_ms) {
                do_grab_device(dev, /*drain_existing=*/true);
            }
        }
    }

    void release_dev_passthrough_keys(InputDev* dev) {
        for (int k = 0; k < KEY_CNT; ++k) {
            if (dev->passthrough_key_down[k]) {
                emit_uinput_key(static_cast<uint32_t>(k), 0);
                dev->passthrough_key_down[k] = false;
            }
        }
    }

    void ungrab_all_devices(bool release_to_k) {
        if (release_to_k) {
            ScopedSyntheticRelease synth_guard(in_synthetic_release_);
            uint64_t ts = monotonic_usec();
            // Pass 1: release all non-modifier keys and pointer buttons across ALL devices first,
            // so chords (e.g. Ctrl on kbd8 + F9 on con11) never release modifiers before the key.
            bool had_non_mod_key = false;
            for (auto* dev : devices_) {
                for (int k = 0; k < KEY_CNT; ++k) {
                    uint32_t uk = static_cast<uint32_t>(k);
                    if (dev->sent_key_refs[k] > 0 && !is_modifier_key(uk)) {
                        had_non_mod_key = true;
                        dev->sent_key_refs[k] = 0;
                        if (total_sent_key_refs(uk) == 0) {
                            send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                        }
                    }
                    if (dev->btn_down[k]) {
                        dev->btn_down[k] = false;
                        if (total_btn_down_count(uk) == 0) {
                            send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                        }
                    }
                }
            }
            // If solo Meta is held (e.g. Win+` or Win+P focus loss), tap LeftCtrl before releasing
            // Meta so KWin's modifier-only Meta shortcut (Kickoff) does not trigger spuriously.
            bool meta_sent = (total_sent_key_refs(KEY_LEFTMETA) > 0 ||
                              total_sent_key_refs(KEY_RIGHTMETA) > 0);
            bool other_mod_sent = (total_sent_key_refs(KEY_LEFTCTRL) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTCTRL) > 0 ||
                                   total_sent_key_refs(KEY_LEFTALT) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTALT) > 0 ||
                                   total_sent_key_refs(KEY_LEFTSHIFT) > 0 ||
                                   total_sent_key_refs(KEY_RIGHTSHIFT) > 0);
            if (meta_sent && !had_non_mod_key && !other_mod_sent) {
                send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 1, 0, 0, 0, 0, 0, ts);
                send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 0, 0, 0, 0, 0, 0, ts);
            }
            // Pass 2: release all held modifier keys across all devices.
            for (auto* dev : devices_) {
                memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
                memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
                for (int k = 0; k < KEY_CNT; ++k) {
                    uint32_t uk = static_cast<uint32_t>(k);
                    if (dev->sent_key_refs[k] > 0) {
                        dev->sent_key_refs[k] = 0;
                        if (total_sent_key_refs(uk) == 0) {
                            send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                        }
                    }
                }
            }
        }
        for (auto* dev : devices_) {
            dev->pending_grab = false;
            memset(dev->pending_grab_wait_keys, 0, sizeof(dev->pending_grab_wait_keys));
            dev->pending_grab_wait_count = 0;
            dev->grab_mono_usec = 0;
            if (!release_to_k) {
                memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
                memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
                memset(dev->sent_key_refs, 0, sizeof(dev->sent_key_refs));
                memset(dev->btn_down, 0, sizeof(dev->btn_down));
            }
            if (dev->grabbed) {
                if (dev->fd >= 0) {
                    ioctl(dev->fd, EVIOCGRAB, 0);
                }
                dev->grabbed = false;
            }
            memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
            memset(dev->swallowed_key_down, 0, sizeof(dev->swallowed_key_down));
            release_dev_passthrough_keys(dev);
            reset_dev_gesture_state(dev);
        }
    }

    void reset_dev_gesture_state(InputDev* dev) {
        dev->rel = RelAccumulator{};
        for (int i = 0; i < kMaxSlots; ++i) {
            dev->tp.slots[i].active = false;
            dev->tp.slots[i].tracking_id = -1;
            dev->tp.slots[i].has_prev = false;
        }
        dev->tp.prev_active_count = 0;
        dev->tp.tap_candidate = false;
        dev->tp.tap_max_fingers = 0;
        dev->tp.two_finger_scroll = false;
        dev->tp.physical_btn_down = false;
        dev->tp.smoothed_speed = 0.0f;
        dev->tp.scroll_accum_v = 0.0f;
        dev->tp.scroll_accum_h = 0.0f;
        dev->tp.st_touch_down = false;
        dev->tp.dirty = false;

        dev->stylus.tool_pen = false;
        dev->stylus.tip_down = false;
        dev->stylus.btn1_down = false;
        dev->stylus.btn2_down = false;
        dev->stylus.last_in_proximity = false;
        dev->stylus.dirty = false;
    }

    void disconnect_sysctrl() {
        if (sysctrl_fd_ >= 0) {
            remove_epoll(sysctrl_fd_);
            close(sysctrl_fd_);
            sysctrl_fd_ = -1;
        }
    }

    void handle_sysctrl(uint32_t ev) {
        if (ev & (EPOLLHUP | EPOLLERR)) {
            disconnect_sysctrl();
            return;
        }
        char drain[256];
        for (;;) {
            ssize_t r = recv(sysctrl_fd_, drain, sizeof(drain), 0);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                disconnect_sysctrl();
                return;
            }
            if (r < 0) break;
        }
    }

    bool ensure_sysctrl_connected(uint64_t now_ms, bool force_retry) {
        if (sysctrl_fd_ >= 0) {
            return true;
        }
        if (!force_retry && last_sysctrl_connect_try_ms_ != 0 &&
            (now_ms - last_sysctrl_connect_try_ms_) < 1000) {
            return false;
        }
        last_sysctrl_connect_try_ms_ = now_ms;
        if (sysctrl_sock_path_.size() >= sizeof(sockaddr_un::sun_path)) {
            return false;
        }
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            return false;
        }
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sysctrl_sock_path_.c_str());
        if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
            if (errno != EINPROGRESS) {
                close(fd);
                return false;
            }
        }
        if (!add_epoll(fd, EPOLLIN, FD_SYSCTRL)) {
            close(fd);
            return false;
        }
        sysctrl_fd_ = fd;
        return true;
    }

    void notify_android_user_activity() {
        if (in_synthetic_release_ || !grab_enable_ || sysctrl_sock_path_.empty()) {
            return;
        }
        uint64_t now_ms = monotonic_msec();
        if (last_user_activity_ms_ != 0 && (now_ms - last_user_activity_ms_) < 900) {
            return;
        }
        const bool was_connected = (sysctrl_fd_ >= 0);
        if (!ensure_sysctrl_connected(now_ms, false)) {
            return;
        }
        static constexpr char kActMsg[] = "{\"method\":\"user_activity\",\"quiet\":true}\n";
        ssize_t sent = send(sysctrl_fd_, kActMsg, sizeof(kActMsg) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(sizeof(kActMsg) - 1)) {
            last_user_activity_ms_ = now_ms;
            return;
        }
        if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN)) {
            disconnect_sysctrl();
            if (was_connected && ensure_sysctrl_connected(now_ms, true)) {
                sent = send(sysctrl_fd_, kActMsg, sizeof(kActMsg) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (sent == static_cast<ssize_t>(sizeof(kActMsg) - 1)) {
                    last_user_activity_ms_ = now_ms;
                } else if (sent >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOTCONN)) {
                    disconnect_sysctrl();
                }
            }
        }
    }

    uint32_t total_sent_key_refs(uint32_t code) const {
        if (code >= KEY_CNT) return 0;
        uint32_t total = 0;
        for (const auto* d : devices_) {
            total += d->sent_key_refs[code];
        }
        return total;
    }

    uint32_t total_btn_down_count(uint32_t code) const {
        if (code >= KEY_CNT) return 0;
        uint32_t total = 0;
        for (const auto* d : devices_) {
            if (d->btn_down[code]) ++total;
        }
        return total;
    }

    void emit_key_down_to_k(InputDev* dev, uint32_t code, uint64_t ts) {
        if (code >= KEY_CNT) return;
        bool was_down = (total_sent_key_refs(code) > 0);
        if (dev->sent_key_refs[code] < 0xffffu) {
            ++dev->sent_key_refs[code];
        }
        if (!was_down) {
            send_packet_to_k(SHWC_INPUT_KEY, 0, code, 1, 0, 0, 0, 0, 0, ts);
        }
    }

    void emit_key_up_to_k(InputDev* dev, uint32_t code, uint64_t ts) {
        if (code >= KEY_CNT || dev->sent_key_refs[code] == 0) return;
        --dev->sent_key_refs[code];
        if (total_sent_key_refs(code) == 0) {
            send_packet_to_k(SHWC_INPUT_KEY, 0, code, 0, 0, 0, 0, 0, 0, ts);
        }
    }

    void notify_hwc_wake(uint16_t pkt_type) {
        if (in_synthetic_release_ || !grab_enable_ || wake_sock_path_.empty()) {
            return;
        }
        const uint64_t now_us = monotonic_usec();
        const bool urgent = (pkt_type == SHWC_INPUT_KEY || pkt_type == SHWC_INPUT_POINTER_BTN);
        if (!urgent && last_wake_usec_ != 0 && (now_us - last_wake_usec_) < 16000ULL) {
            return;
        }
        const uint64_t now_ms = now_us / 1000ULL;
        if (last_wake_err_ms_ != 0 && (now_ms - last_wake_err_ms_) < 500ULL) {
            return;
        }
        if (wake_fd_ < 0) {
            wake_fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            if (wake_fd_ < 0) {
                last_wake_err_ms_ = now_ms;
                return;
            }
        }
        auto try_send_wake = [&](const std::string& path) -> int {
            if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
                return EINVAL;
            }
            struct sockaddr_un addr {};
            addr.sun_family = AF_UNIX;
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path.c_str());
            static constexpr char kWakeByte = 'W';
            ssize_t r = sendto(wake_fd_, &kWakeByte, 1, MSG_DONTWAIT | MSG_NOSIGNAL,
                               reinterpret_cast<const struct sockaddr*>(&addr),
                               sizeof(addr));
            if (r == 1) {
                return 0;
            }
            return errno;
        };

        int err = try_send_wake(wake_sock_path_);
        if (err == ENOENT && !wake_sock_explicit_ && wake_sock_path_ != kFallbackWakeSockPath) {
            err = try_send_wake(kFallbackWakeSockPath);
        }
        if (err == 0 || err == EAGAIN || err == EWOULDBLOCK) {
            last_wake_usec_ = now_us;
            last_wake_err_ms_ = 0;
        } else {
            last_wake_err_ms_ = now_ms;
        }
    }

    void flush_client_k_tx() {
        if (client_k_fd_ < 0) return;
        while (k_tx_off_ < k_tx_buf_.size()) {
            const size_t rem = k_tx_buf_.size() - k_tx_off_;
            ssize_t sent = send(client_k_fd_, k_tx_buf_.data() + k_tx_off_, rem,
                                MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent > 0) {
                k_tx_off_ += static_cast<size_t>(sent);
                continue;
            }
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                update_epoll_kind(client_k_fd_, EPOLLIN | EPOLLOUT, FD_CLIENT_K);
                return;
            }
            disconnect_client_k();
            return;
        }
        k_tx_buf_.clear();
        k_tx_off_ = 0;
        update_epoll_kind(client_k_fd_, EPOLLIN, FD_CLIENT_K);
    }

    void release_dev_held_to_k(InputDev* dev) {
        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();
        memset(dev->sent_raw_down, 0, sizeof(dev->sent_raw_down));
        memset(dev->translated_key_down, 0, sizeof(dev->translated_key_down));
        // Pass 1: release non-modifier keys and pointer buttons first.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t uk = static_cast<uint32_t>(k);
            if (dev->sent_key_refs[k] > 0 && !is_modifier_key(uk)) {
                dev->sent_key_refs[k] = 0;
                if (total_sent_key_refs(uk) == 0) {
                    send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                }
            }
            if (dev->btn_down[k]) {
                dev->btn_down[k] = false;
                if (total_btn_down_count(uk) == 0) {
                    send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                }
            }
        }
        // Pass 2: release held modifiers last.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t uk = static_cast<uint32_t>(k);
            if (dev->sent_key_refs[k] > 0) {
                dev->sent_key_refs[k] = 0;
                if (total_sent_key_refs(uk) == 0) {
                    send_packet_to_k(SHWC_INPUT_KEY, 0, uk, 0, 0, 0, 0, 0, 0, ts);
                }
            }
        }
    }

    void handle_syn_dropped(InputDev* dev, const unsigned long* kernel_keys_override = nullptr) {
        unsigned long kkeys[NLONGS(KEY_CNT)] {};
        bool have_kkeys = false;
        if (kernel_keys_override) {
            memcpy(kkeys, kernel_keys_override, sizeof(kkeys));
            have_kkeys = true;
        } else if (dev->fd >= 0 && ioctl(dev->fd, EVIOCGKEY(sizeof(kkeys)), kkeys) == 0) {
            have_kkeys = true;
        }

        if (dev->role == ROLE_TOUCHPAD || dev->role == ROLE_STYLUS) {
            reset_dev_gesture_state(dev);
        } else {
            dev->rel = RelAccumulator{};
        }

        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();

        auto key_still_down = [&](uint32_t raw) -> bool {
            return have_kkeys && raw < KEY_CNT && test_bit(kkeys, raw);
        };

        // Pass 1: release any non-modifier keys, translated keys, passthrough keys,
        // swallowed keys, and pointer buttons that are no longer physically down.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t raw = static_cast<uint32_t>(k);
            if (key_still_down(raw)) continue;

            if (dev->swallowed_key_down[raw]) {
                dev->swallowed_key_down[raw] = false;
            }
            if (dev->passthrough_key_down[raw]) {
                dev->passthrough_key_down[raw] = false;
                emit_uinput_key(normalize_key_code(dev, raw), 0);
            }
            if (dev->translated_key_down[raw] != 0) {
                uint32_t out_code = dev->translated_key_down[raw];
                dev->translated_key_down[raw] = 0;
                emit_key_up_to_k(dev, out_code, ts);
            }
            if (dev->sent_raw_down[raw]) {
                uint32_t norm = normalize_key_code(dev, raw);
                if (!is_modifier_key(norm)) {
                    dev->sent_raw_down[raw] = false;
                    emit_key_up_to_k(dev, norm, ts);
                }
            }
            if (dev->btn_down[raw]) {
                dev->btn_down[raw] = false;
                if (total_btn_down_count(raw) == 0) {
                    send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, raw, 0, 0, 0, 0, 0, 0, ts);
                }
            }
        }
        // Pass 2: release modifiers no longer physically down.
        for (int k = 0; k < KEY_CNT; ++k) {
            uint32_t raw = static_cast<uint32_t>(k);
            if (key_still_down(raw)) continue;
            if (dev->sent_raw_down[raw]) {
                uint32_t norm = normalize_key_code(dev, raw);
                dev->sent_raw_down[raw] = false;
                emit_key_up_to_k(dev, norm, ts);
            }
        }

        if (have_kkeys) {
            sync_phys_keys_from_kernel(dev, kkeys);
        } else {
            memset(dev->phys_key_down, 0, sizeof(dev->phys_key_down));
        }
    }

    void release_modifiers_to_k() {
        ScopedSyntheticRelease synth_guard(in_synthetic_release_);
        uint64_t ts = monotonic_usec();
        static constexpr uint32_t kMods[] = {
            KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTALT, KEY_RIGHTALT,
            KEY_LEFTMETA, KEY_RIGHTMETA, KEY_LEFTSHIFT, KEY_RIGHTSHIFT,
        };
        for (uint32_t m : kMods) {
            bool any_held = false;
            for (auto* dev : devices_) {
                if (dev->sent_key_refs[m] > 0) {
                    dev->sent_key_refs[m] = 0;
                    dev->sent_raw_down[m] = false;
                    any_held = true;
                }
            }
            if (any_held) {
                send_packet_to_k(SHWC_INPUT_KEY, 0, m, 0, 0, 0, 0, 0, 0, ts);
            }
        }
    }

    bool any_phys_key_down(uint32_t code) const {
        if (code >= KEY_CNT) return false;
        for (const auto* dev : devices_) {
            if (dev->phys_key_down[code]) return true;
        }
        return false;
    }

    void send_packet_to_k(
        uint16_t type,
        uint16_t flags,
        uint32_t code,
        int32_t value,
        float x,
        float y,
        float pressure,
        float tilt_x,
        float tilt_y,
        uint64_t time_usec) {
        if (!in_synthetic_release_) {
            notify_android_user_activity();
            notify_hwc_wake(type);
        }
        if (client_k_fd_ < 0) return;
        ShwcInputPacket pkt {};
        pkt.magic = kShwcInputMagic;
        pkt.type = type;
        pkt.flags = flags;
        pkt.code = code;
        pkt.value = value;
        pkt.x = x;
        pkt.y = y;
        pkt.pressure = pressure;
        pkt.tilt_x = tilt_x;
        pkt.tilt_y = tilt_y;
        pkt.time_usec = time_usec;

        if (k_tx_off_ < k_tx_buf_.size()) {
            if (k_tx_off_ > 0) {
                k_tx_buf_.erase(k_tx_buf_.begin(),
                                k_tx_buf_.begin() + static_cast<ptrdiff_t>(k_tx_off_));
                k_tx_off_ = 0;
            }
            const bool is_replaceable_motion =
                (type == SHWC_INPUT_REL_MOTION || type == SHWC_INPUT_ABS_MOTION);
            const size_t motion_soft_cap = (kMaxClientKTxBytes * 3) / 4;
            if (is_replaceable_motion && k_tx_buf_.size() + sizeof(pkt) > motion_soft_cap) {
                // Shed replaceable pointer motion under congestion so key/button packets never drop.
                flush_client_k_tx();
                return;
            }
            if (k_tx_buf_.size() + sizeof(pkt) > kMaxClientKTxBytes) {
                if (is_replaceable_motion) {
                    return;
                }
                // Never silently drop key/button state changes; disconnect K so KWin cleanly
                // releases all held mux keys and reconnects in sync.
                disconnect_client_k();
                return;
            }
            const auto* raw = reinterpret_cast<const uint8_t*>(&pkt);
            k_tx_buf_.insert(k_tx_buf_.end(), raw, raw + sizeof(pkt));
            flush_client_k_tx();
            return;
        }

        ssize_t sent = send(client_k_fd_, &pkt, sizeof(pkt), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(sizeof(pkt))) {
            return;
        }
        if (sent > 0 || (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            size_t already = (sent > 0) ? static_cast<size_t>(sent) : 0;
            const auto* raw = reinterpret_cast<const uint8_t*>(&pkt);
            k_tx_buf_.insert(k_tx_buf_.end(), raw + already, raw + sizeof(pkt));
            update_epoll_kind(client_k_fd_, EPOLLIN | EPOLLOUT, FD_CLIENT_K);
            return;
        }
        disconnect_client_k();
    }

    void send_hotkey_to_a(uint32_t hotkey_id) {
        if (hotkey_id != HOTKEY_OS_SWITCH_TO_ANDROID) {
            notify_android_user_activity();
        }
        if (client_a_fd_ < 0) return;
        MuxHotkeyEvent ev{hotkey_id};
        ssize_t sent = send(client_a_fd_, &ev, sizeof(ev), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            disconnect_client_a();
        }
    }

    void process_evdev_batch(InputDev* dev, const struct input_event* events, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            const struct input_event& ev = events[i];
            if (dev->pending_grab && !dev->grabbed) {
                if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                    if (!populate_pending_grab_wait_keys(dev)) {
                        do_grab_device(dev, /*drain_existing=*/false);
                    }
                    continue;
                }
                if (ev.type == EV_KEY && ev.code < KEY_CNT && ev.value == 0) {
                    if (dev->pending_grab_wait_keys[ev.code]) {
                        dev->pending_grab_wait_keys[ev.code] = false;
                        if (dev->pending_grab_wait_count > 0) {
                            --dev->pending_grab_wait_count;
                        }
                        if (dev->pending_grab_wait_count == 0) {
                            // All initial held trigger keys have released to Android; grab
                            // immediately so any subsequent key in this batch is not dropped.
                            do_grab_device(dev, /*drain_existing=*/false);
                        }
                    }
                }
                // This event belonged to the pre-grab drain window (Android owned it).
                continue;
            }
            if (!dev->grabbed) {
                continue;
            }
            if (dev->has_mono_clock && dev->grab_mono_usec != 0 &&
                (ev.time.tv_sec != 0 || ev.time.tv_usec != 0)) {
                const uint64_t ev_us =
                    static_cast<uint64_t>(ev.time.tv_sec) * 1000000ULL +
                    static_cast<uint64_t>(ev.time.tv_usec);
                if (ev_us < dev->grab_mono_usec) {
                    // Discard stale pre-grab event already delivered to Android's evdev client.
                    continue;
                }
                dev->grab_mono_usec = 0;
            }
            process_input_event(dev, ev);
            if (!dev->grabbed) {
                // Hotkey triggered immediate ungrab; stop forwarding remaining events in batch.
                break;
            }
        }
    }

    void handle_evdev(int fd, uint32_t ev) {
        size_t idx = SIZE_MAX;
        for (size_t i = 0; i < devices_.size(); ++i) {
            if (devices_[i]->fd == fd) {
                idx = i;
                break;
            }
        }
        if (idx == SIZE_MAX) return;
        if (ev & (EPOLLHUP | EPOLLERR)) {
            remove_evdev_at(idx);
            return;
        }

        InputDev* dev = devices_[idx];
        struct input_event events[64];
        for (;;) {
            ssize_t r = read(fd, events, sizeof(events));
            if (r < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                remove_evdev_at(idx);
                return;
            }
            if (r == 0) {
                remove_evdev_at(idx);
                return;
            }
            size_t count = static_cast<size_t>(r) / sizeof(struct input_event);
            const bool was_grabbed = dev->grabbed;
            process_evdev_batch(dev, events, count);
            if (was_grabbed && !dev->grabbed) {
                // Hotkey ungrabbed mid-batch; stop draining immediately.
                break;
            }
        }
        if (dev->grabbed && dev->role != ROLE_STYLUS && dev->role != ROLE_TOUCHPAD) {
            flush_rel_accumulator(dev);
        }
        if (dev->pending_grab && !dev->grabbed && !device_has_phys_keys_down(dev->fd)) {
            do_grab_device(dev, /*drain_existing=*/false);
        }
    }

    void process_input_event(InputDev* dev, const struct input_event& ev) {
        if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            handle_syn_dropped(dev);
            return;
        }
        if (dev->role == ROLE_STYLUS) {
            process_stylus_event(dev, ev);
            return;
        }
        if (dev->role == ROLE_TOUCHPAD) {
            process_touchpad_event(dev, ev);
            return;
        }

        if (ev.type == EV_KEY) {
            // Preserve exact cursor-before-click ordering when coalescing high-rate EV_REL batches.
            if (dev->rel.dx != 0 || dev->rel.dy != 0 || dev->rel.wheel_v != 0 ||
                dev->rel.wheel_hi_v != 0 || dev->rel.wheel_h != 0 || dev->rel.wheel_hi_h != 0) {
                flush_rel_accumulator(dev);
            }
            process_key_or_btn_event(dev, ev.code, ev.value);
        } else if (ev.type == EV_REL) {
            switch (ev.code) {
                case REL_X:
                    dev->rel.dx += ev.value;
                    break;
                case REL_Y:
                    dev->rel.dy += ev.value;
                    break;
                case REL_WHEEL:
                    dev->rel.wheel_v += ev.value;
                    break;
                case REL_WHEEL_HI_RES:
                    dev->rel.wheel_hi_v += ev.value;
                    dev->rel.has_hi_v = true;
                    break;
                case REL_HWHEEL:
                    dev->rel.wheel_h += ev.value;
                    break;
                case REL_HWHEEL_HI_RES:
                    dev->rel.wheel_hi_h += ev.value;
                    dev->rel.has_hi_h = true;
                    break;
                default:
                    break;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            // Flush wheel ticks immediately; pure REL_X/REL_Y is coalesced across the current
            // read() batch and flushed on EV_KEY or at the end of handle_evdev() to avoid
            // saturating KWin with 8KHz polling mice.
            if (dev->rel.wheel_v != 0 || dev->rel.wheel_hi_v != 0 ||
                dev->rel.wheel_h != 0 || dev->rel.wheel_hi_h != 0) {
                flush_rel_accumulator(dev);
            }
        }
    }

    void flush_rel_accumulator(InputDev* dev) {
        uint64_t ts = monotonic_usec();
        if (dev->rel.dx != 0 || dev->rel.dy != 0) {
            send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, 0, 0,
                             static_cast<float>(dev->rel.dx),
                             static_cast<float>(dev->rel.dy),
                             0, 0, 0, ts);
        }
        if (dev->rel.has_hi_v && dev->rel.wheel_hi_v != 0) {
            int32_t v120 = -dev->rel.wheel_hi_v;
            float delta = (static_cast<float>(v120) / 120.0f) * 15.0f;
            send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceWheel, kScrollAxisVertical,
                             v120, 0.0f, delta, 0, 0, 0, ts);
        } else if (!dev->rel.has_hi_v && dev->rel.wheel_v != 0) {
            int32_t v120 = -dev->rel.wheel_v * 120;
            float delta = static_cast<float>(-dev->rel.wheel_v) * 15.0f;
            send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceWheel, kScrollAxisVertical,
                             v120, 0.0f, delta, 0, 0, 0, ts);
        }
        if (dev->rel.has_hi_h && dev->rel.wheel_hi_h != 0) {
            int32_t v120 = dev->rel.wheel_hi_h;
            float delta = (static_cast<float>(v120) / 120.0f) * 15.0f;
            send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceWheel, kScrollAxisHorizontal,
                             v120, delta, 0.0f, 0, 0, 0, ts);
        } else if (!dev->rel.has_hi_h && dev->rel.wheel_h != 0) {
            int32_t v120 = dev->rel.wheel_h * 120;
            float delta = static_cast<float>(dev->rel.wheel_h) * 15.0f;
            send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceWheel, kScrollAxisHorizontal,
                             v120, delta, 0.0f, 0, 0, 0, ts);
        }
        dev->rel = RelAccumulator{};
    }

    void process_key_or_btn_event(InputDev* dev, uint32_t raw_code, int32_t value) {
        if (raw_code >= KEY_CNT) return;

        if (is_pointer_button(raw_code)) {
            int32_t st = value ? 1 : 0;
            if (st) {
                if (!dev->btn_down[raw_code]) {
                    dev->btn_down[raw_code] = true;
                    if (total_btn_down_count(raw_code) == 1) {
                        send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, raw_code, 1,
                                         0, 0, 0, 0, 0, monotonic_usec());
                    }
                }
            } else {
                if (!dev->btn_down[raw_code]) return;
                dev->btn_down[raw_code] = false;
                if (total_btn_down_count(raw_code) == 0) {
                    send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, raw_code, 0,
                                     0, 0, 0, 0, 0, monotonic_usec());
                }
            }
            return;
        }

        // Ignore other BTN_* tool/misc bits on non-touchpad/non-stylus devices.
        if (raw_code >= BTN_MISC && raw_code < KEY_OK) {
            return;
        }

        uint32_t code = normalize_key_code(dev, raw_code);

        // Track physical state for modifier chord evaluation across all devices.
        if (value == 1) {
            dev->phys_key_down[code] = true;
        } else if (value == 0) {
            dev->phys_key_down[code] = false;
        }

        // Preserve press-time routing on repeats/releases even if modifiers release
        // or Fn-lock toggles before the consumer/hotkey key is released.
        if (value != 1 && dev->swallowed_key_down[raw_code]) {
            if (value == 0) {
                dev->swallowed_key_down[raw_code] = false;
            }
            return;
        }

        if (dev->translated_key_down[raw_code] != 0) {
            if (value == 2) {
                notify_android_user_activity();
                return;
            }
            uint32_t out_code = dev->translated_key_down[raw_code];
            dev->translated_key_down[raw_code] = 0;
            emit_key_up_to_k(dev, out_code, monotonic_usec());
            if (value == 0) {
                return;
            }
        }

        if (dev->passthrough_key_down[raw_code]) {
            if (value == 2) {
                notify_android_user_activity();
                emit_uinput_key(code, 2);
                return;
            }
            dev->passthrough_key_down[raw_code] = false;
            emit_uinput_key(code, 0);
            if (value == 0) {
                return;
            }
        }

        bool ctrl_held = any_phys_key_down(KEY_LEFTCTRL) || any_phys_key_down(KEY_RIGHTCTRL);
        bool alt_held = any_phys_key_down(KEY_LEFTALT) || any_phys_key_down(KEY_RIGHTALT);
        bool meta_held = any_phys_key_down(KEY_LEFTMETA) || any_phys_key_down(KEY_RIGHTMETA);
        bool shift_held = any_phys_key_down(KEY_LEFTSHIFT) || any_phys_key_down(KEY_RIGHTSHIFT);
        bool any_mod_held = ctrl_held || alt_held || meta_held || shift_held;

        if (value == 1) {
            // Win + ` : suppress Kickoff (Ctrl tap while Meta held), release Meta, ungrab, switch to Android
            if (code == KEY_GRAVE && meta_held && !ctrl_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                ungrab_all_devices(true);
                grab_enable_ = false;
                send_hotkey_to_a(HOTKEY_OS_SWITCH_TO_ANDROID);
                return;
            }

            // Win + P : suppress KWin Kickoff, release Meta to KWin, and forward Win+P
            // over Sheng-Hotkey-Passthrough so Android sheng-winp-hotkey opens WinPActivity.
            if (code == KEY_P && meta_held && !ctrl_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                bool meta_sent = (total_sent_key_refs(KEY_LEFTMETA) > 0 ||
                                  total_sent_key_refs(KEY_RIGHTMETA) > 0);
                if (meta_sent) {
                    ScopedSyntheticRelease synth_guard(in_synthetic_release_);
                    uint64_t ts = monotonic_usec();
                    send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 1, 0, 0, 0, 0, 0, ts);
                    send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTCTRL, 0, 0, 0, 0, 0, 0, ts);
                }
                release_modifiers_to_k();
                notify_android_user_activity();
                emit_uinput_key(KEY_LEFTMETA, 1);
                emit_uinput_key(KEY_P, 1);
                emit_uinput_key(KEY_P, 0);
                emit_uinput_key(KEY_LEFTMETA, 0);
                return;
            }

            // Ctrl + Alt + G : release held modifiers, ungrab immediately, toggle key lock
            if (code == KEY_G && ctrl_held && alt_held && !meta_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                ungrab_all_devices(true);
                grab_enable_ = false;
                send_hotkey_to_a(HOTKEY_TOGGLE_KEY_LOCK);
                return;
            }

            // Ctrl + Alt + F : release held modifiers to 'K', toggle toolbar (stay grabbed)
            if (code == KEY_F && ctrl_held && alt_held && !meta_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                release_modifiers_to_k();
                send_hotkey_to_a(HOTKEY_TOGGLE_TOOLBAR);
                return;
            }

            // Ctrl + Meta + Esc : toggle software Fn-lock for top-row F1..F12 translation
            if (code == KEY_ESC && ctrl_held && meta_held && !alt_held && !shift_held) {
                dev->swallowed_key_down[raw_code] = true;
                fn_lock_enabled_ = !fn_lock_enabled_;
                fprintf(stderr, "sheng-input-mux: fn_lock=%s\n", fn_lock_enabled_ ? "on" : "off");
                return;
            }

            // Bug 6: Translate modified (or Fn-lock) top-row consumer/action keys to F1..F12
            // BEFORE is_passthrough_key() sends them to Android (never translate physical tablet side rockers).
            // Preserve Shift-only + Brightness/Volume (without Ctrl/Alt/Meta/Fn-lock) so KDE Plasma's
            // native 1% fine-step shortcuts (Shift+Monitor Brightness / Shift+Volume) reach KWin intact.
            const bool shift_only_osd_fine =
                shift_held && !ctrl_held && !alt_held && !meta_held && !fn_lock_enabled_ &&
                (code == KEY_BRIGHTNESSDOWN || code == KEY_BRIGHTNESSUP ||
                 code == KEY_VOLUMEDOWN || code == KEY_VOLUMEUP);
            if (dev->role != ROLE_VOLUME_KEYS && !shift_only_osd_fine && (any_mod_held || fn_lock_enabled_)) {
                uint32_t f_code = translate_action_key_to_f_row(
                    dev->role, dev->is_xiaomi_kbd, code, dev->is_apple_hid);
                if (f_code != 0) {
                    dev->translated_key_down[raw_code] = static_cast<uint16_t>(f_code);
                    emit_key_down_to_k(dev, f_code, monotonic_usec());
                    return;
                }
            }
        }

        if (is_passthrough_key(dev->role, code)) {
            if (value == 1) {
                notify_android_user_activity();
                dev->passthrough_key_down[raw_code] = true;
                emit_uinput_key(code, 1);
            }
            // Unmatched value==0 / value==2 (not pressed via passthrough) must not be injected.
            return;
        }

        // Forward press (1) / release (0); ignore hardware repeat (2) since KWin generates Wayland repeat,
        // but still refresh Android user activity while holding a key.
        if (value == 2) {
            notify_android_user_activity();
            return;
        }
        if (value == 1) {
            if (!dev->sent_raw_down[raw_code]) {
                dev->sent_raw_down[raw_code] = true;
                emit_key_down_to_k(dev, code, monotonic_usec());
            }
        } else {
            if (!dev->sent_raw_down[raw_code]) {
                return;
            }
            dev->sent_raw_down[raw_code] = false;
            emit_key_up_to_k(dev, code, monotonic_usec());
        }
    }

    void process_touchpad_event(InputDev* dev, const struct input_event& ev) {
        TouchpadState& tp = dev->tp;
        if (ev.type == EV_ABS) {
            if (tp.has_mt) {
                switch (ev.code) {
                    case ABS_MT_SLOT:
                        tp.cur_slot = std::max(0, std::min(kMaxSlots - 1, ev.value));
                        break;
                    case ABS_MT_TRACKING_ID:
                        if (ev.value >= 0) {
                            tp.slots[tp.cur_slot].active = true;
                            tp.slots[tp.cur_slot].tracking_id = ev.value;
                            tp.slots[tp.cur_slot].has_prev = false;
                            tp.slots[tp.cur_slot].anchor_x = tp.slots[tp.cur_slot].x;
                            tp.slots[tp.cur_slot].anchor_y = tp.slots[tp.cur_slot].y;
                        } else {
                            tp.slots[tp.cur_slot].active = false;
                            tp.slots[tp.cur_slot].tracking_id = -1;
                            tp.slots[tp.cur_slot].has_prev = false;
                        }
                        tp.dirty = true;
                        break;
                    case ABS_MT_POSITION_X:
                        if (!tp.slots[tp.cur_slot].has_prev) {
                            tp.slots[tp.cur_slot].anchor_x = ev.value;
                        }
                        tp.slots[tp.cur_slot].x = ev.value;
                        tp.dirty = true;
                        break;
                    case ABS_MT_POSITION_Y:
                        if (!tp.slots[tp.cur_slot].has_prev) {
                            tp.slots[tp.cur_slot].anchor_y = ev.value;
                        }
                        tp.slots[tp.cur_slot].y = ev.value;
                        tp.dirty = true;
                        break;
                    default:
                        break;
                }
            } else {
                if (ev.code == ABS_X) {
                    tp.st_x = ev.value;
                    tp.slots[0].x = ev.value;
                    tp.dirty = true;
                } else if (ev.code == ABS_Y) {
                    tp.st_y = ev.value;
                    tp.slots[0].y = ev.value;
                    tp.dirty = true;
                }
            }
        } else if (ev.type == EV_KEY) {
            if (!tp.has_mt && ev.code == BTN_TOUCH) {
                tp.st_touch_down = (ev.value != 0);
                tp.slots[0].active = tp.st_touch_down;
                if (!tp.st_touch_down) tp.slots[0].has_prev = false;
                else {
                    tp.slots[0].anchor_x = tp.st_x;
                    tp.slots[0].anchor_y = tp.st_y;
                }
                tp.dirty = true;
            } else if (ev.code == BTN_LEFT || ev.code == BTN_MOUSE) {
                int32_t st = ev.value ? 1 : 0;
                if (st) {
                    int active = count_active_slots(tp);
                    tp.physical_btn_down = true;
                    tp.tap_candidate = false;
                    tp.physical_btn_code = (active >= 2) ? BTN_RIGHT : BTN_LEFT;
                    dev->btn_down[tp.physical_btn_code] = true;
                    send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, tp.physical_btn_code, 1,
                                     0, 0, 0, 0, 0, monotonic_usec());
                } else if (tp.physical_btn_down) {
                    tp.physical_btn_down = false;
                    dev->btn_down[tp.physical_btn_code] = false;
                    send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, tp.physical_btn_code, 0,
                                     0, 0, 0, 0, 0, monotonic_usec());
                }
            } else if (ev.code == BTN_RIGHT || ev.code == BTN_MIDDLE) {
                int32_t st = ev.value ? 1 : 0;
                dev->btn_down[ev.code] = (st != 0);
                send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, ev.code, st,
                                 0, 0, 0, 0, 0, monotonic_usec());
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            flush_touchpad_frame(dev);
        }
    }

    static int count_active_slots(const TouchpadState& tp) {
        int c = 0;
        for (int i = 0; i < kMaxSlots; ++i) {
            if (tp.slots[i].active) ++c;
        }
        return c;
    }

    void flush_touchpad_frame(InputDev* dev, uint64_t now_us = 0) {
        TouchpadState& tp = dev->tp;
        if (!tp.dirty) return;
        tp.dirty = false;

        if (now_us == 0) {
            now_us = monotonic_usec();
        }
        int active_count = count_active_slots(tp);
        if (active_count > 0 && !in_synthetic_release_) {
            notify_android_user_activity();
        }

        float sum_dx = 0.0f;
        float sum_dy = 0.0f;
        int moved_count = 0;
        float max_anchor_dist = 0.0f;

        for (int i = 0; i < kMaxSlots; ++i) {
            TouchSlot& s = tp.slots[i];
            if (!s.active) continue;
            if (!s.has_prev) {
                s.prev_x = s.x;
                s.prev_y = s.y;
                s.anchor_x = s.x;
                s.anchor_y = s.y;
                s.has_prev = true;
            } else {
                sum_dx += static_cast<float>(s.x - s.prev_x);
                sum_dy += static_cast<float>(s.y - s.prev_y);
                s.prev_x = s.x;
                s.prev_y = s.y;
                ++moved_count;
            }
            float adx = static_cast<float>(s.x - s.anchor_x);
            float ady = static_cast<float>(s.y - s.anchor_y);
            max_anchor_dist = std::max(max_anchor_dist, hypotf(adx, ady));
        }

        const float span_x = static_cast<float>(std::max(1, tp.x_max - tp.x_min));
        const float span_y = static_cast<float>(std::max(1, tp.y_max - tp.y_min));
        const float tap_move_thresh = std::max(20.0f, span_x * 0.015f);

        if (tp.prev_active_count == 0 && active_count > 0) {
            tp.tap_candidate = !tp.physical_btn_down;
            tp.tap_max_fingers = active_count;
            tp.tap_start_usec = now_us;
            tp.two_finger_scroll = false;
            tp.smoothed_speed = 0.0f;
            tp.scroll_accum_v = 0.0f;
            tp.scroll_accum_h = 0.0f;
            tp.last_motion_usec = now_us;
        } else if (active_count > tp.prev_active_count) {
            if (tp.tap_candidate && (now_us - tp.tap_start_usec) <= 180000ULL) {
                tp.tap_max_fingers = std::max(tp.tap_max_fingers, active_count);
            } else {
                tp.tap_candidate = false;
            }
            // Re-anchor remaining slots on finger count change to avoid cursor jump.
            for (int i = 0; i < kMaxSlots; ++i) {
                if (tp.slots[i].active) {
                    tp.slots[i].prev_x = tp.slots[i].x;
                    tp.slots[i].prev_y = tp.slots[i].y;
                }
            }
            moved_count = 0;
        } else if (active_count < tp.prev_active_count && active_count > 0) {
            // Finger lifted during multi-finger gesture: re-anchor remaining slot to prevent jump.
            for (int i = 0; i < kMaxSlots; ++i) {
                if (tp.slots[i].active) {
                    tp.slots[i].prev_x = tp.slots[i].x;
                    tp.slots[i].prev_y = tp.slots[i].y;
                }
            }
            moved_count = 0;
        }

        if (tp.last_motion_usec == 0) {
            tp.last_motion_usec = now_us;
        }

        if (active_count > 0 && max_anchor_dist > tap_move_thresh) {
            tp.tap_candidate = false;
        }
        if (tp.tap_candidate && (now_us - tp.tap_start_usec) > 300000ULL) {
            tp.tap_candidate = false;
        }

        if (moved_count > 0) {
            float avg_dx = sum_dx / static_cast<float>(moved_count);
            float avg_dy = sum_dy / static_cast<float>(moved_count);

            if (active_count == 1 && !tp.two_finger_scroll) {
                if (avg_dx != 0.0f || avg_dy != 0.0f) {
                    const uint64_t raw_dt_us =
                        (now_us > tp.last_motion_usec) ? (now_us - tp.last_motion_usec) : 0ULL;
                    const float dt_ms = clampf(static_cast<float>(raw_dt_us) / 1000.0f, 3.0f, 35.0f);
                    const float base_x = 2400.0f / span_x;
                    const float base_y = 1600.0f / span_y;
                    const float raw_vx = avg_dx * base_x;
                    const float raw_vy = avg_dy * base_y;
                    const float inst_speed = hypotf(raw_vx, raw_vy) / dt_ms;
                    if (raw_dt_us > 50000ULL || tp.smoothed_speed <= 0.0f) {
                        tp.smoothed_speed = inst_speed;
                    } else {
                        tp.smoothed_speed = tp.smoothed_speed * 0.35f + inst_speed * 0.65f;
                    }
                    const float accel = clampf(0.80f + tp.smoothed_speed * 0.52f, 0.80f, 2.40f);
                    const float out_dx = raw_vx * accel;
                    const float out_dy = raw_vy * accel;
                    if (fabsf(out_dx) > 0.005f || fabsf(out_dy) > 0.005f) {
                        send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, 0, 0,
                                         out_dx, out_dy, 0, 0, 0, now_us);
                    }
                } else {
                    tp.smoothed_speed *= 0.5f;
                }
            } else if (active_count == 2 && !tp.tap_candidate) {
                tp.two_finger_scroll = true;
                tp.scroll_accum_v += avg_dy * (520.0f / span_y);
                tp.scroll_accum_h += avg_dx * (520.0f / span_x);
                if (fabsf(tp.scroll_accum_v) >= 0.25f) {
                    float scroll_v = tp.scroll_accum_v;
                    tp.scroll_accum_v = 0.0f;
                    int32_t v120 = static_cast<int32_t>(lroundf(scroll_v * 8.0f));
                    send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceFinger, kScrollAxisVertical,
                                     v120, 0.0f, scroll_v, 0, 0, 0, now_us);
                }
                if (fabsf(tp.scroll_accum_h) >= 0.25f) {
                    float scroll_h = tp.scroll_accum_h;
                    tp.scroll_accum_h = 0.0f;
                    int32_t v120 = static_cast<int32_t>(lroundf(scroll_h * 8.0f));
                    send_packet_to_k(SHWC_INPUT_SCROLL, kScrollSourceFinger, kScrollAxisHorizontal,
                                     v120, scroll_h, 0.0f, 0, 0, 0, now_us);
                }
            }
        }

        if (active_count > 0) {
            tp.last_motion_usec = now_us;
        }

        if (tp.prev_active_count > 0 && active_count == 0) {
            if (tp.tap_candidate && !tp.physical_btn_down &&
                (now_us - tp.tap_start_usec) <= 300000ULL) {
                uint32_t btn = (tp.tap_max_fingers >= 2) ? BTN_RIGHT : BTN_LEFT;
                send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, btn, 1, 0, 0, 0, 0, 0, now_us);
                send_packet_to_k(SHWC_INPUT_POINTER_BTN, 0, btn, 0, 0, 0, 0, 0, 0, now_us);
            }
            tp.tap_candidate = false;
            tp.tap_max_fingers = 0;
            tp.two_finger_scroll = false;
            tp.smoothed_speed = 0.0f;
            tp.scroll_accum_v = 0.0f;
            tp.scroll_accum_h = 0.0f;
        }

        tp.prev_active_count = active_count;
    }

    void process_stylus_event(InputDev* dev, const struct input_event& ev) {
        StylusState& st = dev->stylus;
        if (ev.type == EV_ABS) {
            switch (ev.code) {
                case ABS_X:
                    st.raw_x = ev.value;
                    st.dirty = true;
                    break;
                case ABS_Y:
                    st.raw_y = ev.value;
                    st.dirty = true;
                    break;
                case ABS_PRESSURE:
                    st.raw_pressure = ev.value;
                    st.dirty = true;
                    break;
                case ABS_TILT_X:
                    st.raw_tilt_x = ev.value;
                    st.dirty = true;
                    break;
                case ABS_TILT_Y:
                    st.raw_tilt_y = ev.value;
                    st.dirty = true;
                    break;
                default:
                    break;
            }
        } else if (ev.type == EV_KEY) {
            if (ev.code == BTN_TOOL_PEN) {
                st.tool_pen = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_TOUCH) {
                st.tip_down = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_STYLUS) {
                st.btn1_down = (ev.value != 0);
                st.dirty = true;
            } else if (ev.code == BTN_STYLUS2) {
                st.btn2_down = (ev.value != 0);
                st.dirty = true;
            }
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            if (!st.dirty) return;
            st.dirty = false;

            bool in_prox = st.tool_pen || st.tip_down;
            if (!in_prox && !st.last_in_proximity) {
                return;
            }
            st.last_in_proximity = in_prox;

            float span_x = static_cast<float>(std::max(1, st.x_max - st.x_min));
            float span_y = static_cast<float>(std::max(1, st.y_max - st.y_min));
            float nx = clampf(static_cast<float>(st.raw_x - st.x_min) / span_x, 0.0f, 1.0f);
            float ny = clampf(static_cast<float>(st.raw_y - st.y_min) / span_y, 0.0f, 1.0f);

            float out_x, out_y, out_tx, out_ty;
            if (st.transpose_portrait_to_landscape) {
                // Match Android TouchInputMapper ROTATION_90 viewport transform (ROT_270 raw->rotated)
                out_x = ny;
                out_y = 1.0f - nx;
                out_tx = static_cast<float>(st.raw_tilt_y);
                out_ty = static_cast<float>(-st.raw_tilt_x);
            } else {
                out_x = nx;
                out_y = ny;
                out_tx = static_cast<float>(st.raw_tilt_x);
                out_ty = static_cast<float>(st.raw_tilt_y);
            }

            float span_p = static_cast<float>(std::max(1, st.p_max - st.p_min));
            float pressure = st.tip_down
                ? clampf(static_cast<float>(st.raw_pressure - st.p_min) / span_p, 0.0f, 1.0f)
                : 0.0f;

            uint16_t flags = 0;
            if (in_prox) flags |= kTabletFlagInProximity;
            if (st.tip_down) flags |= kTabletFlagTipDown;
            if (st.btn1_down) flags |= kTabletFlagBtn1;
            if (st.btn2_down) flags |= kTabletFlagBtn2;

            send_packet_to_k(SHWC_INPUT_TABLET_TOOL, flags, BTN_TOOL_PEN,
                             st.tip_down ? 1 : (in_prox ? 1 : 0),
                             out_x, out_y, pressure, out_tx, out_ty, monotonic_usec());
        }
    }
};

int run_filter_self_test() {
    struct Case {
        const char* name;
        uint16_t bus;
        uint16_t vid;
        uint16_t pid;
        bool expect_never_grab;
    };
    static constexpr Case kCases[] = {
        {"pmic_pwrkey", 0, 0, 0, true},
        {"pmic_pwrkey_bark", 0, 0, 0, true},
        {"pmic_pwrkey_resin_bark", 0, 0, 0, true},
        {"xiaomi-hall", BUS_HOST, 0x0efa, 0x0001, true},
        {"NVTCapacitiveTouchScreen", BUS_I2C, 0, 0, true},
        {"xiaomi keyboard WakeUp", 0, 0x0827, 0x0094, true},
        {"kalama-mtp-snd-card Headset Jack", 0, 0, 0, true},
        {"kalama-mtp-snd-card Button Jack", 0, 0, 0, true},
        {"uinput-fpc", BUS_VIRTUAL, 0x0666, 0x0888, true},
        {"Sheng-Hotkey-Passthrough", BUS_VIRTUAL, 0, 0, true},
        {"gpio-keys", BUS_HOST, 0x0001, 0x0001, false},
        {"pmic_resin", 0, 0, 0, false},
        {"NVTCapacitivePen", BUS_I2C, 0, 0, false},
        {"Xiaomi Keyboard", BUS_VIRTUAL, 0x15d9, 0x00a3, false},
        {"Xiaomi Mouse", BUS_VIRTUAL, 0x15d9, 0x00a2, false},
        {"Xiaomi Touch", BUS_VIRTUAL, 0x15d9, 0x00a1, false},
        {"Xiaomi Consumer", BUS_VIRTUAL, 0x15d9, 0x00a4, false},
        {"VerifyHID-Kbd", BUS_USB, 0x1234, 0x5678, false},
    };
    for (const auto& c : kCases) {
        bool got = is_never_grab_device(c.name, c.bus, c.vid, c.pid);
        if (got != c.expect_never_grab) {
            fprintf(stderr, "FILTER_TEST_FAIL: %s got=%d expected=%d\n",
                    c.name, got ? 1 : 0, c.expect_never_grab ? 1 : 0);
            return 1;
        }
    }

    // Verify classification on capabilities
    unsigned long ev_bits[NLONGS(EV_CNT)] {};
    unsigned long key_bits[NLONGS(KEY_CNT)] {};
    unsigned long rel_bits[NLONGS(REL_CNT)] {};
    unsigned long abs_bits[NLONGS(ABS_CNT)] {};
    unsigned long prop_bits[NLONGS(INPUT_PROP_CNT)] {};
    ev_bits[EV_KEY / BITS_PER_LONG] |= (1UL << (EV_KEY % BITS_PER_LONG));
    key_bits[KEY_A / BITS_PER_LONG] |= (1UL << (KEY_A % BITS_PER_LONG));
    struct input_id ext_usb {BUS_USB, 0x046d, 0xc52b, 1};
    bool is_xm = false;
    if (classify_device_caps("Logitech USB Keyboard", ext_usb, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_GENERIC_HID) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: external USB keyboard\n");
        return 1;
    }
    struct input_id bt_hid {BUS_BLUETOOTH, 0x05ac, 0x0255, 1};
    if (classify_device_caps("Magic Keyboard", bt_hid, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_GENERIC_HID) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: external BT keyboard\n");
        return 1;
    }
    struct input_id internal_misc {BUS_VIRTUAL, 0x9999, 0x1111, 1};
    if (classify_device_caps("AVRCP-Virtual", internal_misc, ev_bits, key_bits,
                             rel_bits, abs_bits, prop_bits, &is_xm) != ROLE_NONE) {
        fprintf(stderr, "CLASSIFY_TEST_FAIL: virtual non-VerifyHID device should not grab\n");
        return 1;
    }
    // Verify top-row F1..F12 translation table
    struct TransCase {
        DeviceRole role;
        bool is_xiaomi_kbd;
        uint32_t in_code;
        uint32_t expect_f;
    };
    static constexpr TransCase kTransCases[] = {
        {ROLE_CONSUMER, false, KEY_BRIGHTNESSDOWN, KEY_F1},
        {ROLE_CONSUMER, false, KEY_BRIGHTNESSUP, KEY_F2},
        {ROLE_GENERIC_HID, false, KEY_HOMEPAGE, KEY_F1},
        {ROLE_KEYBOARD, true, KEY_F20, KEY_F3},
        {ROLE_CONSUMER, false, KEY_MICMUTE, KEY_F3},
        {ROLE_GENERIC_HID, false, KEY_SEARCH, KEY_F3},
        {ROLE_CONSUMER, false, KEY_PRINT, KEY_F4},
        {ROLE_CONSUMER, false, KEY_SCALE, KEY_F4},
        {ROLE_KEYBOARD, true, KEY_SYSRQ, KEY_F4},
        {ROLE_GENERIC_HID, false, KEY_SYSRQ, 0}, // preserve PrintScreen on external PC kbd
        {ROLE_CONSUMER, false, KEY_DO_NOT_DISTURB, KEY_F5},
        {ROLE_KEYBOARD, true, KEY_F23, KEY_F5},
        {ROLE_CONSUMER, false, KEY_PREVIOUSSONG, KEY_F6},
        {ROLE_CONSUMER, false, KEY_PLAYPAUSE, KEY_F7},
        {ROLE_CONSUMER, false, KEY_NEXTSONG, KEY_F8},
        {ROLE_CONSUMER, false, KEY_MUTE, KEY_F9},
        {ROLE_CONSUMER, false, KEY_VOLUMEDOWN, KEY_F10},
        {ROLE_CONSUMER, false, KEY_VOLUMEUP, KEY_F11},
        {ROLE_CONSUMER, false, KEY_COFFEE, KEY_F12},
        {ROLE_KEYBOARD, true, KEY_F21, KEY_F12},
        {ROLE_CONSUMER, false, KEY_CALC, KEY_F12},
        {ROLE_KEYBOARD, true, KEY_A, 0},
    };
    for (const auto& tc : kTransCases) {
        uint32_t got = translate_action_key_to_f_row(tc.role, tc.is_xiaomi_kbd, tc.in_code);
        if (got != tc.expect_f) {
            fprintf(stderr, "TRANS_TEST_FAIL: role=%d kbd=%d in=%u got=%u expected=%u\n",
                    tc.role, tc.is_xiaomi_kbd ? 1 : 0, tc.in_code, got, tc.expect_f);
            return 1;
        }
    }

    // End-to-end key routing, release-order symmetry, Fn-lock, multi-kbd refcounting,
    // touchpad accel/last_motion_usec, wake.sock DGRAM, and input.sock partial-write buffering.
    int k_sv[2] {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, k_sv) != 0) {
        perror("socketpair");
        return 1;
    }

    char wake_tmpl[] = "/tmp/sheng_mux_wake_test_XXXXXX";
    int wake_tmp_fd = mkstemp(wake_tmpl);
    if (wake_tmp_fd < 0) {
        perror("mkstemp");
        close(k_sv[0]);
        close(k_sv[1]);
        return 1;
    }
    close(wake_tmp_fd);
    unlink(wake_tmpl);

    int wake_rx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un wake_addr {};
    wake_addr.sun_family = AF_UNIX;
    snprintf(wake_addr.sun_path, sizeof(wake_addr.sun_path), "%s", wake_tmpl);
    if (wake_rx_fd < 0 ||
        bind(wake_rx_fd, reinterpret_cast<struct sockaddr*>(&wake_addr), sizeof(wake_addr)) != 0) {
        perror("bind wake_rx_fd");
        close(k_sv[0]);
        close(k_sv[1]);
        if (wake_rx_fd >= 0) close(wake_rx_fd);
        return 1;
    }

    struct PassEv {
        uint32_t code;
        int32_t value;
    };
    std::vector<PassEv> pass_evs;
    auto record_pass = [](uint32_t code, int32_t value, void* ctx) {
        auto* vec = static_cast<std::vector<PassEv>*>(ctx);
        vec->push_back(PassEv{code, value});
    };

    auto drain_k = [&](std::vector<ShwcInputPacket>* out) {
        out->clear();
        std::vector<uint8_t> raw;
        uint8_t buf[4096];
        for (;;) {
            ssize_t r = recv(k_sv[0], buf, sizeof(buf), MSG_DONTWAIT);
            if (r > 0) {
                raw.insert(raw.end(), buf, buf + r);
            } else {
                break;
            }
        }
        if (raw.size() % sizeof(ShwcInputPacket) != 0) {
            fprintf(stderr, "K_STREAM_UNALIGNED: bytes=%zu\n", raw.size());
            return false;
        }
        for (size_t off = 0; off < raw.size(); off += sizeof(ShwcInputPacket)) {
            ShwcInputPacket p {};
            memcpy(&p, raw.data() + off, sizeof(p));
            if (p.magic != kShwcInputMagic) {
                fprintf(stderr, "K_STREAM_BAD_MAGIC: 0x%x\n", p.magic);
                return false;
            }
            out->push_back(p);
        }
        return true;
    };

    InputMux mux("", "", wake_tmpl, true, false, false);
    mux.client_k_fd_ = k_sv[1];
    mux.grab_enable_ = true;
    mux.uinput_test_hook_ = record_pass;
    mux.uinput_test_ctx_ = &pass_evs;

    auto* kbd8 = new InputDev();
    kbd8->path = "/dev/input/event8";
    kbd8->name = "Xiaomi Keyboard";
    kbd8->role = ROLE_KEYBOARD;
    kbd8->is_xiaomi_kbd = true;
    kbd8->grabbed = true;

    auto* con11 = new InputDev();
    con11->path = "/dev/input/event11";
    con11->name = "Xiaomi Consumer";
    con11->role = ROLE_CONSUMER;
    con11->grabbed = true;

    auto* bt17 = new InputDev();
    bt17->path = "/dev/input/event17";
    bt17->name = "ATK A9 ULTRA MAX 2.0 Keyboard";
    bt17->role = ROLE_GENERIC_HID;
    bt17->grabbed = true;

    auto* tp10 = new InputDev();
    tp10->path = "/dev/input/event10";
    tp10->name = "Xiaomi Touch";
    tp10->role = ROLE_TOUCHPAD;
    tp10->grabbed = true;
    tp10->tp.x_min = 0;
    tp10->tp.x_max = 3047;
    tp10->tp.y_min = 0;
    tp10->tp.y_max = 2031;

    mux.devices_.push_back(kbd8);
    mux.devices_.push_back(con11);
    mux.devices_.push_back(bt17);
    mux.devices_.push_back(tp10);

    std::vector<ShwcInputPacket> pkts;

    // Case 1: Ctrl+Fn+F9 across event8 + event11, releasing Ctrl BEFORE F9 (no stuck KEY_F9!)
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_F9 || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTCTRL || pkts[2].value != 0 ||
        pkts[3].code != KEY_F9 || pkts[3].value != 0 ||
        !pass_evs.empty()) {
        fprintf(stderr, "BUG6_CTRL_F9_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
        return 1;
    }

    // Verify wake.sock received 'W' datagram
    char wake_byte = 0;
    if (recv(wake_rx_fd, &wake_byte, 1, MSG_DONTWAIT) != 1 || wake_byte != 'W') {
        fprintf(stderr, "WAKE_SOCK_TEST_FAIL\n");
        return 1;
    }

    // Case 2: Alt+Fn+F4 (KEY_SYSRQ on Xiaomi kbd / KEY_PRINT on consumer) -> Alt+F4
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_SYSRQ, 1);
    mux.process_key_or_btn_event(kbd8, KEY_SYSRQ, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTALT || pkts[1].code != KEY_F4 ||
        pkts[2].code != KEY_F4 || pkts[2].value != 0 ||
        pkts[3].code != KEY_LEFTALT || !pass_evs.empty()) {
        fprintf(stderr, "BUG6_ALT_F4_TEST_FAIL\n");
        return 1;
    }

    // Case 3: Bare Volume/Brightness routes to Linux (KWin/KDE native OSD, ZERO Android uinput),
    // reverse press-mod order (press bare Mute -> press Ctrl -> release Mute) emits clean Mute/Ctrl
    // symmetry with no stray KEY_F9 release, while media transport / mic-mute still pass to uinput.
    mux.process_key_or_btn_event(con11, KEY_VOLUMEUP, 1);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEUP, 0);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_VOLUMEDOWN, 0);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSUP, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSUP, 0);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 0);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 1);
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 0);
    mux.process_key_or_btn_event(con11, KEY_MICMUTE, 1);
    mux.process_key_or_btn_event(con11, KEY_MICMUTE, 0);
    if (!drain_k(&pkts) || pkts.size() != 12 ||
        pkts[0].code != KEY_VOLUMEUP || pkts[0].value != 1 ||
        pkts[1].code != KEY_VOLUMEUP || pkts[1].value != 0 ||
        pkts[2].code != KEY_VOLUMEDOWN || pkts[2].value != 1 ||
        pkts[3].code != KEY_VOLUMEDOWN || pkts[3].value != 0 ||
        pkts[4].code != KEY_BRIGHTNESSUP || pkts[4].value != 1 ||
        pkts[5].code != KEY_BRIGHTNESSUP || pkts[5].value != 0 ||
        pkts[6].code != KEY_BRIGHTNESSDOWN || pkts[6].value != 1 ||
        pkts[7].code != KEY_BRIGHTNESSDOWN || pkts[7].value != 0 ||
        pkts[8].code != KEY_MUTE || pkts[8].value != 1 ||
        pkts[9].code != KEY_LEFTCTRL || pkts[9].value != 1 ||
        pkts[10].code != KEY_MUTE || pkts[10].value != 0 ||
        pkts[11].code != KEY_LEFTCTRL || pkts[11].value != 0 ||
        pass_evs.size() != 4 ||
        pass_evs[0].code != KEY_PLAYPAUSE || pass_evs[0].value != 1 ||
        pass_evs[1].code != KEY_PLAYPAUSE || pass_evs[1].value != 0 ||
        pass_evs[2].code != KEY_MICMUTE || pass_evs[2].value != 1 ||
        pass_evs[3].code != KEY_MICMUTE || pass_evs[3].value != 0) {
        fprintf(stderr, "LINUX_OSD_ROUTING_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
        return 1;
    }
    pass_evs.clear();

    // Case 4: Fn-lock toggle (Ctrl+Meta+Esc) translates bare top-row keys to F1..F12
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    drain_k(&pkts);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 1);
    mux.process_key_or_btn_event(con11, KEY_BRIGHTNESSDOWN, 0);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_F1 || pkts[0].value != 1 ||
        pkts[1].code != KEY_F1 || pkts[1].value != 0 ||
        !pass_evs.empty()) {
        fprintf(stderr, "FN_LOCK_TEST_FAIL\n");
        return 1;
    }
    // Toggle Fn-lock back off
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 1);
    mux.process_key_or_btn_event(kbd8, KEY_ESC, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    drain_k(&pkts);

    // Case 5: Multi-keyboard modifier refcounting + clean release on ungrab/disconnect
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(bt17, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1);
    mux.release_dev_held_to_k(bt17); // bt17 disconnects -> Ctrl must remain held via kbd8!
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[1].code != KEY_F9) {
        fprintf(stderr, "MULTI_KBD_DISCONNECT_TEST_FAIL\n");
        return 1;
    }
    mux.ungrab_all_devices(true); // releasing everything emits F9=0 and LEFTCTRL=0
    if (!drain_k(&pkts) || pkts.size() != 2) {
        fprintf(stderr, "UNGRAB_RELEASE_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Re-enable grab for touchpad & tx tests
    mux.grab_enable_ = true;
    tp10->grabbed = true;

    // Case 6: Touchpad last_motion_usec update + non-clamped velocity after long rest + scroll accum
    uint64_t t_us = 1000000ULL;
    tp10->tp.slots[0].active = true;
    tp10->tp.slots[0].tracking_id = 1;
    tp10->tp.slots[0].x = 500;
    tp10->tp.slots[0].y = 500;
    tp10->tp.slots[0].has_prev = false;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);

    // Simulate stationary rest for 2 seconds, then rapid 144Hz swipe (dt = 7ms frames)
    t_us += 2000000ULL;
    tp10->tp.slots[0].x = 530;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);
    if (tp10->tp.last_motion_usec != t_us) {
        fprintf(stderr, "TP_LAST_MOTION_UPDATE_FAIL\n");
        return 1;
    }
    t_us += 7000ULL;
    tp10->tp.slots[0].x = 560;
    tp10->tp.dirty = true;
    mux.flush_touchpad_frame(tp10, t_us);
    if (!drain_k(&pkts) || pkts.size() != 2) {
        fprintf(stderr, "TP_MOTION_PKT_COUNT_FAIL: %zu\n", pkts.size());
        return 1;
    }
    // Second 7ms frame must accelerate well past base_x (~0.788 * 30 = 23.6px -> >40px with 144Hz accel)
    if (pkts[1].x <= 35.0f || pkts[1].x <= pkts[0].x) {
        fprintf(stderr, "TP_ACCEL_TEST_FAIL: p0=%.2f p1=%.2f\n", pkts[0].x, pkts[1].x);
        return 1;
    }
    // Two-finger tiny scroll ticks (dx=0, dy=1 per 7ms) must accumulate instead of dropping forever
    mux.reset_dev_gesture_state(tp10);
    t_us += 10000ULL;
    tp10->tp.slots[0].active = true;
    tp10->tp.slots[0].x = 500;
    tp10->tp.slots[0].y = 500;
    tp10->tp.slots[0].has_prev = true;
    tp10->tp.slots[0].prev_x = 500;
    tp10->tp.slots[0].prev_y = 500;
    tp10->tp.slots[1].active = true;
    tp10->tp.slots[1].x = 700;
    tp10->tp.slots[1].y = 500;
    tp10->tp.slots[1].has_prev = true;
    tp10->tp.slots[1].prev_x = 700;
    tp10->tp.slots[1].prev_y = 500;
    tp10->tp.prev_active_count = 2;
    tp10->tp.tap_candidate = false;
    for (int step = 1; step <= 4; ++step) {
        t_us += 7000ULL;
        tp10->tp.slots[0].y += 1;
        tp10->tp.slots[1].y += 1;
        tp10->tp.dirty = true;
        mux.flush_touchpad_frame(tp10, t_us);
    }
    if (!drain_k(&pkts) || pkts.empty() || pkts[0].type != SHWC_INPUT_SCROLL) {
        fprintf(stderr, "TP_SCROLL_ACCUM_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 7: input.sock non-blocking TX queue (zero corrupt/dropped packets when socket saturates)
    int tiny_buf = 1024;
    setsockopt(k_sv[1], SOL_SOCKET, SO_SNDBUF, &tiny_buf, sizeof(tiny_buf));
    setsockopt(k_sv[0], SOL_SOCKET, SO_RCVBUF, &tiny_buf, sizeof(tiny_buf));
    constexpr int kBurstPkts = 300;
    for (int i = 0; i < kBurstPkts; ++i) {
        mux.send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, static_cast<uint32_t>(i), 0,
                             1.0f, 0.0f, 0, 0, 0, t_us + static_cast<uint64_t>(i));
    }
    std::vector<uint8_t> stream_raw;
    const size_t expect_bytes = static_cast<size_t>(kBurstPkts) * sizeof(ShwcInputPacket);
    for (int pass = 0; pass < 128 && stream_raw.size() < expect_bytes; ++pass) {
        uint8_t buf[4096];
        for (;;) {
            ssize_t r = recv(k_sv[0], buf, sizeof(buf), MSG_DONTWAIT);
            if (r > 0) {
                stream_raw.insert(stream_raw.end(), buf, buf + r);
            } else {
                break;
            }
        }
        mux.flush_client_k_tx();
    }
    if (stream_raw.size() != expect_bytes) {
        fprintf(stderr, "TX_BUFFER_COUNT_FAIL: got_bytes=%zu expected=%zu rem_tx=%zu\n",
                stream_raw.size(), expect_bytes, mux.k_tx_buf_.size() - mux.k_tx_off_);
        return 1;
    }
    for (int i = 0; i < kBurstPkts; ++i) {
        ShwcInputPacket p {};
        memcpy(&p, stream_raw.data() + static_cast<size_t>(i) * sizeof(p), sizeof(p));
        if (p.magic != kShwcInputMagic || p.code != static_cast<uint32_t>(i)) {
            fprintf(stderr, "TX_BUFFER_ORDER_FAIL at %d: magic=0x%x code=%u\n",
                    i, p.magic, p.code);
            return 1;
        }
    }
    if (!mux.k_tx_buf_.empty() || mux.k_tx_off_ != 0) {
        fprintf(stderr, "TX_BUFFER_NOT_DRAINED: size=%zu off=%zu\n",
                mux.k_tx_buf_.size(), mux.k_tx_off_);
        return 1;
    }

    // Case 8: High-rate (8KHz) mouse EV_REL batch coalescing + pre-click flush order
    auto* mouse26 = new InputDev();
    mouse26->path = "/dev/input/event26";
    mouse26->name = "Compx Wireless mouse 8k NANO dongle-L Mouse";
    mouse26->role = ROLE_GENERIC_HID;
    mouse26->grabbed = true;
    mux.devices_.push_back(mouse26);

    for (int i = 0; i < 5; ++i) {
        struct input_event ex {};
        ex.type = EV_REL;
        ex.code = REL_X;
        ex.value = 3;
        struct input_event ey {};
        ey.type = EV_REL;
        ey.code = REL_Y;
        ey.value = -2;
        struct input_event es {};
        es.type = EV_SYN;
        es.code = SYN_REPORT;
        mux.process_input_event(mouse26, ex);
        mux.process_input_event(mouse26, ey);
        mux.process_input_event(mouse26, es);
    }
    struct input_event btn_dn {};
    btn_dn.type = EV_KEY;
    btn_dn.code = BTN_LEFT;
    btn_dn.value = 1;
    mux.process_input_event(mouse26, btn_dn);
    struct input_event btn_up {};
    btn_up.type = EV_KEY;
    btn_up.code = BTN_LEFT;
    btn_up.value = 0;
    mux.process_input_event(mouse26, btn_up);
    mux.flush_rel_accumulator(mouse26);

    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].type != SHWC_INPUT_REL_MOTION || pkts[0].x != 15.0f || pkts[0].y != -10.0f ||
        pkts[1].type != SHWC_INPUT_POINTER_BTN || pkts[1].code != BTN_LEFT || pkts[1].value != 1 ||
        pkts[2].type != SHWC_INPUT_POINTER_BTN || pkts[2].code != BTN_LEFT || pkts[2].value != 0) {
        fprintf(stderr, "MOUSE_8K_COALESCE_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    int normal_buf = 65536;
    setsockopt(k_sv[1], SOL_SOCKET, SO_SNDBUF, &normal_buf, sizeof(normal_buf));
    setsockopt(k_sv[0], SOL_SOCKET, SO_RCVBUF, &normal_buf, sizeof(normal_buf));

    // Case 9: T88-2.4G (05ac:024f Apple HID) F1..F12 fallback translation (no Xiaomi off-by-one!)
    // + uniform KEY_BACK (158) -> KEY_ESC (1) on Xiaomi Keyboard, Xiaomi Consumer, and T88-2.4G,
    // while mouse-only consumer nodes do NOT remap KEY_BACK -> KEY_ESC.
    {
        struct input_id t88_id {BUS_USB, 0x05ac, 0x024f, 0x0100};
        bool t88_xm = false, t88_apple = false, t88_remap = false;
        if (classify_device_caps("T88-2.4G", t88_id, ev_bits, key_bits, rel_bits, abs_bits,
                                 prop_bits, &t88_xm, &t88_apple, &t88_remap) != ROLE_GENERIC_HID ||
            t88_xm || !t88_apple || !t88_remap) {
            fprintf(stderr, "T88_CLASSIFY_TEST_FAIL: xm=%d apple=%d remap=%d\n",
                    t88_xm ? 1 : 0, t88_apple ? 1 : 0, t88_remap ? 1 : 0);
            return 1;
        }
        struct input_id xm_con_id {BUS_VIRTUAL, 0x15d9, 0x00a4, 0};
        bool con_xm = false, con_apple = false, con_remap = false;
        if (classify_device_caps("Xiaomi Consumer", xm_con_id, ev_bits, key_bits, rel_bits,
                                 abs_bits, prop_bits, &con_xm, &con_apple, &con_remap) != ROLE_CONSUMER ||
            !con_remap) {
            fprintf(stderr, "XIAOMI_CONSUMER_REMAP_TEST_FAIL\n");
            return 1;
        }
        // Pure consumer mouse node (only KEY_VOLUMEUP, no alpha keyboard keys) must NOT remap KEY_BACK
        unsigned long mouse_con_keys[NLONGS(KEY_CNT)] {};
        mouse_con_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        struct input_id compx_id {BUS_USB, 0x373b, 0x11fe, 0x0111};
        bool mc_xm = false, mc_apple = false, mc_remap = false;
        if (classify_device_caps("Compx Consumer Control", compx_id, ev_bits, mouse_con_keys,
                                 rel_bits, abs_bits, prop_bits, &mc_xm, &mc_apple, &mc_remap) != ROLE_GENERIC_HID ||
            mc_remap) {
            fprintf(stderr, "MOUSE_CONSUMER_REMAP_TEST_FAIL: remap=%d\n", mc_remap ? 1 : 0);
            return 1;
        }

        // Verify all 12 Apple HID fnmode=1 -> F1..F12 codes
        static constexpr struct { uint32_t in_c; uint32_t exp_f; } kAppleF[] = {
            {KEY_BRIGHTNESSDOWN, KEY_F1}, {KEY_BRIGHTNESSUP, KEY_F2},
            {KEY_SCALE, KEY_F3},          {KEY_DASHBOARD, KEY_F4},
            {KEY_KBDILLUMDOWN, KEY_F5},   {KEY_KBDILLUMUP, KEY_F6},
            {KEY_PREVIOUSSONG, KEY_F7},   {KEY_PLAYPAUSE, KEY_F8},
            {KEY_NEXTSONG, KEY_F9},       {KEY_MUTE, KEY_F10},
            {KEY_VOLUMEDOWN, KEY_F11},    {KEY_VOLUMEUP, KEY_F12},
        };
        for (const auto& af : kAppleF) {
            uint32_t got = translate_action_key_to_f_row(ROLE_GENERIC_HID, false, af.in_c, true);
            if (got != af.exp_f) {
                fprintf(stderr, "APPLE_F_ROW_TEST_FAIL: in=%u got=%u exp=%u\n",
                        af.in_c, got, af.exp_f);
                return 1;
            }
        }
    }

    auto* t88 = new InputDev();
    t88->path = "/dev/input/event16";
    t88->name = "T88-2.4G";
    t88->id = {BUS_USB, 0x05ac, 0x024f, 0x0100};
    t88->role = ROLE_GENERIC_HID;
    t88->is_apple_hid = true;
    t88->remap_back_to_esc = true;
    t88->grabbed = true;
    mux.devices_.push_back(t88);

    kbd8->remap_back_to_esc = true;
    kbd8->grabbed = true;
    con11->remap_back_to_esc = true;
    con11->grabbed = true;
    pass_evs.clear();

    // T88 Alt+F4 (KEY_DASHBOARD under fnmode=1) -> Alt+KEY_F4; T88 KEY_BACK -> KEY_ESC;
    // Xiaomi Consumer KEY_BACK -> KEY_ESC
    mux.process_key_or_btn_event(t88, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(t88, KEY_DASHBOARD, 1);
    mux.process_key_or_btn_event(t88, KEY_LEFTALT, 0); // release mod BEFORE key
    mux.process_key_or_btn_event(t88, KEY_DASHBOARD, 0);
    mux.process_key_or_btn_event(t88, KEY_BACK, 1);
    mux.process_key_or_btn_event(t88, KEY_BACK, 0);
    mux.process_key_or_btn_event(con11, KEY_BACK, 1);
    mux.process_key_or_btn_event(con11, KEY_BACK, 0);
    if (!drain_k(&pkts) || pkts.size() != 8 ||
        pkts[0].code != KEY_LEFTALT || pkts[0].value != 1 ||
        pkts[1].code != KEY_F4 || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTALT || pkts[2].value != 0 ||
        pkts[3].code != KEY_F4 || pkts[3].value != 0 ||
        pkts[4].code != KEY_ESC || pkts[4].value != 1 ||
        pkts[5].code != KEY_ESC || pkts[5].value != 0 ||
        pkts[6].code != KEY_ESC || pkts[6].value != 1 ||
        pkts[7].code != KEY_ESC || pkts[7].value != 0) {
        fprintf(stderr, "T88_AND_BACK_ESC_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 10: Release ordering (non-modifiers strictly BEFORE modifiers across devices)
    // + Ctrl+Alt+F modifier release symmetry + solo Meta ungrab Kickoff suppression.
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_F, 1); // Ctrl+Alt+F -> releases Ctrl & Alt, swallows F
    mux.process_key_or_btn_event(kbd8, KEY_F, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    if (!drain_k(&pkts) || pkts.size() != 4 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_LEFTALT || pkts[1].value != 1 ||
        pkts[2].code != KEY_LEFTCTRL || pkts[2].value != 0 ||
        pkts[3].code != KEY_LEFTALT || pkts[3].value != 0 ||
        kbd8->sent_raw_down[KEY_LEFTCTRL] || kbd8->sent_raw_down[KEY_LEFTALT] ||
        kbd8->swallowed_key_down[KEY_F]) {
        fprintf(stderr, "CTRL_ALT_F_SYMMETRY_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Cross-device ungrab ordering: Ctrl on kbd8 (earlier in devices_) + A on t88 -> A MUST release before Ctrl!
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(t88, KEY_A, 1);
    drain_k(&pkts);
    mux.ungrab_all_devices(true);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_A || pkts[0].value != 0 ||
        pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0) {
        fprintf(stderr, "UNGRAB_ORDER_TEST_FAIL: pkts=%zu p0=%u p1=%u\n",
                pkts.size(), pkts.size() > 0 ? pkts[0].code : 0,
                pkts.size() > 1 ? pkts[1].code : 0);
        return 1;
    }

    // Solo Meta held on ungrab (e.g. Win+` or Win+P focus loss) emits LeftCtrl tap before Meta UP
    mux.grab_enable_ = true;
    t88->grabbed = true;
    kbd8->grabbed = true;
    con11->grabbed = true;
    mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 1);
    drain_k(&pkts);
    mux.process_key_or_btn_event(t88, KEY_GRAVE, 1); // Win+` triggers ungrab_all_devices(true)
    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
        pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0 ||
        pkts[2].code != KEY_LEFTMETA || pkts[2].value != 0 ||
        t88->grabbed) {
        fprintf(stderr, "WIN_GRAVE_KICKOFF_SUPPRESS_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 11: SYN_DROPPED recovery releases dropped modifiers/keys/translated/buttons/passthrough
    // while keeping still-held keys active!
    mux.grab_enable_ = true;
    kbd8->grabbed = true;
    con11->grabbed = true;
    t88->grabbed = true;
    pass_evs.clear();
    mux.process_key_or_btn_event(kbd8, KEY_LEFTSHIFT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 1);
    mux.process_key_or_btn_event(kbd8, KEY_A, 1);
    mux.process_key_or_btn_event(con11, KEY_MUTE, 1); // translated -> KEY_F9 while mods held
    drain_k(&pkts);
    // Simulate kernel SYN_DROPPED where Shift & A & Mute already released, only LeftAlt still down
    unsigned long kbd8_kkeys[NLONGS(KEY_CNT)] {};
    kbd8_kkeys[KEY_LEFTALT / BITS_PER_LONG] |= (1UL << (KEY_LEFTALT % BITS_PER_LONG));
    unsigned long empty_kkeys[NLONGS(KEY_CNT)] {};
    mux.handle_syn_dropped(kbd8, kbd8_kkeys);
    mux.handle_syn_dropped(con11, empty_kkeys);
    if (!drain_k(&pkts) || pkts.size() != 3 ||
        pkts[0].code != KEY_A || pkts[0].value != 0 ||
        pkts[1].code != KEY_LEFTSHIFT || pkts[1].value != 0 ||
        pkts[2].code != KEY_F9 || pkts[2].value != 0 ||
        !kbd8->phys_key_down[KEY_LEFTALT] || kbd8->phys_key_down[KEY_LEFTSHIFT] ||
        !kbd8->sent_raw_down[KEY_LEFTALT] || kbd8->sent_raw_down[KEY_LEFTSHIFT]) {
        fprintf(stderr, "SYN_DROPPED_RECOVERY_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }
    mux.process_key_or_btn_event(kbd8, KEY_LEFTALT, 0);
    drain_k(&pkts);

    // Case 12: Per-event pending_grab_wait_keys clears mid-batch (zero dropped keys after trigger UP)
    // + stale pre-grab timestamp filtering discards pre-grab replay.
    t88->grabbed = false;
    t88->pending_grab = true;
    memset(t88->pending_grab_wait_keys, 0, sizeof(t88->pending_grab_wait_keys));
    t88->pending_grab_wait_keys[KEY_LEFTCTRL] = true;
    t88->pending_grab_wait_keys[KEY_G] = true;
    t88->pending_grab_wait_count = 2;
    struct input_event batch[4] {};
    batch[0].type = EV_KEY; batch[0].code = KEY_G;        batch[0].value = 0; // trigger UP
    batch[1].type = EV_KEY; batch[1].code = KEY_LEFTCTRL; batch[1].value = 0; // last trigger UP -> immediate grab!
    batch[2].type = EV_KEY; batch[2].code = KEY_A;        batch[2].value = 1; // must NOT be dropped!
    batch[3].type = EV_KEY; batch[3].code = KEY_A;        batch[3].value = 0;
    mux.process_evdev_batch(t88, batch, 4);
    if (!t88->grabbed || t88->pending_grab ||
        !drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_A || pkts[0].value != 1 ||
        pkts[1].code != KEY_A || pkts[1].value != 0) {
        fprintf(stderr, "PENDING_GRAB_MIDBATCH_TEST_FAIL: grabbed=%d pkts=%zu\n",
                t88->grabbed ? 1 : 0, pkts.size());
        return 1;
    }

    // Stale pre-grab event timestamp filter (ev_us < grab_mono_usec discarded; >= forwarded)
    t88->has_mono_clock = true;
    t88->grab_mono_usec = 5000000ULL;
    struct input_event ts_batch[3] {};
    ts_batch[0].time.tv_sec = 4; ts_batch[0].time.tv_usec = 999000;
    ts_batch[0].type = EV_KEY; ts_batch[0].code = KEY_Z; ts_batch[0].value = 1; // stale!
    ts_batch[1].time.tv_sec = 5; ts_batch[1].time.tv_usec = 1000;
    ts_batch[1].type = EV_KEY; ts_batch[1].code = KEY_B; ts_batch[1].value = 1; // fresh!
    ts_batch[2].time.tv_sec = 5; ts_batch[2].time.tv_usec = 2000;
    ts_batch[2].type = EV_KEY; ts_batch[2].code = KEY_B; ts_batch[2].value = 0;
    mux.process_evdev_batch(t88, ts_batch, 3);
    if (!drain_k(&pkts) || pkts.size() != 2 ||
        pkts[0].code != KEY_B || pkts[0].value != 1 ||
        pkts[1].code != KEY_B || pkts[1].value != 0) {
        fprintf(stderr, "STALE_PREGRAB_TS_TEST_FAIL: pkts=%zu\n", pkts.size());
        return 1;
    }

    // Case 13: swallowed_key_down indexed by raw_code for Xiaomi KEY_BACK (158) in Ctrl+Meta+Esc
    // + unmatched passthrough UP never injected into uinput
    pass_evs.clear();
    mux.process_key_or_btn_event(con11, KEY_PLAYPAUSE, 0); // unmatched UP -> must not emit uinput!
    if (!pass_evs.empty()) {
        fprintf(stderr, "UNMATCHED_PASSTHROUGH_UP_TEST_FAIL: pass=%zu\n", pass_evs.size());
        return 1;
    }
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 1);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 1);
    mux.process_key_or_btn_event(kbd8, KEY_BACK, 1); // remaps to KEY_ESC -> toggles fn_lock & swallows raw_code=158
    mux.process_key_or_btn_event(kbd8, KEY_BACK, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTMETA, 0);
    mux.process_key_or_btn_event(kbd8, KEY_LEFTCTRL, 0);
    if (!mux.fn_lock_enabled_ || kbd8->swallowed_key_down[KEY_BACK] ||
        !drain_k(&pkts) || pkts.size() != 4) {
        fprintf(stderr, "SWALLOWED_RAW_CODE_TEST_FAIL: fn_lock=%d pkts=%zu\n",
                mux.fn_lock_enabled_ ? 1 : 0, pkts.size());
        return 1;
    }
    mux.fn_lock_enabled_ = false;

    // Case 14: TX queue sheds replaceable REL_MOTION under congestion while preserving KEY releases!
    {
        const size_t fill_pkts = ((kMaxClientKTxBytes * 3) / 4) / sizeof(ShwcInputPacket) + 2;
        ShwcInputPacket dummy {};
        dummy.magic = kShwcInputMagic;
        dummy.type = SHWC_INPUT_REL_MOTION;
        const auto* raw_dummy = reinterpret_cast<const uint8_t*>(&dummy);
        mux.k_tx_buf_.clear();
        mux.k_tx_off_ = 0;
        for (size_t i = 0; i < fill_pkts; ++i) {
            mux.k_tx_buf_.insert(mux.k_tx_buf_.end(), raw_dummy, raw_dummy + sizeof(dummy));
        }
        // Temporarily detach socket recv drain by blocking with tiny sndbuf or checking queue directly
        int saved_k = mux.client_k_fd_;
        // Use a full non-blocking pipe/socket pair to force queue append without draining
        int full_sv[2] {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, full_sv) != 0) {
            return 1;
        }
        int tiny = 1024;
        setsockopt(full_sv[1], SOL_SOCKET, SO_SNDBUF, &tiny, sizeof(tiny));
        setsockopt(full_sv[0], SOL_SOCKET, SO_RCVBUF, &tiny, sizeof(tiny));
        // Fill kernel buffer so send() returns EAGAIN
        char junk[4096] {};
        while (send(full_sv[1], junk, sizeof(junk), MSG_DONTWAIT) > 0) {}
        mux.client_k_fd_ = full_sv[1];

        size_t before_motion = mux.k_tx_buf_.size();
        mux.send_packet_to_k(SHWC_INPUT_REL_MOTION, 0, 0, 0, 5.0f, 5.0f, 0, 0, 0, t_us);
        size_t after_motion = mux.k_tx_buf_.size();
        mux.send_packet_to_k(SHWC_INPUT_KEY, 0, KEY_LEFTSHIFT, 0, 0, 0, 0, 0, 0, t_us);
        size_t after_key = mux.k_tx_buf_.size();

        mux.k_tx_buf_.clear();
        mux.k_tx_off_ = 0;
        mux.client_k_fd_ = saved_k;
        close(full_sv[0]);
        close(full_sv[1]);

        if (after_motion != before_motion || after_key != before_motion + sizeof(ShwcInputPacket)) {
            fprintf(stderr, "TX_KEY_PRIORITY_TEST_FAIL: before=%zu after_m=%zu after_k=%zu\n",
                    before_motion, after_motion, after_key);
            return 1;
        }
    }

    // Case 15: Strict ROLE_VOLUME_KEYS guard (gpio-keys/pmic_resin with ONLY volume keys -> ROLE_VOLUME_KEYS;
    // any KEY_POWER or non-volume key -> ROLE_NONE) + direct KWin routing even with Fn-lock ON!
    {
        unsigned long vol_ev[NLONGS(EV_CNT)] {};
        unsigned long vol_up_keys[NLONGS(KEY_CNT)] {};
        unsigned long vol_dn_keys[NLONGS(KEY_CNT)] {};
        unsigned long vol_pwr_keys[NLONGS(KEY_CNT)] {};
        vol_ev[EV_KEY / BITS_PER_LONG] |= (1UL << (EV_KEY % BITS_PER_LONG));
        vol_up_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        vol_dn_keys[KEY_VOLUMEDOWN / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEDOWN % BITS_PER_LONG));
        vol_pwr_keys[KEY_VOLUMEUP / BITS_PER_LONG] |= (1UL << (KEY_VOLUMEUP % BITS_PER_LONG));
        vol_pwr_keys[KEY_POWER / BITS_PER_LONG] |= (1UL << (KEY_POWER % BITS_PER_LONG));

        struct input_id host_id {BUS_HOST, 0x0001, 0x0001, 0x0100};
        if (classify_device_caps("gpio-keys", host_id, vol_ev, vol_up_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_VOLUME_KEYS ||
            classify_device_caps("pmic_resin", host_id, vol_ev, vol_dn_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_VOLUME_KEYS ||
            classify_device_caps("gpio-keys", host_id, vol_ev, vol_pwr_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_NONE ||
            classify_device_caps("pmic_pwrkey", host_id, vol_ev, vol_pwr_keys, rel_bits, abs_bits,
                                 prop_bits, &is_xm) != ROLE_NONE) {
            fprintf(stderr, "VOLUME_KEYS_CLASSIFY_TEST_FAIL\n");
            return 1;
        }

        auto* gpio0 = new InputDev();
        gpio0->path = "/dev/input/event0";
        gpio0->name = "gpio-keys";
        gpio0->role = ROLE_VOLUME_KEYS;
        gpio0->grabbed = true;
        mux.devices_.push_back(gpio0);

        mux.fn_lock_enabled_ = true;
        pass_evs.clear();
        drain_k(&pkts);
        mux.process_key_or_btn_event(gpio0, KEY_VOLUMEUP, 1);
        mux.process_key_or_btn_event(gpio0, KEY_VOLUMEUP, 0);
        mux.fn_lock_enabled_ = false;
        if (!drain_k(&pkts) || pkts.size() != 2 ||
            pkts[0].code != KEY_VOLUMEUP || pkts[0].value != 1 ||
            pkts[1].code != KEY_VOLUMEUP || pkts[1].value != 0 ||
            !pass_evs.empty()) {
            fprintf(stderr, "VOLUME_KEYS_ROUTE_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
            return 1;
        }
    }

    // Case 16: Win+P while Linux is foreground suppresses KWin Kickoff, swallows KEY_P from KWin,
    // and emits clean KEY_LEFTMETA + KEY_P on Sheng-Hotkey-Passthrough!
    {
        pass_evs.clear();
        drain_k(&pkts);
        mux.grab_enable_ = true;
        t88->grabbed = true;
        mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 1);
        drain_k(&pkts);
        mux.process_key_or_btn_event(t88, KEY_P, 1);
        mux.process_key_or_btn_event(t88, KEY_P, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTMETA, 0);
        if (!drain_k(&pkts) || pkts.size() != 3 ||
            pkts[0].code != KEY_LEFTCTRL || pkts[0].value != 1 ||
            pkts[1].code != KEY_LEFTCTRL || pkts[1].value != 0 ||
            pkts[2].code != KEY_LEFTMETA || pkts[2].value != 0 ||
            pass_evs.size() != 4 ||
            pass_evs[0].code != KEY_LEFTMETA || pass_evs[0].value != 1 ||
            pass_evs[1].code != KEY_P || pass_evs[1].value != 1 ||
            pass_evs[2].code != KEY_P || pass_evs[2].value != 0 ||
            pass_evs[3].code != KEY_LEFTMETA || pass_evs[3].value != 0) {
            fprintf(stderr, "WIN_P_PASSTHROUGH_TEST_FAIL: pkts=%zu pass=%zu\n", pkts.size(), pass_evs.size());
            return 1;
        }
    }

    // Case 17: Shift+BrightnessUp/Down and Shift+VolumeUp/Down (Shift-only, !fn_lock_enabled_)
    // must pass through untranslated for KDE 1% fine-step shortcuts, while Ctrl/Alt+Brightness
    // and fn_lock_enabled_+Shift+Brightness still translate to F-keys.
    {
        pass_evs.clear();
        drain_k(&pkts);
        mux.fn_lock_enabled_ = false;
        mux.grab_enable_ = true;
        t88->grabbed = true;

        // 17a: Shift + KEY_BRIGHTNESSDOWN -> stays KEY_BRIGHTNESSDOWN
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 0);
        mux.process_key_or_btn_event(t88, KEY_VOLUMEUP, 1);
        mux.process_key_or_btn_event(t88, KEY_VOLUMEUP, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 0);
        if (!drain_k(&pkts) || pkts.size() != 6 ||
            pkts[1].code != KEY_BRIGHTNESSDOWN || pkts[2].code != KEY_BRIGHTNESSDOWN ||
            pkts[3].code != KEY_VOLUMEUP || pkts[4].code != KEY_VOLUMEUP) {
            fprintf(stderr, "SHIFT_OSD_FINE_TEST_FAIL: pkts=%zu c1=%u c3=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0,
                    pkts.size() > 3 ? pkts[3].code : 0);
            return 1;
        }

        // 17b: Ctrl + KEY_BRIGHTNESSDOWN -> translates to Ctrl + KEY_F1
        mux.process_key_or_btn_event(t88, KEY_LEFTCTRL, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSDOWN, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTCTRL, 0);
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[1].code != KEY_F1 || pkts[2].code != KEY_F1) {
            fprintf(stderr, "CTRL_BRIGHTNESS_TO_F1_TEST_FAIL: pkts=%zu c1=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0);
            return 1;
        }

        // 17c: fn_lock_enabled_=true + Shift + KEY_BRIGHTNESSUP -> translates to Shift + KEY_F2
        mux.fn_lock_enabled_ = true;
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSUP, 1);
        mux.process_key_or_btn_event(t88, KEY_BRIGHTNESSUP, 0);
        mux.process_key_or_btn_event(t88, KEY_LEFTSHIFT, 0);
        mux.fn_lock_enabled_ = false;
        if (!drain_k(&pkts) || pkts.size() != 4 ||
            pkts[1].code != KEY_F2 || pkts[2].code != KEY_F2) {
            fprintf(stderr, "FNLOCK_SHIFT_BRIGHTNESS_TO_F2_TEST_FAIL: pkts=%zu c1=%u\n",
                    pkts.size(), pkts.size() > 1 ? pkts[1].code : 0);
            return 1;
        }
    }

    mux.client_k_fd_ = -1;
    close(k_sv[0]);
    close(k_sv[1]);
    close(wake_rx_fd);
    unlink(wake_tmpl);
    for (auto* d : mux.devices_) delete d;
    mux.devices_.clear();

    printf("SELF_TEST_FILTER_OK\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::string sock_path = kDefaultSockPath;
    std::string sysctrl_sock_path;
    std::string wake_sock_path;
    bool wake_sock_explicit = false;
    bool enable_uinput = true;
    bool fn_lock_enabled = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--test-filter") == 0) {
            return run_filter_self_test();
        } else if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            sock_path = argv[++i];
        } else if (strcmp(argv[i], "--sysctrl-sock") == 0 && i + 1 < argc) {
            sysctrl_sock_path = argv[++i];
        } else if (strcmp(argv[i], "--wake-sock") == 0 && i + 1 < argc) {
            wake_sock_path = argv[++i];
            wake_sock_explicit = true;
        } else if (strcmp(argv[i], "--no-uinput") == 0) {
            enable_uinput = false;
        } else if (strcmp(argv[i], "--fn-lock") == 0) {
            fn_lock_enabled = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--sock PATH] [--sysctrl-sock PATH] [--wake-sock PATH] "
                   "[--no-uinput] [--fn-lock] [--test-filter]\n",
                   argv[0]);
            return 0;
        }
    }

    size_t slash = sock_path.find_last_of('/');
    std::string sock_dir = (slash != std::string::npos) ? sock_path.substr(0, slash + 1) : "";
    if (sysctrl_sock_path.empty()) {
        sysctrl_sock_path = sock_dir + "sysctrl.sock";
    }
    if (!wake_sock_explicit) {
        wake_sock_path = sock_dir.empty() ? std::string(kDefaultWakeSockPath)
                                          : (sock_dir + "wake.sock");
    }

    struct sigaction sa {};
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);

    InputMux mux(sock_path, sysctrl_sock_path, wake_sock_path, wake_sock_explicit,
                 enable_uinput, fn_lock_enabled);
    if (!mux.init()) {
        return 1;
    }
    mux.run();
    return 0;
}
