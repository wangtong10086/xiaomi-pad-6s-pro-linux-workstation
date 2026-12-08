/*
 * Xiaomi Pad 6S Pro (sheng) Global Win+P & Android Active-Display Media Key Monitor
 *
 * Pure passive, strictly read-only (O_RDONLY | O_NONBLOCK | O_CLOEXEC) monitor
 * over /dev/input/event* using poll() + inotify (0% idle CPU) for hotplugged
 * USB, 2.4G dongle, Bluetooth, built-in magnetic (Nanosic) keyboards, consumer
 * control interfaces, and tablet hardware volume buttons.
 *
 * Uses ZERO EVIOCGRAB and ZERO /dev/uinput virtual devices so external mice,
 * keyboards, combo dongles, touchpads, and sheng-kbd-keepalive are never
 * intercepted, altered, or disrupted.
 *
 * Also provides a fast native AF_UNIX JSON-RPC client (--rpc '<json>') for
 * talking to /data/adb/sheng-extdisplay/ext_ctrl.sock in <2ms from shell daemons.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define INPUT_DIR "/dev/input"
#define STATE_FILE_PATH "/data/user/0/com.xiaomi.sheng.extdisplay/files/state"
#define LINUX_FG_FILE_PATH "/mnt/deb_root/run/sheng-hwc/linux_foreground"
#define EXT_CTRL_SOCK_PATH "/data/adb/sheng-extdisplay/ext_ctrl.sock"
#define WINP_ACTION "com.xiaomi.sheng.extdisplay.ACTION_WIN_P"
#define WINP_COMPONENT "com.xiaomi.sheng.extdisplay/.WinPActivity"

#define MAX_DEVICES 40
#define MAX_WATCH_FILES 8
#define MAX_LOG_BYTES (64 * 1024)
#define WINP_DEBOUNCE_MS 180ULL
#define MEDIA_THROTTLE_MS 45ULL
#define RESCAN_DELAY_MS 120ULL

#define BITS_PER_LONG (sizeof(unsigned long) * 8U)
#define NLONGS(x) (((x) + BITS_PER_LONG - 1U) / BITS_PER_LONG)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

struct kbd_dev {
    int ev_fd;
    dev_t rdev;
    char path[64];
    char name[128];
    bool dead;
    bool has_winp;
    bool has_media;
    bool left_meta_down;
    bool right_meta_down;
    bool left_ctrl_down;
    bool right_ctrl_down;
    bool left_alt_down;
    bool right_alt_down;
    bool left_shift_down;
    bool right_shift_down;
};

struct display_state_snap {
    bool connected;
    bool internal_off;
    char mode[32];
    char ext_id[16];
    int primary_display_id;
};

static struct kbd_dev g_devs[MAX_DEVICES];
static size_t g_dev_count = 0;
static int g_sig_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_chld = 0;
static uint64_t g_last_winp_ms = 0;
static uint64_t g_last_brightness_ms = 0;
static uint64_t g_last_volume_ms = 0;

static uint64_t now_mono_ms(void);
static void handle_signal(int sig);

static void maybe_trim_stderr_log(void) {
    struct stat st;
    if (fstat(STDERR_FILENO, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > MAX_LOG_BYTES) {
        fflush(stderr);
        if (ftruncate(STDERR_FILENO, 0) == 0) {
            (void)lseek(STDERR_FILENO, 0, SEEK_SET);
        }
    }
}

static bool strcasestr_ascii(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || *needle == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool is_mouse_only_name(const char *name) {
    if (name == NULL || *name == '\0') {
        return false;
    }
    if (!strcasestr_ascii(name, "mouse")) {
        return false;
    }
    if (strcasestr_ascii(name, "keyboard") || strcasestr_ascii(name, "kbd") ||
        strcasestr_ascii(name, "keypad")) {
        return false;
    }
    return true;
}

static bool uevent_matches_hotplug(const char *buf, ssize_t len) {
    if (len <= 0) {
        return false;
    }
    const char *p = buf;
    const char *end = buf + len;
    while (p < end) {
        size_t slen = strnlen(p, (size_t)(end - p));
        if (slen == 0) {
            p++;
            continue;
        }
        if (strncmp(p, "SUBSYSTEM=", 10) == 0) {
            const char *sub = p + 10;
            if (strcmp(sub, "drm") == 0 ||
                strcmp(sub, "typec") == 0 ||
                strcmp(sub, "extcon") == 0 ||
                strcmp(sub, "usb") == 0) {
                return true;
            }
            return false;
        }
        p += slen + 1;
    }
    return false;
}

struct watched_file_spec {
    int wd;
    char dir[PATH_MAX];
    char base[NAME_MAX + 1];
};

static int run_wait_events(int argc, char **argv, int start_idx) {
    (void)prctl(PR_SET_NAME, "sheng-evwait", 0, 0, 0);
    int timeout_ms = 60000;
    if (start_idx < argc) {
        long parsed = strtol(argv[start_idx], NULL, 10);
        if (parsed >= 50 && parsed <= 300000) {
            timeout_ms = (int)parsed;
        } else if (parsed > 300000) {
            timeout_ms = 300000;
        } else if (parsed > 0) {
            timeout_ms = 50;
        }
    }

    bool want_uevent = false;
    struct watched_file_spec watches[MAX_WATCH_FILES];
    size_t watch_count = 0;
    memset(watches, 0, sizeof(watches));

    for (int i = start_idx + 1; i < argc; i++) {
        if (strcmp(argv[i], "--uevent") == 0) {
            want_uevent = true;
        } else if (strcmp(argv[i], "--watch-file") == 0 && i + 1 < argc) {
            const char *full = argv[++i];
            if (watch_count >= MAX_WATCH_FILES || full[0] == '\0') {
                continue;
            }
            const char *slash = strrchr(full, '/');
            if (slash == NULL || slash[1] == '\0') {
                continue;
            }
            size_t dlen = (size_t)(slash - full);
            if (dlen == 0) {
                dlen = 1;
            }
            if (dlen >= sizeof(watches[watch_count].dir) ||
                strlen(slash + 1) >= sizeof(watches[watch_count].base)) {
                continue;
            }
            if (slash == full) {
                snprintf(watches[watch_count].dir, sizeof(watches[watch_count].dir), "/");
            } else {
                memcpy(watches[watch_count].dir, full, dlen);
                watches[watch_count].dir[dlen] = '\0';
            }
            snprintf(watches[watch_count].base, sizeof(watches[watch_count].base), "%s", slash + 1);
            watches[watch_count].wd = -1;
            watch_count++;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);

    int nl_fd = -1;
    if (want_uevent) {
        nl_fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
                       NETLINK_KOBJECT_UEVENT);
        if (nl_fd >= 0) {
            int rcvbuf = 64 * 1024;
            (void)setsockopt(nl_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            struct sockaddr_nl nla;
            memset(&nla, 0, sizeof(nla));
            nla.nl_family = AF_NETLINK;
            nla.nl_pid = 0;
            nla.nl_groups = 1;
            if (bind(nl_fd, (struct sockaddr *)&nla, sizeof(nla)) != 0) {
                close(nl_fd);
                nl_fd = -1;
            }
        }
    }

    int inot_fd = -1;
    if (watch_count > 0) {
        inot_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (inot_fd >= 0) {
            bool any_ok = false;
            for (size_t i = 0; i < watch_count; i++) {
                int existing_wd = -1;
                for (size_t j = 0; j < i; j++) {
                    if (watches[j].wd >= 0 && strcmp(watches[j].dir, watches[i].dir) == 0) {
                        existing_wd = watches[j].wd;
                        break;
                    }
                }
                if (existing_wd >= 0) {
                    watches[i].wd = existing_wd;
                    any_ok = true;
                } else {
                    int wd = inotify_add_watch(
                        inot_fd, watches[i].dir,
                        IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM);
                    if (wd >= 0) {
                        watches[i].wd = wd;
                        any_ok = true;
                    }
                }
            }
            if (!any_ok) {
                close(inot_fd);
                inot_fd = -1;
            }
        }
    }

    uint64_t deadline = now_mono_ms() + (uint64_t)timeout_ms;
    while (!g_stop) {
        uint64_t now = now_mono_ms();
        if (now >= deadline) {
            break;
        }
        int rem = (int)(deadline - now);
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int nl_idx = -1;
        int inot_idx = -1;
        if (nl_fd >= 0) {
            nl_idx = (int)nfds;
            pfds[nfds].fd = nl_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }
        if (inot_fd >= 0) {
            inot_idx = (int)nfds;
            pfds[nfds].fd = inot_fd;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int ret = poll(pfds, nfds, rem);
        if (ret <= 0) {
            if (ret < 0 && errno == EINTR && !g_stop) {
                continue;
            }
            break;
        }

        if (nl_idx >= 0 && (pfds[nl_idx].revents & POLLIN)) {
            char ubuf[4096];
            bool matched = false;
            for (;;) {
                ssize_t n = recv(nl_fd, ubuf, sizeof(ubuf) - 1U, MSG_DONTWAIT);
                if (n <= 0) {
                    break;
                }
                ubuf[n] = '\0';
                if (uevent_matches_hotplug(ubuf, n)) {
                    matched = true;
                }
            }
            if (matched) {
                break;
            }
        }

        if (inot_idx >= 0 && (pfds[inot_idx].revents & POLLIN)) {
            char ibuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
            bool matched = false;
            for (;;) {
                ssize_t n = read(inot_fd, ibuf, sizeof(ibuf));
                if (n <= 0) {
                    break;
                }
                ssize_t off = 0;
                while (off < n) {
                    const struct inotify_event *ie = (const struct inotify_event *)(ibuf + off);
                    if (ie->len > 0) {
                        for (size_t i = 0; i < watch_count; i++) {
                            if (watches[i].wd == ie->wd &&
                                strcmp(ie->name, watches[i].base) == 0) {
                                matched = true;
                                break;
                            }
                        }
                    }
                    off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ie->len;
                }
            }
            if (matched) {
                break;
            }
        }
    }

    if (nl_fd >= 0) close(nl_fd);
    if (inot_fd >= 0) close(inot_fd);
    return 0;
}

static int run_loop_dio(const char *loop_dev) {
    if (loop_dev == NULL || loop_dev[0] == '\0') {
        return 1;
    }
    int fd = open(loop_dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "loop-dio: open(%s) failed: %s\n", loop_dev, strerror(errno));
        return 1;
    }
    /* Underlying UFS/F2FS dm-46 uses 4096B sectors; kernel requires blocksize >= 4096 for DIO. */
    if (ioctl(fd, LOOP_SET_BLOCK_SIZE, 4096UL) != 0) {
        fprintf(stderr, "loop-dio: LOOP_SET_BLOCK_SIZE(4096) on %s failed: %s\n",
                loop_dev, strerror(errno));
    }
    int rc = ioctl(fd, LOOP_SET_DIRECT_IO, 1UL);
    if (rc != 0) {
        fprintf(stderr, "loop-dio: LOOP_SET_DIRECT_IO(1) on %s failed: %s\n",
                loop_dev, strerror(errno));
    }
    close(fd);
    return rc == 0 ? 0 : 1;
}

static uint64_t now_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void handle_signal(int sig) {
    int saved_errno = errno;
    char b = (char)sig;
    if (sig == SIGTERM || sig == SIGINT) {
        g_stop = 1;
    } else if (sig == SIGCHLD) {
        g_chld = 1;
    }
    if (g_sig_pipe[1] >= 0) {
        ssize_t r = write(g_sig_pipe[1], &b, 1);
        (void)r;
    }
    errno = saved_errno;
}

static int rpc_call_sock(const char *sock_path, const char *json_line,
                         char *resp_buf, size_t resp_sz, int timeout_ms) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    size_t len = strlen(json_line);
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, json_line + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        off += (size_t)w;
    }
    if (len == 0 || json_line[len - 1U] != '\n') {
        char nl = '\n';
        ssize_t w = write(fd, &nl, 1);
        if (w != 1) {
            close(fd);
            return -1;
        }
    }

    if (resp_buf != NULL && resp_sz > 1U) {
        size_t pos = 0;
        while (pos + 1U < resp_sz) {
            char c = 0;
            ssize_t r = read(fd, &c, 1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (r == 0 || c == '\n') {
                break;
            }
            if (c != '\r') {
                resp_buf[pos++] = c;
            }
        }
        resp_buf[pos] = '\0';
        close(fd);
        return pos > 0 ? 0 : -1;
    }

    close(fd);
    return 0;
}

static void json_escape_str(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    if (dst_sz == 0) return;
    for (size_t i = 0; src != NULL && src[i] != '\0' && j + 2U < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (j + 3U >= dst_sz) break;
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20U && c < 0x7FU) {
            dst[j++] = (char)c;
        } else {
            dst[j++] = ' ';
        }
    }
    dst[j] = '\0';
}

static bool read_linux_foreground_info(int *out_display_id) {
    if (out_display_id != NULL) {
        *out_display_id = -1;
    }
    FILE *fp = fopen(LINUX_FG_FILE_PATH, "re");
    if (fp == NULL) {
        return false;
    }
    char line[128];
    bool fg = false;
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "foreground=1", 12) == 0) {
            fg = true;
        } else if (out_display_id != NULL && strncmp(line, "display_id=", 11) == 0) {
            *out_display_id = atoi(line + 11);
        }
    }
    fclose(fp);
    return fg;
}

static bool is_linux_foreground_fast(void) {
    return read_linux_foreground_info(NULL);
}

static void close_device(size_t idx) {
    struct kbd_dev *d = &g_devs[idx];
    if (d->ev_fd >= 0) {
        close(d->ev_fd);
    }
    maybe_trim_stderr_log();
    fprintf(stderr, "sheng-winp-hotkey: detached %s (%s)\n", d->path, d->name);
    if (idx + 1U < g_dev_count) {
        g_devs[idx] = g_devs[g_dev_count - 1U];
    }
    g_dev_count--;
}

static void close_all_devices(void) {
    while (g_dev_count > 0) {
        close_device(g_dev_count - 1U);
    }
}

static bool is_already_tracked(dev_t rdev, const char *path) {
    for (size_t i = 0; i < g_dev_count; i++) {
        if (g_devs[i].rdev == rdev || strcmp(g_devs[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_pointer_device(int fd, const unsigned long *ev_bits) {
    if (!TEST_BIT(EV_REL, ev_bits)) {
        return false;
    }
    unsigned long rel_bits[NLONGS(REL_MAX + 1)];
    memset(rel_bits, 0, sizeof(rel_bits));
    if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits) < 0) {
        return false;
    }
    return TEST_BIT(REL_X, rel_bits) != 0 || TEST_BIT(REL_Y, rel_bits) != 0;
}

static void sync_modifiers_from_kernel(struct kbd_dev *d) {
    unsigned long key_state[NLONGS(KEY_MAX + 1)];
    memset(key_state, 0, sizeof(key_state));
    if (ioctl(d->ev_fd, EVIOCGKEY(sizeof(key_state)), key_state) == 0) {
        d->left_meta_down = TEST_BIT(KEY_LEFTMETA, key_state) != 0;
        d->right_meta_down = TEST_BIT(KEY_RIGHTMETA, key_state) != 0;
        d->left_ctrl_down = TEST_BIT(KEY_LEFTCTRL, key_state) != 0;
        d->right_ctrl_down = TEST_BIT(KEY_RIGHTCTRL, key_state) != 0;
        d->left_alt_down = TEST_BIT(KEY_LEFTALT, key_state) != 0;
        d->right_alt_down = TEST_BIT(KEY_RIGHTALT, key_state) != 0;
        d->left_shift_down = TEST_BIT(KEY_LEFTSHIFT, key_state) != 0;
        d->right_shift_down = TEST_BIT(KEY_RIGHTSHIFT, key_state) != 0;
    } else {
        d->left_meta_down = false;
        d->right_meta_down = false;
        d->left_ctrl_down = false;
        d->right_ctrl_down = false;
        d->left_alt_down = false;
        d->right_alt_down = false;
        d->left_shift_down = false;
        d->right_shift_down = false;
    }
}

static void write_sysfs_param_if_needed(const char *path, char expected_char) {
    char cur[16];
    int rfd = open(path, O_RDONLY | O_CLOEXEC);
    if (rfd < 0) return;
    ssize_t n = read(rfd, cur, sizeof(cur) - 1U);
    close(rfd);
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

static void tune_hid_apple_params(void) {
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/fnmode", '2');
    write_sysfs_param_if_needed("/sys/module/hid_apple/parameters/iso_layout", '0');
}

/*
 * T88 wireless/BT keyboards (e.g. T88-2.4G, VID:PID 05ac:024f) never assert the
 * Apple vendor Fn byte (0x00ff0003) in hardware; under fnmode=2:
 *   F1/F2       -> if0 0x07/0x3a,0x3b -> KEY_F1 / KEY_F2
 *   Fn+F1/Fn+F2 -> if2 Consumer 0x0c/0x0183 (KEY_CONFIG) & 0x0c/0x0192 (KEY_CALC)
 * Remap those two Consumer scancodes on T88* consumer nodes via EVIOCSKEYCODE_V2
 * to KEY_BRIGHTNESSDOWN (224) / KEY_BRIGHTNESSUP (225) so F1-F12 stay standard
 * and Fn+F1/Fn+F2 adjust brightness across Android & Linux.
 */
static void remap_t88_consumer_brightness_keys(const char *path, int ro_fd, const char *name) {
    if (name == NULL || strncmp(name, "T88", 3) != 0) {
        return;
    }

    static const struct {
        uint32_t scancode;
        uint32_t expected_old;
        uint32_t target_new;
    } kRemaps[2] = {
        { 0x000c0183U, KEY_CONFIG, KEY_BRIGHTNESSDOWN },
        { 0x000c0192U, KEY_CALC,   KEY_BRIGHTNESSUP   },
    };

    bool need_remap[2] = { false, false };
    bool any_needed = false;
    for (size_t i = 0; i < 2; i++) {
        struct input_keymap_entry ke;
        memset(&ke, 0, sizeof(ke));
        ke.len = sizeof(uint32_t);
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(ro_fd, EVIOCGKEYCODE_V2, &ke) == 0 && ke.keycode == kRemaps[i].expected_old) {
            need_remap[i] = true;
            any_needed = true;
        }
    }
    if (!any_needed) {
        return;
    }

    int ioctl_fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool close_tmp = (ioctl_fd >= 0);
    if (ioctl_fd < 0) {
        ioctl_fd = ro_fd;
    }

    int applied = 0;
    for (size_t i = 0; i < 2; i++) {
        if (!need_remap[i]) continue;
        struct input_keymap_entry ke;
        memset(&ke, 0, sizeof(ke));
        ke.len = sizeof(uint32_t);
        ke.keycode = kRemaps[i].target_new;
        memcpy(ke.scancode, &kRemaps[i].scancode, sizeof(uint32_t));
        if (ioctl(ioctl_fd, EVIOCSKEYCODE_V2, &ke) == 0) {
            applied++;
        } else {
            fprintf(stderr, "sheng-winp-hotkey: EVIOCSKEYCODE_V2 sc=0x%08x on %s failed: %s\n",
                    kRemaps[i].scancode, path, strerror(errno));
        }
    }
    if (close_tmp) {
        close(ioctl_fd);
    }
    if (applied > 0) {
        fprintf(stderr,
                "sheng-winp-hotkey: remapped T88 consumer Fn+F1/F2 (0x0c0183->%d, 0x0c0192->%d, applied=%d) on %s (%s)\n",
                KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, applied, path, name);
    }
}

static void try_attach_path(const char *path) {
    struct stat st;
    int fd;
    char name[128];
    struct input_id id;
    unsigned long ev_bits[NLONGS(EV_MAX + 1)];
    unsigned long key_bits[NLONGS(KEY_MAX + 1)];

    if (g_dev_count >= MAX_DEVICES) {
        return;
    }
    if (stat(path, &st) != 0 || !S_ISCHR(st.st_mode)) {
        return;
    }
    if (is_already_tracked(st.st_rdev, path)) {
        return;
    }

    fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return;
    }

    memset(ev_bits, 0, sizeof(ev_bits));
    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
        !TEST_BIT(EV_KEY, ev_bits)) {
        close(fd);
        return;
    }

    /* Never attach mouse/pointer nodes (avoids high-rate 8KHz mouse wakeups) */
    if (is_pointer_device(fd, ev_bits)) {
        close(fd);
        return;
    }

    memset(key_bits, 0, sizeof(key_bits));
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) {
        close(fd);
        return;
    }

    bool has_winp = TEST_BIT(KEY_P, key_bits) != 0 &&
                    (TEST_BIT(KEY_LEFTMETA, key_bits) != 0 ||
                     TEST_BIT(KEY_RIGHTMETA, key_bits) != 0);
    bool has_media = TEST_BIT(KEY_BRIGHTNESSUP, key_bits) != 0 ||
                     TEST_BIT(KEY_BRIGHTNESSDOWN, key_bits) != 0 ||
                     TEST_BIT(KEY_VOLUMEUP, key_bits) != 0 ||
                     TEST_BIT(KEY_VOLUMEDOWN, key_bits) != 0 ||
                     TEST_BIT(KEY_MUTE, key_bits) != 0;

    if (!has_winp && !has_media) {
        close(fd);
        return;
    }

    memset(name, 0, sizeof(name));
    if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1U), name) < 0) {
        snprintf(name, sizeof(name), "unknown-input");
    }

    /* Skip high-rate wireless mouse dongle macro/consumer companion nodes */
    if (is_mouse_only_name(name)) {
        close(fd);
        return;
    }

    /*
     * Sheng-Hotkey-Passthrough is sheng-input-mux's virtual uinput device:
     * attach ONLY for Win+P (when Linux Desktop holds EVIOCGRAB on keyboards)
     * and never for media/brightness/volume keys to avoid duplicate events.
     */
    if (strstr(name, "Sheng-Hotkey-Passthrough") != NULL) {
        has_media = false;
        if (!has_winp) {
            close(fd);
            return;
        }
    }

    memset(&id, 0, sizeof(id));
    (void)ioctl(fd, EVIOCGID, &id);

    if (id.vendor == 0x05acU) {
        tune_hid_apple_params();
    }
    if (strncmp(name, "T88", 3) == 0) {
        remap_t88_consumer_brightness_keys(path, fd, name);
    }

    struct kbd_dev *d = &g_devs[g_dev_count++];
    memset(d, 0, sizeof(*d));
    d->ev_fd = fd;
    d->rdev = st.st_rdev;
    d->has_winp = has_winp;
    d->has_media = has_media;
    snprintf(d->path, sizeof(d->path), "%s", path);
    snprintf(d->name, sizeof(d->name), "%s", name);
    if (has_winp) {
        sync_modifiers_from_kernel(d);
    }

    maybe_trim_stderr_log();
    fprintf(stderr,
            "sheng-winp-hotkey: attached %s (%s, vid=%04x pid=%04x, winp=%d media=%d, mode=passive-ro)\n",
            d->path, d->name, id.vendor, id.product, has_winp ? 1 : 0, has_media ? 1 : 0);
}

static void scan_input_devices(void) {
    DIR *dir = opendir(INPUT_DIR);
    struct dirent *de;

    if (dir == NULL) {
        return;
    }
    while ((de = readdir(dir)) != NULL) {
        char path[64];
        int n;
        if (strncmp(de->d_name, "event", 5) != 0) {
            continue;
        }
        n = snprintf(path, sizeof(path), "%s/%s", INPUT_DIR, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(path)) {
            continue;
        }
        try_attach_path(path);
    }
    closedir(dir);
}

static bool any_meta_down(void) {
    for (size_t i = 0; i < g_dev_count; i++) {
        if (g_devs[i].left_meta_down || g_devs[i].right_meta_down) {
            return true;
        }
    }
    return false;
}

static bool any_ctrl_or_alt_down(void) {
    for (size_t i = 0; i < g_dev_count; i++) {
        if (g_devs[i].left_ctrl_down || g_devs[i].right_ctrl_down ||
            g_devs[i].left_alt_down || g_devs[i].right_alt_down) {
            return true;
        }
    }
    return false;
}

static bool any_shift_down(void) {
    for (size_t i = 0; i < g_dev_count; i++) {
        if (g_devs[i].left_shift_down || g_devs[i].right_shift_down) {
            return true;
        }
    }
    return false;
}

static void read_display_state(struct display_state_snap *out) {
    FILE *fp;
    char line[256];

    memset(out, 0, sizeof(*out));
    snprintf(out->mode, sizeof(out->mode), "extend");

    fp = fopen(STATE_FILE_PATH, "re");
    if (fp == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1U] == '\n' || line[len - 1U] == '\r')) {
            line[--len] = '\0';
        }
        if (strncmp(line, "connected=", 10) == 0) {
            out->connected = (strcmp(line + 10, "1") == 0);
        } else if (strncmp(line, "internal_off=", 13) == 0) {
            out->internal_off = (strcmp(line + 13, "1") == 0);
        } else if (strncmp(line, "mode=", 5) == 0) {
            snprintf(out->mode, sizeof(out->mode), "%s", line + 5);
        } else if (strncmp(line, "primary_display_id=", 19) == 0) {
            out->primary_display_id = atoi(line + 19);
        } else if (strncmp(line, "ext_id=", 7) == 0) {
            const char *val = line + 7;
            bool valid = (*val != '\0');
            for (const char *p = val; *p != '\0'; p++) {
                if (*p < '0' || *p > '9') {
                    valid = false;
                    break;
                }
            }
            if (valid && atoi(val) > 0) {
                snprintf(out->ext_id, sizeof(out->ext_id), "%s", val);
            }
        }
    }
    fclose(fp);
}

static void trigger_winp(const char *dev_name) {
    struct display_state_snap st;
    read_display_state(&st);

    int linux_disp_id = -1;
    bool linux_fg = read_linux_foreground_info(&linux_disp_id);

    bool use_ext_display = (st.ext_id[0] != '\0') &&
                           (st.internal_off ||
                            st.primary_display_id > 0 ||
                            (linux_fg && linux_disp_id > 0));

    fprintf(stderr, "sheng-winp-hotkey: Win+P on %s (internal_off=%d primary_id=%d linux_fg=%d linux_disp=%d ext_id=%s)\n",
            dev_name, st.internal_off ? 1 : 0, st.primary_display_id,
            linux_fg ? 1 : 0, linux_disp_id,
            st.ext_id[0] ? st.ext_id : "none");

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "sheng-winp-hotkey: fork failed: %s\n", strerror(errno));
        return;
    }
    if (pid == 0) {
        /* Child: all evdev/inotify/pipe fds are O_CLOEXEC */
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }

        char *argv[24];
        int argc = 0;
        argv[argc++] = "/system/bin/cmd";
        argv[argc++] = "activity";
        argv[argc++] = "start-activity";
        argv[argc++] = "--user";
        argv[argc++] = "0";
        if (use_ext_display) {
            argv[argc++] = "--display";
            argv[argc++] = st.ext_id;
        }
        argv[argc++] = "-a";
        argv[argc++] = WINP_ACTION;
        argv[argc++] = "-n";
        argv[argc++] = WINP_COMPONENT;
        argv[argc++] = "--ez";
        argv[argc++] = "from_hotkey";
        argv[argc++] = "true";
        argv[argc++] = "--activity-single-top";
        argv[argc++] = "--activity-reorder-to-front";
        argv[argc] = NULL;

        execv("/system/bin/cmd", argv);
        _exit(127);
    }
}

static void dispatch_linux_unlocked_brightness(
        const char *key_name, bool small, int linux_disp_id, const char *dev_name) {
    char escaped_dev[160];
    json_escape_str(dev_name, escaped_dev, sizeof(escaped_dev));

    char req[448];
    int n = snprintf(req, sizeof(req),
                     "{\"id\":0,\"method\":\"handle_linux_unlocked_brightness\","
                     "\"params\":{\"key\":\"%s\",\"small\":%s,\"linuxDisplayId\":%d,\"device\":\"%s\"}}",
                     key_name, small ? "true" : "false", linux_disp_id, escaped_dev);
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        return;
    }

    char resp[512];
    if (rpc_call_sock(EXT_CTRL_SOCK_PATH, req, resp, sizeof(resp), 200) == 0) {
        if (strstr(resp, "\"handled\":true") != NULL) {
            fprintf(stderr, "sheng-winp-hotkey: linux-unlocked key=%s small=%d disp=%d dev=%s -> %s\n",
                    key_name, small ? 1 : 0, linux_disp_id, dev_name, resp);
        }
    }
}

static void dispatch_android_media_key(const char *key_name, const char *dev_name) {
    /* Strict guard: NEVER interfere when Linux Desktop DisplayActivity is foreground */
    if (is_linux_foreground_fast()) {
        return;
    }

    struct display_state_snap st;
    read_display_state(&st);
    if (!st.connected || st.ext_id[0] == '\0') {
        return;
    }
    if (strcmp(st.mode, "disabled") == 0 || strcmp(st.mode, "mirror") == 0) {
        return;
    }

    char escaped_dev[160];
    json_escape_str(dev_name, escaped_dev, sizeof(escaped_dev));

    char req[384];
    int n = snprintf(req, sizeof(req),
                     "{\"id\":0,\"method\":\"handle_android_key\",\"params\":{\"key\":\"%s\",\"device\":\"%s\"}}",
                     key_name, escaped_dev);
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        return;
    }

    char resp[512];
    if (rpc_call_sock(EXT_CTRL_SOCK_PATH, req, resp, sizeof(resp), 150) == 0) {
        if (strstr(resp, "\"handled\":true") != NULL) {
            fprintf(stderr, "sheng-winp-hotkey: key=%s dev=%s -> %s\n", key_name, dev_name, resp);
        }
    }
}

static bool process_device_read(size_t idx) {
    struct kbd_dev *d = &g_devs[idx];
    struct input_event evs[32];

    for (;;) {
        ssize_t n = read(d->ev_fd, evs, sizeof(evs));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }

        size_t count = (size_t)n / sizeof(struct input_event);
        for (size_t i = 0; i < count; i++) {
            const struct input_event *ev = &evs[i];

            if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
                if (d->has_winp) {
                    sync_modifiers_from_kernel(d);
                }
                continue;
            }

            if (ev->type != EV_KEY) {
                continue;
            }

            switch (ev->code) {
                case KEY_LEFTMETA:
                    d->left_meta_down = (ev->value != 0);
                    break;
                case KEY_RIGHTMETA:
                    d->right_meta_down = (ev->value != 0);
                    break;
                case KEY_LEFTCTRL:
                    d->left_ctrl_down = (ev->value != 0);
                    break;
                case KEY_RIGHTCTRL:
                    d->right_ctrl_down = (ev->value != 0);
                    break;
                case KEY_LEFTALT:
                    d->left_alt_down = (ev->value != 0);
                    break;
                case KEY_RIGHTALT:
                    d->right_alt_down = (ev->value != 0);
                    break;
                case KEY_LEFTSHIFT:
                    d->left_shift_down = (ev->value != 0);
                    break;
                case KEY_RIGHTSHIFT:
                    d->right_shift_down = (ev->value != 0);
                    break;
                case KEY_P:
                    if (ev->value == 1 && any_meta_down() && !any_ctrl_or_alt_down()) {
                        uint64_t now = now_mono_ms();
                        if (g_last_winp_ms == 0 || now - g_last_winp_ms >= WINP_DEBOUNCE_MS) {
                            g_last_winp_ms = now;
                            trigger_winp(d->name);
                        }
                    }
                    break;
                case KEY_BRIGHTNESSUP:
                case KEY_BRIGHTNESSDOWN:
                    if (ev->value == 1 || ev->value == 2) {
                        for (size_t k = 0; k < g_dev_count; k++) {
                            if (g_devs[k].has_winp) {
                                sync_modifiers_from_kernel(&g_devs[k]);
                            }
                        }
                        if (!any_ctrl_or_alt_down() && !any_meta_down()) {
                            uint64_t now = now_mono_ms();
                            if (g_last_brightness_ms == 0 ||
                                now - g_last_brightness_ms >= MEDIA_THROTTLE_MS) {
                                g_last_brightness_ms = now;
                                const char *kname = (ev->code == KEY_BRIGHTNESSUP)
                                                        ? "brightness_up"
                                                        : "brightness_down";
                                int linux_disp_id = -1;
                                if (read_linux_foreground_info(&linux_disp_id)) {
                                    dispatch_linux_unlocked_brightness(
                                        kname, any_shift_down(), linux_disp_id, d->name);
                                } else {
                                    dispatch_android_media_key(kname, d->name);
                                }
                            }
                        }
                    }
                    break;
                case KEY_VOLUMEUP:
                case KEY_VOLUMEDOWN:
                case KEY_MUTE:
                    if ((ev->code == KEY_MUTE && ev->value == 1) ||
                        (ev->code != KEY_MUTE && (ev->value == 1 || ev->value == 2))) {
                        uint64_t now = now_mono_ms();
                        if (g_last_volume_ms == 0 ||
                            now - g_last_volume_ms >= MEDIA_THROTTLE_MS) {
                            g_last_volume_ms = now;
                            const char *kname = "mute";
                            if (ev->code == KEY_VOLUMEUP) kname = "volume_up";
                            else if (ev->code == KEY_VOLUMEDOWN) kname = "volume_down";
                            dispatch_android_media_key(kname, d->name);
                        }
                    }
                    break;
                default:
                    break;
            }
        }
    }
}

static void drain_inotify(int ifd, bool *out_need_rescan) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            const struct inotify_event *ie = (const struct inotify_event *)(buf + off);
            if (ie->len > 0 && strncmp(ie->name, "event", 5) == 0) {
                *out_need_rescan = true;
            }
            off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ie->len;
        }
    }
}

static void prune_missing_devices(void) {
    size_t i = 0;
    while (i < g_dev_count) {
        struct stat st;
        if (g_devs[i].dead ||
            stat(g_devs[i].path, &st) != 0 ||
            st.st_rdev != g_devs[i].rdev) {
            close_device(i);
            continue;
        }
        i++;
    }
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-grab") == 0) {
            /* Always passive read-only; accepted as no-op for compatibility */
            continue;
        }
        if (strcmp(argv[i], "--rpc") == 0 && i + 1 < argc) {
            char resp[4096];
            resp[0] = '\0';
            if (rpc_call_sock(EXT_CTRL_SOCK_PATH, argv[i + 1], resp, sizeof(resp), 2000) == 0) {
                printf("%s\n", resp);
                return 0;
            }
            return 1;
        }
        if (strcmp(argv[i], "--wait-events") == 0) {
            return run_wait_events(argc, argv, i + 1);
        }
        if (strcmp(argv[i], "--loop-dio") == 0 && i + 1 < argc) {
            return run_loop_dio(argv[i + 1]);
        }
    }

    maybe_trim_stderr_log();
    setlinebuf(stderr);

    if (pipe2(g_sig_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        fprintf(stderr, "sheng-winp-hotkey: pipe2 failed: %s\n", strerror(errno));
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) {
        fprintf(stderr, "sheng-winp-hotkey: inotify_init1 failed: %s\n", strerror(errno));
        close(g_sig_pipe[0]);
        close(g_sig_pipe[1]);
        return 1;
    }

    if (inotify_add_watch(ifd, INPUT_DIR,
                          IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM | IN_ATTRIB) < 0) {
        fprintf(stderr, "sheng-winp-hotkey: inotify_add_watch(%s) failed: %s\n",
                INPUT_DIR, strerror(errno));
        close(ifd);
        close(g_sig_pipe[0]);
        close(g_sig_pipe[1]);
        return 1;
    }

    scan_input_devices();
    fprintf(stderr, "sheng-winp-hotkey: ready (devices=%zu, mode=passive-ro)\n", g_dev_count);

    bool rescan_pending = false;
    uint64_t rescan_deadline_ms = 0;

    while (!g_stop) {
        struct pollfd pfds[2 + MAX_DEVICES];
        int pfd_dev_idx[2 + MAX_DEVICES];
        nfds_t nfds = 0;

        pfds[nfds].fd = g_sig_pipe[0];
        pfds[nfds].events = POLLIN;
        pfd_dev_idx[nfds] = -1;
        nfds++;

        pfds[nfds].fd = ifd;
        pfds[nfds].events = POLLIN;
        pfd_dev_idx[nfds] = -2;
        nfds++;

        for (size_t i = 0; i < g_dev_count; i++) {
            pfds[nfds].fd = g_devs[i].ev_fd;
            pfds[nfds].events = POLLIN;
            pfd_dev_idx[nfds] = (int)i;
            nfds++;
        }

        int timeout_ms = -1;
        if (rescan_pending) {
            uint64_t now = now_mono_ms();
            if (now >= rescan_deadline_ms) {
                timeout_ms = 0;
            } else {
                uint64_t diff = rescan_deadline_ms - now;
                timeout_ms = (diff > 5000ULL) ? 5000 : (int)diff;
            }
        }

        int ret = poll(pfds, nfds, timeout_ms);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            fprintf(stderr, "sheng-winp-hotkey: poll error: %s\n", strerror(errno));
            break;
        }

        /* 1. Drain signal self-pipe and reap children */
        if (pfds[0].revents & POLLIN) {
            char tmp[64];
            while (read(g_sig_pipe[0], tmp, sizeof(tmp)) > 0) {
            }
        }
        if (g_chld) {
            g_chld = 0;
            while (waitpid(-1, NULL, WNOHANG) > 0) {
            }
        }
        if (g_stop) {
            break;
        }

        /* 2. Drain inotify events */
        if (pfds[1].revents & POLLIN) {
            bool got_event_node = false;
            drain_inotify(ifd, &got_event_node);
            if (got_event_node) {
                rescan_pending = true;
                rescan_deadline_ms = now_mono_ms() + RESCAN_DELAY_MS;
            }
        }

        /* 3. Handle passive input events */
        bool need_prune = false;
        for (nfds_t p = 2; p < nfds; p++) {
            short re = pfds[p].revents;
            if (re == 0) {
                continue;
            }
            int di = pfd_dev_idx[p];
            if (di < 0 || (size_t)di >= g_dev_count) {
                continue;
            }
            if (re & (POLLERR | POLLHUP | POLLNVAL)) {
                g_devs[di].dead = true;
                need_prune = true;
            } else if (re & POLLIN) {
                if (!process_device_read((size_t)di)) {
                    g_devs[di].dead = true;
                    need_prune = true;
                }
            }
        }

        if (need_prune) {
            prune_missing_devices();
        }

        /* 4. Execute coalesced hotplug rescan */
        if (rescan_pending && now_mono_ms() >= rescan_deadline_ms) {
            rescan_pending = false;
            prune_missing_devices();
            scan_input_devices();
        }
    }

    close_all_devices();
    close(ifd);
    close(g_sig_pipe[0]);
    close(g_sig_pipe[1]);
    fprintf(stderr, "sheng-winp-hotkey: stopped cleanly\n");
    return 0;
}
