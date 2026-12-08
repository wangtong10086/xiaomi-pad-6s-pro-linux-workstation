#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "sheng_kbd_midevauth.h"

#define NANODEV_DEV_PATH "/dev/nanodev0"
#define NANODEV_SLEEP_PATH "/sys/devices/virtual/nanodev/nanodev0/_sleep803x"
#define NANODEV_RESET_PATH "/sys/devices/virtual/nanodev/nanodev0/_reset8030"
#define NANODEV_VERSION176_PATH "/sys/devices/virtual/nanodev/nanodev0/_version176x"
#define NANODEV_DEBUGLEVEL_PATH "/sys/devices/virtual/nanodev/nanodev0/_debuglevel"
#define BACKLIGHT_BRIGHTNESS_PATH "/sys/class/backlight/panel0-backlight/brightness"
#define BACKLIGHT_POWER_PATH "/sys/class/backlight/panel0-backlight/bl_power"
#define CGROUP_PROCS_PATH "/sys/fs/cgroup/cgroup.procs"
#define PROC_INTERRUPTS_PATH "/proc/interrupts"
#define DEFAULT_LOCK_FILE "/data/adb/sheng_boot/kbd_keepalive.lock"

#define NANODEV_PKT_LEN 66U
#define POLL_SCREEN_ON_MS 1000U
#define POLL_SCREEN_OFF_MS 1000U
#define SCREEN_ON_SETTLE_MS 350U
#define PING_REPLY_WAIT_MS 60U
#define PROBE_CMD_GAP_MS 40U
#define A2_PROBE_TIMEOUT_MS 650U
#define DEFAULT_INTERVAL_MS 12000U
#define DEFAULT_ACTIVE_WINDOW_MS 240000U
#define DEFAULT_DEBUGLEVEL 2
#define WAKEUP_DEBOUNCE_MS 1500U
#define SELF_TX_QUIET_MS 350U
#define KEEPALIVE_REPLY_TIMEOUT_MS 1200U
#define BUSY_RETRY_DELAY_MS 150U
#define STABLE_CONNECTED_RESET_MS 5000U
#define DISCONNECT_CONFIRM_MS 1200U
#define STAGE1_SLEEP_WAIT_MS 80U
#define STAGE1_VERIFY_WAIT_MS 800U
#define STAGE2_RESET_WAIT_MS 1500U
#define STAGE2_VERIFY_WAIT_MS 1000U
#define MAX_RECOVERY_ATTEMPTS 2
#define MAX_INPUT_FDS 12
#define READER_STOP_TIMEOUT_MS 500U
#define AUTH_REPLY_TIMEOUT_MS 600U
#define AUTH_SETTLE_MS 120U
#define AUTH_STEP_RETRY_BACKOFF_MS 150U
#define AUTH_MAX_ATTEMPTS 3
#define AUTH_RETRY_INTERVAL_MS 5000U
#define AUTH_MAX_RETRIES 5
#define WAKEUP_NO_HID_GRACE_MS 2000U

/*
 * Exact 66-byte Nanosic 8030 packets verified from nanosic_driver.ko and
 * HyperOS IICCommandMaker (after stripping the 2-byte AA 42 socket prefix).
 * Checksum at byte [9] = sum(bytes [2..8]) & 0xFF.
 */
static const uint8_t PKT_SCREEN_ON[NANODEV_PKT_LEN] = {
    0x32, 0x00, 0x4e, 0x31, 0x80, 0x38, 0x25, 0x01, 0x01, 0x5e,
};

static const uint8_t PKT_CHECK_MCU_STATUS[NANODEV_PKT_LEN] = {
    0x32, 0x00, 0x4e, 0x31, 0x80, 0x38, 0xa1, 0x01, 0x01, 0xda,
};

static const uint8_t PKT_READ_KB_STATUS[NANODEV_PKT_LEN] = {
    0x32, 0x00, 0x4e, 0x31, 0x80, 0x38, 0x52, 0x01, 0x01, 0x8b,
};

enum a2_state {
    A2_NONE = 0,
    A2_CONNECTED_OK,
    A2_PHYSICALLY_DETACHED,
    A2_POGOPIN_ERR,
    A2_OCP_FAULT,
    A2_TRX_ERR,
    A2_UNHEALTHY,
};

enum input_role {
    INPUT_ROLE_ACTIVITY = 0,
    INPUT_ROLE_WAKEUP,
    INPUT_ROLE_SCREEN_HINT,
};

struct input_watch {
    int fd;
    enum input_role role;
};

struct nanodev_events {
    uint64_t a2_seq;
    uint64_t a2_ms;
    enum a2_state a2_state;
    uint8_t a2_key_s;
    uint8_t a2_ocp_f;

    bool kbd_sleeping;
    uint64_t sleep_seq;
    uint64_t wake_seq;
    uint64_t wake_ms;
    bool unsolicited_wake;

    uint64_t pwr_on_seq;
    uint64_t pwr_off_seq;
    uint64_t pwr_on_ms;

    bool fw_reset_pending;
    bool reinit_req_pending;
    bool reauth_req_pending;

    bool kb_disabled_pending;
    uint64_t kb_status_seq;
    uint8_t kb_status_val;

    uint64_t auth_r1_seq;
    uint8_t auth_r1_buf[NANODEV_PKT_LEN];
    size_t auth_r1_len;

    uint64_t auth_r2_seq;
    uint8_t auth_r2_buf[NANODEV_PKT_LEN];
    size_t auth_r2_len;

    uint64_t auth_r3_seq;
    uint8_t auth_r3_buf[NANODEV_PKT_LEN];
    size_t auth_r3_len;

    uint64_t f0_ok_seq;
    uint64_t f0_ok_ms;
    uint8_t f0_ok_cmd;

    bool f0_disconn_pending;
    uint8_t f0_disconn_cmd;

    bool f0_busy_pending;
    uint8_t f0_busy_cmd;

    bool reader_io_err;
};

struct irq_tracker {
    int wakeup_irq_num;
    int io_irq_num;
    char wakeup_path[64];
    char io_path[64];
    bool resolved;
};

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_usr1_requested = 0;
static volatile sig_atomic_t g_reader_stop = 0;
static volatile sig_atomic_t g_reader_exited = 0;
static int g_wake_efd = -1;

static pthread_mutex_t g_evt_mu = PTHREAD_MUTEX_INITIALIZER;
static struct nanodev_events g_evt;

static int g_dev_fd = -1;
static bool g_reader_running = false;
static pthread_t g_reader_tid;

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void notify_main_loop(void) {
    if (g_wake_efd >= 0) {
        uint64_t one = 1;
        ssize_t n = write(g_wake_efd, &one, sizeof(one));
        (void)n;
    }
}

static void handle_signal(int sig) {
    if (sig == SIGUSR1) {
        g_usr1_requested = 1;
        notify_main_loop();
    } else if (sig == SIGTERM || sig == SIGINT) {
        g_stop = 1;
        notify_main_loop();
    }
}

static void handle_sigusr2(int sig) {
    (void)sig;
}

static const char *a2_state_name(enum a2_state st) {
    switch (st) {
        case A2_CONNECTED_OK:
            return "CONNECTED_OK";
        case A2_PHYSICALLY_DETACHED:
            return "PHYSICALLY_DETACHED";
        case A2_POGOPIN_ERR:
            return "POGOPIN_ERR";
        case A2_OCP_FAULT:
            return "OCP_FAULT";
        case A2_TRX_ERR:
            return "TRX_ERR";
        case A2_UNHEALTHY:
            return "UNHEALTHY";
        default:
            return "NONE";
    }
}

static void sleep_ms(uint64_t ms, bool wake_on_usr1) {
    struct timespec req;
    struct timespec rem;

    if (ms == 0 || g_stop || (wake_on_usr1 && g_usr1_requested)) {
        return;
    }
    req.tv_sec = (time_t)(ms / 1000ULL);
    req.tv_nsec = (long)((ms % 1000ULL) * 1000000ULL);
    while (!g_stop && !(wake_on_usr1 && g_usr1_requested) &&
           nanosleep(&req, &rem) == -1 && errno == EINTR) {
        req = rem;
    }
}

static ssize_t read_text_file(const char *path, char *buf, size_t cap) {
    int fd;
    size_t total = 0;

    if (cap == 0) {
        return -1;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    while (total < cap - 1U) {
        ssize_t n = read(fd, buf + total, cap - 1U - total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved_errno = errno;
            close(fd);
            errno = saved_errno;
            return -1;
        }
        if (n == 0) {
            break;
        }
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    return (ssize_t)total;
}

static bool write_text_file(const char *path, const char *str) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    size_t len;
    size_t off = 0;

    if (fd < 0) {
        return false;
    }
    len = strlen(str);
    while (off < len) {
        ssize_t n = write(fd, str + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved_errno = errno;
            close(fd);
            errno = saved_errno;
            return false;
        }
        if (n == 0) {
            close(fd);
            errno = EIO;
            return false;
        }
        off += (size_t)n;
    }
    close(fd);
    return true;
}

static bool parse_long_str(const char *s, long *out) {
    char *end = NULL;
    long val;

    while (*s != '\0' && isspace((unsigned char)*s)) {
        s++;
    }
    if (*s == '\0') {
        return false;
    }
    errno = 0;
    val = strtol(s, &end, 10);
    if (errno != 0 || end == s) {
        return false;
    }
    *out = val;
    return true;
}

static bool is_external_display_on(void) {
    DIR *dir = opendir("/sys/class/drm");
    if (dir == NULL) {
        return false;
    }
    struct dirent *ent;
    bool on = false;
    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "card", 4) != 0) {
            continue;
        }
        if (strstr(ent->d_name, "-DP-") == NULL &&
            strstr(ent->d_name, "-HDMI-") == NULL) {
            continue;
        }
        char path[256];
        char buf[64];
        snprintf(path, sizeof(path), "/sys/class/drm/%s/status", ent->d_name);
        if (read_text_file(path, buf, sizeof(buf)) <= 0 ||
            strncmp(buf, "connected", 9) != 0) {
            continue;
        }
        snprintf(path, sizeof(path), "/sys/class/drm/%s/enabled", ent->d_name);
        if (read_text_file(path, buf, sizeof(buf)) <= 0 ||
            strncmp(buf, "enabled", 7) != 0) {
            continue;
        }
        snprintf(path, sizeof(path), "/sys/class/drm/%s/dpms", ent->d_name);
        if (read_text_file(path, buf, sizeof(buf)) > 0 &&
            strncmp(buf, "On", 2) == 0) {
            on = true;
            break;
        }
    }
    closedir(dir);
    return on;
}

static bool is_screen_on(void) {
    char buf[64];
    long brightness = 0;
    long bl_power = 0;

    if (read_text_file(BACKLIGHT_BRIGHTNESS_PATH, buf, sizeof(buf)) > 0 &&
        parse_long_str(buf, &brightness) && brightness > 0) {
        if (read_text_file(BACKLIGHT_POWER_PATH, buf, sizeof(buf)) <= 0 ||
            !parse_long_str(buf, &bl_power) || bl_power == 0) {
            return true;
        }
    }
    /* In external_only mode, panel0-backlight is 0 while DP-1 is actively ON. */
    return is_external_display_on();
}

static bool read_version176x_connected(void) {
    char buf[512];
    if (read_text_file(NANODEV_VERSION176_PATH, buf, sizeof(buf)) <= 0) {
        return false;
    }
    return strstr(buf, "Connected=[1]") != NULL &&
           strstr(buf, "Power=[1]") != NULL &&
           strstr(buf, "POGOPIN=[OK]") != NULL;
}

static bool parse_comma_uint64_sum(const char *s, uint64_t *out_sum) {
    uint64_t sum = 0;
    bool got_any = false;
    const char *p = s;

    while (*p != '\0') {
        char *end = NULL;
        unsigned long long val;

        while (*p != '\0' && (*p == ',' || isspace((unsigned char)*p))) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (!isdigit((unsigned char)*p)) {
            return false;
        }
        errno = 0;
        val = strtoull(p, &end, 10);
        if (errno != 0 || end == p) {
            return false;
        }
        sum += (uint64_t)val;
        got_any = true;
        p = end;
    }
    if (!got_any) {
        return false;
    }
    *out_sum = sum;
    return true;
}

static bool resolve_nanosic_irq_numbers(struct irq_tracker *tr) {
    FILE *fp;
    char line[1024];

    tr->wakeup_irq_num = -1;
    tr->io_irq_num = -1;
    tr->wakeup_path[0] = '\0';
    tr->io_path[0] = '\0';
    tr->resolved = false;

    fp = fopen(PROC_INTERRUPTS_PATH, "re");
    if (fp == NULL) {
        return false;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        const char *colon = strchr(line, ':');
        long irq_num = -1;

        if (colon == NULL) {
            continue;
        }
        if (strstr(line, "8030_io_wakeup") != NULL) {
            if (parse_long_str(line, &irq_num) && irq_num >= 0 && irq_num < 100000) {
                tr->wakeup_irq_num = (int)irq_num;
                snprintf(tr->wakeup_path, sizeof(tr->wakeup_path),
                         "/sys/kernel/irq/%d/per_cpu_count", tr->wakeup_irq_num);
            }
        } else if (strstr(line, "8030_io_irq") != NULL) {
            if (parse_long_str(line, &irq_num) && irq_num >= 0 && irq_num < 100000) {
                tr->io_irq_num = (int)irq_num;
                snprintf(tr->io_path, sizeof(tr->io_path),
                         "/sys/kernel/irq/%d/per_cpu_count", tr->io_irq_num);
            }
        }
    }
    fclose(fp);

    if (tr->wakeup_irq_num >= 0 && tr->io_irq_num >= 0 &&
        access(tr->wakeup_path, R_OK) == 0 && access(tr->io_path, R_OK) == 0) {
        tr->resolved = true;
    }
    return tr->resolved;
}

static bool read_nanosic_irqs_fast(struct irq_tracker *tr, uint64_t *wakeup_irqs,
                                   uint64_t *io_irqs) {
    char buf[128];

    if (!tr->resolved) {
        if (!resolve_nanosic_irq_numbers(tr)) {
            return false;
        }
    }
    if (read_text_file(tr->wakeup_path, buf, sizeof(buf)) <= 0 ||
        !parse_comma_uint64_sum(buf, wakeup_irqs)) {
        tr->resolved = false;
        return false;
    }
    if (read_text_file(tr->io_path, buf, sizeof(buf)) <= 0 ||
        !parse_comma_uint64_sum(buf, io_irqs)) {
        tr->resolved = false;
        return false;
    }
    return true;
}

static enum a2_state classify_a2_frame(uint8_t key_s, uint8_t ocp_f) {
    if (ocp_f == 1U) {
        return A2_OCP_FAULT;
    }
    if (ocp_f != 0U) {
        return A2_UNHEALTHY;
    }
    if ((key_s & 0x63U) == 0x23U) {
        return A2_CONNECTED_OK;
    }
    if ((key_s & 0x63U) == 0x43U) {
        return A2_POGOPIN_ERR;
    }
    if (key_s == 0x00U) {
        return A2_PHYSICALLY_DETACHED;
    }
    if ((key_s & 0x03U) == 0x01U) {
        return A2_TRX_ERR;
    }
    return A2_UNHEALTHY;
}

static void handle_nanodev_frame(const uint8_t *pkt, size_t len) {
    uint8_t report_id;
    uint8_t proto;
    uint8_t dst;
    uint8_t cmd;
    uint64_t t_ms;
    bool wake_main = false;

    if (len < 7U) {
        return;
    }

    report_id = pkt[0];
    proto = pkt[1];
    dst = pkt[3];
    cmd = pkt[4];

    if (report_id != 0x22U && report_id != 0x23U &&
        report_id != 0x24U && report_id != 0x26U) {
        return;
    }
    if (proto != 0x31U || dst != 0x80U) {
        return;
    }

    t_ms = now_ms();

    pthread_mutex_lock(&g_evt_mu);

    switch (cmd) {
        case 0xA2U:
            if (len >= 19U &&
                (report_id == 0x23U || report_id == 0x24U || report_id == 0x26U) &&
                pkt[7] == 0x00U) {
                uint8_t key_s = pkt[9];
                uint8_t ocp_f = pkt[18];
                enum a2_state st = classify_a2_frame(key_s, ocp_f);
                g_evt.a2_seq++;
                g_evt.a2_ms = t_ms;
                g_evt.a2_state = st;
                g_evt.a2_key_s = key_s;
                g_evt.a2_ocp_f = ocp_f;
                wake_main = true;
            }
            break;

        case 0x28U:
            if (pkt[5] == 0x01U) {
                if (pkt[6] == 0x00U) {
                    g_evt.kbd_sleeping = true;
                    g_evt.sleep_seq++;
                    wake_main = true;
                } else if (pkt[6] == 0x01U) {
                    if (g_evt.kbd_sleeping) {
                        g_evt.unsolicited_wake = true;
                    }
                    g_evt.kbd_sleeping = false;
                    g_evt.wake_seq++;
                    g_evt.wake_ms = t_ms;
                    wake_main = true;
                }
            }
            break;

        case 0x25U:
            if (pkt[5] == 0x01U) {
                if (pkt[6] == 0x01U) {
                    g_evt.pwr_on_seq++;
                    g_evt.pwr_on_ms = t_ms;
                    wake_main = true;
                } else if (pkt[6] == 0x00U) {
                    g_evt.pwr_off_seq++;
                    wake_main = true;
                }
            }
            break;

        case 0x20U:
            if (pkt[5] == 0x01U && pkt[6] == 0x36U) {
                g_evt.fw_reset_pending = true;
                wake_main = true;
            }
            break;

        case 0x22U:
            if (pkt[5] >= 0x01U) {
                g_evt.kb_status_seq++;
                g_evt.kb_status_val = pkt[6];
                if (pkt[6] == 0x00U) {
                    g_evt.kb_disabled_pending = true;
                    wake_main = true;
                }
            }
            break;

        case 0x24U:
            if (pkt[6] == 0x00U || pkt[6] == 0x01U) {
                g_evt.reinit_req_pending = true;
                wake_main = true;
            } else if (pkt[6] == 0x64U) {
                g_evt.reauth_req_pending = true;
                wake_main = true;
            }
            break;

        case 0x31U:
            if (pkt[2] == 0x38U) {
                size_t copy_len = len > NANODEV_PKT_LEN ? NANODEV_PKT_LEN : len;
                memset(g_evt.auth_r1_buf, 0, sizeof(g_evt.auth_r1_buf));
                memcpy(g_evt.auth_r1_buf, pkt, copy_len);
                g_evt.auth_r1_len = copy_len;
                g_evt.auth_r1_seq++;
                wake_main = true;
            }
            break;

        case 0x32U:
            if (pkt[2] == 0x38U) {
                size_t copy_len = len > NANODEV_PKT_LEN ? NANODEV_PKT_LEN : len;
                memset(g_evt.auth_r2_buf, 0, sizeof(g_evt.auth_r2_buf));
                memcpy(g_evt.auth_r2_buf, pkt, copy_len);
                g_evt.auth_r2_len = copy_len;
                g_evt.auth_r2_seq++;
                wake_main = true;
            }
            break;

        case 0x33U:
            if (pkt[2] == 0x38U) {
                size_t copy_len = len > NANODEV_PKT_LEN ? NANODEV_PKT_LEN : len;
                memset(g_evt.auth_r3_buf, 0, sizeof(g_evt.auth_r3_buf));
                memcpy(g_evt.auth_r3_buf, pkt, copy_len);
                g_evt.auth_r3_len = copy_len;
                g_evt.auth_r3_seq++;
                wake_main = true;
            }
            break;

        case 0xF0U:
            if (len >= 8U) {
                uint8_t echoed_cmd = pkt[6];
                uint8_t status = pkt[7];
                if (status == 0x00U) {
                    g_evt.f0_ok_seq++;
                    g_evt.f0_ok_ms = t_ms;
                    g_evt.f0_ok_cmd = echoed_cmd;
                    wake_main = true;
                } else if (status == 0x02U) {
                    g_evt.f0_disconn_pending = true;
                    g_evt.f0_disconn_cmd = echoed_cmd;
                    wake_main = true;
                } else if (status == 0x03U) {
                    g_evt.f0_busy_pending = true;
                    g_evt.f0_busy_cmd = echoed_cmd;
                    wake_main = true;
                }
            }
            break;

        default:
            break;
    }

    pthread_mutex_unlock(&g_evt_mu);

    if (wake_main) {
        notify_main_loop();
    }
}

static void *nanodev_reader_main(void *arg) {
    int fd = (int)(intptr_t)arg;
    sigset_t mask;
    uint8_t buf[NANODEV_PKT_LEN];

    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGUSR1);
    (void)pthread_sigmask(SIG_BLOCK, &mask, NULL);

    while (!g_stop && !g_reader_stop) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            handle_nanodev_frame(buf, (size_t)n);
            continue;
        }
        if (n == 0) {
            if (g_stop || g_reader_stop) {
                break;
            }
            struct timespec ts = {0, 20000000L};
            (void)nanosleep(&ts, NULL);
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN) {
            struct timespec ts = {0, 20000000L};
            (void)nanosleep(&ts, NULL);
            continue;
        }
        if (!g_stop && !g_reader_stop) {
            int saved_errno = errno;
            fprintf(stderr, "sheng-kbd-keepalive: reader read %s failed (errno=%d:%s)\n",
                    NANODEV_DEV_PATH, saved_errno, strerror(saved_errno));
            fflush(stderr);
            pthread_mutex_lock(&g_evt_mu);
            g_evt.reader_io_err = true;
            pthread_mutex_unlock(&g_evt_mu);
            notify_main_loop();
        }
        break;
    }
    g_reader_exited = 1;
    return NULL;
}

static void close_nanodev_and_stop_reader(void) {
    if (g_reader_running) {
        uint64_t deadline = now_ms() + READER_STOP_TIMEOUT_MS;
        g_reader_stop = 1;
        while (!g_reader_exited) {
            (void)pthread_kill(g_reader_tid, SIGUSR2);
            if (now_ms() >= deadline) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: warning: reader thread join timed out, waiting\n");
                fflush(stderr);
                (void)pthread_kill(g_reader_tid, SIGUSR2);
                break;
            }
            struct timespec ts = {0, 10000000L};
            (void)nanosleep(&ts, NULL);
        }
        (void)pthread_join(g_reader_tid, NULL);
        g_reader_running = false;
        g_reader_stop = 0;
        g_reader_exited = 0;
    }
    if (g_dev_fd >= 0) {
        close(g_dev_fd);
        g_dev_fd = -1;
    }
}

static bool ensure_nanodev_open(const char *tag) {
    if (g_dev_fd >= 0 && g_reader_running) {
        return true;
    }
    if (g_dev_fd >= 0 || g_reader_running) {
        close_nanodev_and_stop_reader();
    }

    g_dev_fd = open(NANODEV_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (g_dev_fd < 0) {
        int saved_errno = errno;
        fprintf(stderr, "sheng-kbd-keepalive: %s open %s failed (errno=%d:%s)\n",
                tag, NANODEV_DEV_PATH, saved_errno, strerror(saved_errno));
        fflush(stderr);
        return false;
    }

    pthread_mutex_lock(&g_evt_mu);
    g_evt.reader_io_err = false;
    pthread_mutex_unlock(&g_evt_mu);

    g_reader_stop = 0;
    g_reader_exited = 0;
    int rc = pthread_create(&g_reader_tid, NULL, nanodev_reader_main,
                            (void *)(intptr_t)g_dev_fd);
    if (rc != 0) {
        fprintf(stderr, "sheng-kbd-keepalive: %s pthread_create failed (rc=%d:%s)\n",
                tag, rc, strerror(rc));
        fflush(stderr);
        close(g_dev_fd);
        g_dev_fd = -1;
        return false;
    }
    g_reader_running = true;
    return true;
}

static bool write_nanodev_once(int fd, const uint8_t pkt[NANODEV_PKT_LEN],
                               ssize_t *out_n, int *out_errno) {
    ssize_t n;
    do {
        n = write(fd, pkt, NANODEV_PKT_LEN);
    } while (n < 0 && errno == EINTR && !g_stop);
    *out_n = n;
    *out_errno = errno;
    return n == (ssize_t)NANODEV_PKT_LEN;
}

/*
 * Always re-verifies is_screen_on() immediately before writing to close the
 * kernel keyboard_early_suspend_work vs userspace write race window.
 */
static bool send_nanodev_packet(const uint8_t pkt[NANODEV_PKT_LEN],
                                bool fallback_gpio_wake, const char *tag,
                                uint64_t *last_self_tx_ms) {
    bool was_open = (g_dev_fd >= 0 && g_reader_running);
    ssize_t n = -1;
    int saved_errno = 0;

    if (!is_screen_on()) {
        return false;
    }

    if (ensure_nanodev_open(tag)) {
        if (!is_screen_on()) {
            close_nanodev_and_stop_reader();
            return false;
        }
        if (write_nanodev_once(g_dev_fd, pkt, &n, &saved_errno)) {
            if (last_self_tx_ms != NULL) {
                *last_self_tx_ms = now_ms();
            }
            return true;
        }
        fprintf(stderr, "sheng-kbd-keepalive: %s write %s failed (n=%zd errno=%d:%s)\n",
                tag, NANODEV_DEV_PATH, n, saved_errno, strerror(saved_errno));
        fflush(stderr);
        close_nanodev_and_stop_reader();

        if (was_open && !g_stop && is_screen_on() && ensure_nanodev_open(tag)) {
            if (write_nanodev_once(g_dev_fd, pkt, &n, &saved_errno)) {
                if (last_self_tx_ms != NULL) {
                    *last_self_tx_ms = now_ms();
                }
                return true;
            }
            fprintf(stderr, "sheng-kbd-keepalive: %s retry write %s failed (n=%zd errno=%d:%s)\n",
                    tag, NANODEV_DEV_PATH, n, saved_errno, strerror(saved_errno));
            fflush(stderr);
            close_nanodev_and_stop_reader();
        }
    }

    if (fallback_gpio_wake && is_screen_on()) {
        if (write_text_file(NANODEV_SLEEP_PATH, "1\n")) {
            fprintf(stderr, "sheng-kbd-keepalive: %s fallback wrote 1 to %s\n",
                    tag, NANODEV_SLEEP_PATH);
            fflush(stderr);
            if (last_self_tx_ms != NULL) {
                *last_self_tx_ms = now_ms();
            }
            return true;
        }
    }
    return false;
}

static void drain_eventfd(void) {
    uint64_t val;
    while (g_wake_efd >= 0) {
        ssize_t n = read(g_wake_efd, &val, sizeof(val));
        if (n <= 0) {
            break;
        }
    }
}

static bool wait_for_a2_reply(int epfd, uint64_t prev_a2_seq, uint64_t timeout_ms,
                              enum a2_state *out_state, uint8_t *out_key_s,
                              uint8_t *out_ocp_f, uint64_t *out_seq) {
    uint64_t deadline = now_ms() + timeout_ms;

    while (!g_stop) {
        uint64_t cur_seq;
        enum a2_state cur_st;
        uint8_t cur_key_s;
        uint8_t cur_ocp;
        uint64_t t_ms;
        int wait_ms;
        struct epoll_event evs[4];
        int nfds;

        pthread_mutex_lock(&g_evt_mu);
        cur_seq = g_evt.a2_seq;
        cur_st = g_evt.a2_state;
        cur_key_s = g_evt.a2_key_s;
        cur_ocp = g_evt.a2_ocp_f;
        pthread_mutex_unlock(&g_evt_mu);

        if (cur_seq != prev_a2_seq) {
            if (out_state != NULL) {
                *out_state = cur_st;
            }
            if (out_key_s != NULL) {
                *out_key_s = cur_key_s;
            }
            if (out_ocp_f != NULL) {
                *out_ocp_f = cur_ocp;
            }
            if (out_seq != NULL) {
                *out_seq = cur_seq;
            }
            return true;
        }

        if (!is_screen_on()) {
            return false;
        }

        t_ms = now_ms();
        if (t_ms >= deadline) {
            return false;
        }
        wait_ms = (int)((deadline - t_ms) > 100ULL ? 100ULL : (deadline - t_ms));
        nfds = epoll_wait(epfd, evs, 4, wait_ms);
        if (nfds > 0) {
            for (int i = 0; i < nfds; i++) {
                if (evs[i].data.fd == g_wake_efd) {
                    drain_eventfd();
                } else {
                    struct input_event ie[16];
                    while (read(evs[i].data.fd, ie, sizeof(ie)) > 0) {
                    }
                }
            }
        }
    }
    return false;
}

static bool probe_mcu_status(int epfd, bool send_screen_on_first, const char *tag,
                             uint64_t timeout_ms, enum a2_state *out_state,
                             uint8_t *out_key_s, uint8_t *out_ocp_f,
                             uint64_t *out_a2_seq, uint64_t *last_self_tx_ms) {
    uint64_t prev_seq;

    pthread_mutex_lock(&g_evt_mu);
    prev_seq = g_evt.a2_seq;
    pthread_mutex_unlock(&g_evt_mu);

    if (!is_screen_on()) {
        return false;
    }

    if (send_screen_on_first) {
        if (!send_nanodev_packet(PKT_SCREEN_ON, false, tag, last_self_tx_ms)) {
            return false;
        }
        sleep_ms(PROBE_CMD_GAP_MS, false);
        if (g_stop || !is_screen_on()) {
            return false;
        }
    }

    if (!send_nanodev_packet(PKT_CHECK_MCU_STATUS, false, tag, last_self_tx_ms)) {
        return false;
    }

    return wait_for_a2_reply(epfd, prev_seq, timeout_ms,
                             out_state, out_key_s, out_ocp_f, out_a2_seq);
}

static uint8_t compute_sum_u8(const uint8_t *buf, size_t start, size_t end_excl) {
    uint32_t sum = 0;
    for (size_t i = start; i < end_excl; i++) {
        sum += buf[i];
    }
    return (uint8_t)(sum & 0xFFU);
}

static bool verify_rx_checksum(const uint8_t *pkt, size_t len, size_t sum_idx) {
    if (sum_idx >= len) {
        return false;
    }
    return compute_sum_u8(pkt, 0U, sum_idx) == pkt[sum_idx];
}

static void build_auth_step1_pkt(uint8_t pkt[NANODEV_PKT_LEN]) {
    memset(pkt, 0, NANODEV_PKT_LEN);
    pkt[0] = 0x32U;
    pkt[1] = 0x00U;
    pkt[2] = 0x4FU;
    pkt[3] = 0x31U;
    pkt[4] = 0x80U;
    pkt[5] = 0x38U;
    pkt[6] = 0x31U; /* AUTH_START */
    pkt[7] = 0x06U;
    pkt[8] = 'M';
    pkt[9] = 'I';
    pkt[10] = 'A';
    pkt[11] = 'U';
    pkt[12] = 'T';
    pkt[13] = 'H';
    pkt[14] = compute_sum_u8(pkt, 2U, 14U);
}

static void build_auth_step3_pkt(uint8_t pkt[NANODEV_PKT_LEN],
                                 const uint8_t chosen_meta[4],
                                 const uint8_t challenge[16]) {
    memset(pkt, 0, NANODEV_PKT_LEN);
    pkt[0] = 0x32U;
    pkt[1] = 0x00U;
    pkt[2] = 0x4FU;
    pkt[3] = 0x31U;
    pkt[4] = 0x80U;
    pkt[5] = 0x38U;
    pkt[6] = 0x32U; /* AUTH_STEP3 */
    pkt[7] = 0x14U;
    memcpy(pkt + 8, chosen_meta, 4U);
    memcpy(pkt + 12, challenge, 16U);
    pkt[28] = compute_sum_u8(pkt, 2U, 28U);
}

static void build_auth_step5_pkt(uint8_t pkt[NANODEV_PKT_LEN],
                                 const uint8_t pad_token[16]) {
    memset(pkt, 0, NANODEV_PKT_LEN);
    pkt[0] = 0x32U;
    pkt[1] = 0x00U;
    pkt[2] = 0x4FU;
    pkt[3] = 0x31U;
    pkt[4] = 0x80U;
    pkt[5] = 0x38U;
    pkt[6] = 0x33U; /* AUTH_STEP5_1 */
    pkt[7] = 0x10U;
    memcpy(pkt + 8, pad_token, 16U);
    pkt[24] = compute_sum_u8(pkt, 2U, 24U);
}

static bool wait_for_auth_reply(int epfd, uint8_t cmd, uint64_t prev_seq,
                                uint64_t timeout_ms, uint8_t out_buf[NANODEV_PKT_LEN],
                                size_t *out_len) {
    uint64_t deadline = now_ms() + timeout_ms;

    while (!g_stop) {
        uint64_t cur_seq = 0;
        size_t cur_len = 0;
        bool matched = false;
        uint64_t t_ms;
        int wait_ms;
        struct epoll_event evs[4];
        int nfds;

        pthread_mutex_lock(&g_evt_mu);
        if (cmd == 0x31U) {
            cur_seq = g_evt.auth_r1_seq;
            if (cur_seq != prev_seq) {
                cur_len = g_evt.auth_r1_len;
                memcpy(out_buf, g_evt.auth_r1_buf, NANODEV_PKT_LEN);
                matched = true;
            }
        } else if (cmd == 0x32U) {
            cur_seq = g_evt.auth_r2_seq;
            if (cur_seq != prev_seq) {
                cur_len = g_evt.auth_r2_len;
                memcpy(out_buf, g_evt.auth_r2_buf, NANODEV_PKT_LEN);
                matched = true;
            }
        }
        pthread_mutex_unlock(&g_evt_mu);

        if (matched) {
            *out_len = cur_len;
            return true;
        }

        if (!is_screen_on()) {
            return false;
        }

        t_ms = now_ms();
        if (t_ms >= deadline) {
            return false;
        }
        wait_ms = (int)((deadline - t_ms) > 100ULL ? 100ULL : (deadline - t_ms));
        nfds = epoll_wait(epfd, evs, 4, wait_ms);
        if (nfds > 0) {
            for (int i = 0; i < nfds; i++) {
                if (evs[i].data.fd == g_wake_efd) {
                    drain_eventfd();
                } else {
                    struct input_event ie[16];
                    while (read(evs[i].data.fd, ie, sizeof(ie)) > 0) {
                    }
                }
            }
        }
    }
    return false;
}

/*
 * Native LaunchAfterU mutual MiDevAuth handshake (0x31 -> 0x32 -> 0x33)
 * backed by stock vendor.xiaomi.hardware.midevauth@1.0::IMidevauthService/default.
 * Prevents the ~425s (6x 60.68s 0x24 0x01 0x64 -> 0x22 0x01 0x00) firmware input lockout.
 */
static bool run_midevauth_handshake(int epfd, const char *reason,
                                    uint64_t *last_self_tx_ms) {
    uint8_t tx_pkt[NANODEV_PKT_LEN];
    uint8_t r1[NANODEV_PKT_LEN];
    uint8_t r2[NANODEV_PKT_LEN];
    size_t r1_len = 0;
    size_t r2_len = 0;
    char err_buf[192];

    for (int attempt = 1; attempt <= AUTH_MAX_ATTEMPTS; attempt++) {
        uint64_t prev_r1_seq;
        uint64_t prev_r2_seq;
        uint8_t uid[16];
        uint8_t meta1[4];
        uint8_t meta2[4];
        uint8_t chosen_meta[4];
        uint8_t pad_challenge[16];
        uint8_t kbd_token[16];
        uint8_t kbd_challenge[16];
        uint8_t pad_token[16];
        bool is_online = false;
        bool has_kbd_challenge = false;
        int rc;

        if (g_stop || !is_screen_on()) {
            return false;
        }

        /* Step 1: Send 0x31 ("MIAUTH") -> receive uid[16] + meta1[4] + meta2[4] */
        pthread_mutex_lock(&g_evt_mu);
        prev_r1_seq = g_evt.auth_r1_seq;
        pthread_mutex_unlock(&g_evt_mu);

        build_auth_step1_pkt(tx_pkt);
        if (!send_nanodev_packet(tx_pkt, false, "auth_step1_0x31", last_self_tx_ms)) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step1 write failed\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        if (!wait_for_auth_reply(epfd, 0x31U, prev_r1_seq, AUTH_REPLY_TIMEOUT_MS,
                                 r1, &r1_len)) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step1 0x31 reply timeout\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        if (r1_len < 33U || r1[5] != 0x1AU || !verify_rx_checksum(r1, r1_len, 32U)) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step1 invalid r1 "
                    "(len=%zu payload=0x%02x csum_ok=%d)\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS, r1_len,
                    r1_len > 5U ? (unsigned)r1[5] : 0U,
                    verify_rx_checksum(r1, r1_len, 32U) ? 1 : 0);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        memcpy(uid, r1 + 8, 16U);
        memcpy(meta1, r1 + 24, 4U);
        memcpy(meta2, r1 + 28, 4U);

        /* Step 2: Query IMidevauthService for key selection and 16-byte challenge */
        err_buf[0] = '\0';
        rc = sheng_midevauth_choose_key(uid, meta1, meta2, chosen_meta, &is_online,
                                        err_buf, sizeof(err_buf));
        if (rc != 0) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d choose_key failed (rc=%d: %s) "
                    "meta1=%02x%02x%02x%02x meta2=%02x%02x%02x%02x\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS, rc, err_buf,
                    meta1[0], meta1[1], meta1[2], meta1[3],
                    meta2[0], meta2[1], meta2[2], meta2[3]);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        err_buf[0] = '\0';
        rc = sheng_midevauth_get_challenge(pad_challenge, err_buf, sizeof(err_buf));
        if (rc != 0) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d get_challenge failed (rc=%d: %s)\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS, rc, err_buf);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        /* Step 3: Send 0x32 (chosen_meta[4] + pad_challenge[16]) -> receive kbdToken[16] (+ kbdChallenge[16]) */
        pthread_mutex_lock(&g_evt_mu);
        prev_r2_seq = g_evt.auth_r2_seq;
        pthread_mutex_unlock(&g_evt_mu);

        build_auth_step3_pkt(tx_pkt, chosen_meta, pad_challenge);
        if (!send_nanodev_packet(tx_pkt, false, "auth_step3_0x32", last_self_tx_ms)) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step3 write failed\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        if (!wait_for_auth_reply(epfd, 0x32U, prev_r2_seq, AUTH_REPLY_TIMEOUT_MS,
                                 r2, &r2_len)) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step3 0x32 reply timeout\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        if (r2_len >= 39U && r2[5] == 0x20U && verify_rx_checksum(r2, r2_len, 38U)) {
            memcpy(kbd_token, r2 + 6, 16U);
            memcpy(kbd_challenge, r2 + 22, 16U);
            has_kbd_challenge = true;
        } else if (r2_len >= 23U && r2[5] == 0x10U && verify_rx_checksum(r2, r2_len, 22U)) {
            memcpy(kbd_token, r2 + 6, 16U);
            memset(kbd_challenge, 0, sizeof(kbd_challenge));
            has_kbd_challenge = false;
        } else {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step3 invalid r2 "
                    "(len=%zu payload=0x%02x)\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS, r2_len,
                    r2_len > 5U ? (unsigned)r2[5] : 0U);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        /* Step 4: Verify keyboard token & sign keyboard challenge in QSEE TEE */
        err_buf[0] = '\0';
        rc = sheng_midevauth_verify_and_sign(uid, chosen_meta, pad_challenge,
                                             kbd_token, kbd_challenge,
                                             has_kbd_challenge, pad_token,
                                             err_buf, sizeof(err_buf));
        if (rc != 0) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d verify/sign failed (rc=%d: %s)\n",
                    reason, attempt, AUTH_MAX_ATTEMPTS, rc, err_buf);
            fflush(stderr);
            sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
            continue;
        }

        /* Step 5: Send 0x33 (padToken[16]) to complete mutual auth */
        if (has_kbd_challenge) {
            build_auth_step5_pkt(tx_pkt, pad_token);
            if (!send_nanodev_packet(tx_pkt, false, "auth_step5_0x33", last_self_tx_ms)) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: MiDevAuth(%s) attempt %d/%d step5 write failed\n",
                        reason, attempt, AUTH_MAX_ATTEMPTS);
                fflush(stderr);
                sleep_ms(AUTH_STEP_RETRY_BACKOFF_MS, false);
                continue;
            }
            sleep_ms(80U, false);
        }

        fprintf(stderr,
                "sheng-kbd-keepalive: MiDevAuth(%s) OK (attempt=%d key=%s meta=%02x%02x%02x%02x mode=%s)\n",
                reason, attempt, is_online ? "online" : "offline",
                chosen_meta[0], chosen_meta[1], chosen_meta[2], chosen_meta[3],
                has_kbd_challenge ? "mutual_32B" : "legacy_16B");
        fflush(stderr);
        return true;
    }

    fprintf(stderr,
            "sheng-kbd-keepalive: MiDevAuth(%s) failed after %d attempts\n",
            reason, AUTH_MAX_ATTEMPTS);
    fflush(stderr);
    return false;
}

static void close_input_watches(int epfd, struct input_watch *watches, size_t *count) {
    for (size_t i = 0; i < *count; i++) {
        if (watches[i].fd >= 0) {
            (void)epoll_ctl(epfd, EPOLL_CTL_DEL, watches[i].fd, NULL);
            close(watches[i].fd);
            watches[i].fd = -1;
        }
    }
    *count = 0;
}

static bool classify_input_device_name(const char *name, enum input_role *out_role) {
    if (strcmp(name, "Xiaomi Keyboard") == 0 ||
        strcmp(name, "Xiaomi Mouse") == 0 ||
        strcmp(name, "Xiaomi Touch") == 0 ||
        strcmp(name, "Xiaomi Consumer") == 0) {
        *out_role = INPUT_ROLE_ACTIVITY;
        return true;
    }
    if (strcmp(name, "xiaomi keyboard WakeUp") == 0) {
        *out_role = INPUT_ROLE_WAKEUP;
        return true;
    }
    if (strcmp(name, "pmic_pwrkey") == 0 ||
        strcmp(name, "xiaomi-hall") == 0) {
        *out_role = INPUT_ROLE_SCREEN_HINT;
        return true;
    }
    return false;
}

static void refresh_input_watches(int epfd, struct input_watch *watches, size_t *count) {
    DIR *dir;
    struct dirent *de;

    close_input_watches(epfd, watches, count);

    dir = opendir("/dev/input");
    if (dir == NULL) {
        return;
    }
    while ((de = readdir(dir)) != NULL && *count < MAX_INPUT_FDS) {
        char path[300];
        char name[128];
        enum input_role role;
        int fd;
        int pn;
        struct epoll_event ev;

        if (strncmp(de->d_name, "event", 5) != 0) {
            continue;
        }
        pn = snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        if (pn < 0 || (size_t)pn >= sizeof(path)) {
            continue;
        }
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1U), name) < 0 ||
            !classify_input_device_name(name, &role)) {
            close(fd);
            continue;
        }
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            close(fd);
            continue;
        }
        watches[*count].fd = fd;
        watches[*count].role = role;
        (*count)++;
    }
    closedir(dir);
}

static void apply_debuglevel_if_needed(int target_debuglevel, bool *debuglevel_applied,
                                       bool *debuglevel_warned) {
    char dbg_buf[16];

    if (target_debuglevel < 0) {
        return;
    }
    if (access(NANODEV_DEBUGLEVEL_PATH, F_OK) != 0) {
        *debuglevel_applied = false;
        *debuglevel_warned = false;
        return;
    }
    if (*debuglevel_applied) {
        return;
    }
    snprintf(dbg_buf, sizeof(dbg_buf), "%d\n", target_debuglevel);
    if (write_text_file(NANODEV_DEBUGLEVEL_PATH, dbg_buf)) {
        *debuglevel_applied = true;
        *debuglevel_warned = false;
        fprintf(stderr, "sheng-kbd-keepalive: set %s=%d\n",
                NANODEV_DEBUGLEVEL_PATH, target_debuglevel);
        fflush(stderr);
    } else if (!*debuglevel_warned) {
        int saved_errno = errno;
        *debuglevel_warned = true;
        fprintf(stderr, "sheng-kbd-keepalive: failed to set %s=%d (errno=%d:%s)\n",
                NANODEV_DEBUGLEVEL_PATH, target_debuglevel,
                saved_errno, strerror(saved_errno));
        fflush(stderr);
    }
}

static void run_recovery(int epfd, bool usr1_triggered, bool skip_confirm,
                         const char *reason, int *recovery_attempts,
                         bool *recovery_exhausted_logged,
                         uint64_t *last_self_tx_ms,
                         bool *out_screen_on, enum a2_state *out_a2_state,
                         uint64_t *out_a2_seq) {
    bool screen_on;
    bool got_a2 = false;
    enum a2_state st = A2_NONE;
    uint8_t key_s = 0;
    uint8_t ocp_f = 0;
    uint64_t a2_seq = 0;
    bool forced_reset = usr1_triggered;

    *out_a2_state = A2_NONE;

    if (usr1_triggered) {
        *recovery_attempts = 0;
        *recovery_exhausted_logged = false;
    }

    if (!usr1_triggered && !skip_confirm) {
        fprintf(stderr,
                "sheng-kbd-keepalive: recovery requested (%s), waiting %ums to confirm\n",
                reason, DISCONNECT_CONFIRM_MS);
        fflush(stderr);
        sleep_ms(DISCONNECT_CONFIRM_MS, true);
        if (g_stop) {
            *out_screen_on = false;
            return;
        }
        if (g_usr1_requested) {
            g_usr1_requested = 0;
            usr1_triggered = true;
            forced_reset = true;
            *recovery_attempts = 0;
            *recovery_exhausted_logged = false;
        }
        screen_on = is_screen_on();
        if (!screen_on) {
            *out_screen_on = false;
            return;
        }
        if (!usr1_triggered) {
            got_a2 = probe_mcu_status(epfd, false, "confirm_probe", A2_PROBE_TIMEOUT_MS,
                                      &st, &key_s, &ocp_f, &a2_seq, last_self_tx_ms);
            if (got_a2 && st == A2_CONNECTED_OK) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: condition cleared within %ums (KEY_S=0x%02x), skipping recovery\n",
                        DISCONNECT_CONFIRM_MS, key_s);
                fflush(stderr);
                *out_screen_on = true;
                *out_a2_state = st;
                *out_a2_seq = a2_seq;
                return;
            }
            if (got_a2 && st == A2_PHYSICALLY_DETACHED) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: confirmed physical detach (KEY_S=0x00, OCP=0), skipping recovery\n");
                fflush(stderr);
                *out_screen_on = true;
                *out_a2_state = st;
                *out_a2_seq = a2_seq;
                return;
            }
        }
    }

    screen_on = is_screen_on();
    if (!screen_on) {
        *out_screen_on = false;
        return;
    }

    /* Stage 1: soft wake via _sleep803x=1 + PKT_SCREEN_ON + 0xA1 verification */
    fprintf(stderr,
            "sheng-kbd-keepalive: recovery stage 1 (soft wake, reason=%s%s)\n",
            reason, usr1_triggered ? ", SIGUSR1" : "");
    fflush(stderr);

    if (!write_text_file(NANODEV_SLEEP_PATH, "1\n")) {
        int saved_errno = errno;
        fprintf(stderr,
                "sheng-kbd-keepalive: stage 1 write %s failed (errno=%d:%s)\n",
                NANODEV_SLEEP_PATH, saved_errno, strerror(saved_errno));
        fflush(stderr);
    }
    sleep_ms(STAGE1_SLEEP_WAIT_MS, false);
    if (g_stop || !is_screen_on()) {
        *out_screen_on = is_screen_on();
        return;
    }

    got_a2 = probe_mcu_status(epfd, true, "recovery_stage1", STAGE1_VERIFY_WAIT_MS,
                              &st, &key_s, &ocp_f, &a2_seq, last_self_tx_ms);
    screen_on = is_screen_on();
    fprintf(stderr,
            "sheng-kbd-keepalive: recovery stage 1 result: screen_on=%d a2=%s (got=%d KEY_S=0x%02x OCP=%u)\n",
            screen_on ? 1 : 0, got_a2 ? a2_state_name(st) : "TIMEOUT",
            got_a2 ? 1 : 0, key_s, (unsigned)ocp_f);
    fflush(stderr);

    if (!screen_on) {
        *out_screen_on = false;
        return;
    }
    if (got_a2 && st == A2_CONNECTED_OK && !forced_reset) {
        (void)send_nanodev_packet(PKT_READ_KB_STATUS, false, "recovery_stage1_init",
                                  last_self_tx_ms);
        *out_screen_on = true;
        *out_a2_state = st;
        *out_a2_seq = a2_seq;
        return;
    }
    if (got_a2 && st == A2_PHYSICALLY_DETACHED && !forced_reset) {
        fprintf(stderr,
                "sheng-kbd-keepalive: stage 1 confirmed physical detach (KEY_S=0x00), skipping stage 2 reset\n");
        fflush(stderr);
        *out_screen_on = true;
        *out_a2_state = st;
        *out_a2_seq = a2_seq;
        return;
    }

    /* Stage 2: bounded 8030 reset, max MAX_RECOVERY_ATTEMPTS per attach session */
    if (*recovery_attempts >= MAX_RECOVERY_ATTEMPTS && !*recovery_exhausted_logged) {
        fprintf(stderr,
                "sheng-kbd-keepalive: recovery attempts (%d/%d) exhausted; skipping reset until connected for >=%ums\n",
                *recovery_attempts, MAX_RECOVERY_ATTEMPTS, STABLE_CONNECTED_RESET_MS);
        fflush(stderr);
        *recovery_exhausted_logged = true;
    }

    while (!g_stop && screen_on && *recovery_attempts < MAX_RECOVERY_ATTEMPTS &&
           (forced_reset || !(got_a2 && (st == A2_CONNECTED_OK || st == A2_PHYSICALLY_DETACHED)))) {
        bool was_forced = forced_reset;
        forced_reset = false;
        (*recovery_attempts)++;

        fprintf(stderr,
                "sheng-kbd-keepalive: recovery stage 2 (8030 reset attempt %d/%d%s)\n",
                *recovery_attempts, MAX_RECOVERY_ATTEMPTS,
                was_forced ? ", forced by SIGUSR1" : "");
        fflush(stderr);

        close_nanodev_and_stop_reader();
        if (!write_text_file(NANODEV_RESET_PATH, "1\n")) {
            int saved_errno = errno;
            fprintf(stderr,
                    "sheng-kbd-keepalive: stage 2 write %s failed (errno=%d:%s)\n",
                    NANODEV_RESET_PATH, saved_errno, strerror(saved_errno));
            fflush(stderr);
        }
        sleep_ms(STAGE2_RESET_WAIT_MS, false);
        if (g_stop) {
            *out_screen_on = false;
            return;
        }
        screen_on = is_screen_on();
        if (!screen_on) {
            *out_screen_on = false;
            return;
        }

        got_a2 = probe_mcu_status(epfd, true, "recovery_stage2", STAGE2_VERIFY_WAIT_MS,
                                  &st, &key_s, &ocp_f, &a2_seq, last_self_tx_ms);
        screen_on = is_screen_on();
        fprintf(stderr,
                "sheng-kbd-keepalive: recovery stage 2 attempt %d/%d result: screen_on=%d a2=%s (got=%d KEY_S=0x%02x OCP=%u)\n",
                *recovery_attempts, MAX_RECOVERY_ATTEMPTS,
                screen_on ? 1 : 0, got_a2 ? a2_state_name(st) : "TIMEOUT",
                got_a2 ? 1 : 0, key_s, (unsigned)ocp_f);
        fflush(stderr);

        if (screen_on && got_a2 && st == A2_CONNECTED_OK) {
            (void)send_nanodev_packet(PKT_READ_KB_STATUS, false, "recovery_stage2_init",
                                      last_self_tx_ms);
            break;
        }
        if (screen_on && got_a2 && st == A2_PHYSICALLY_DETACHED) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: stage 2 confirmed physical detach (KEY_S=0x00), stopping reset loop\n");
            fflush(stderr);
            break;
        }
    }

    if (screen_on && !(got_a2 && (st == A2_CONNECTED_OK || st == A2_PHYSICALLY_DETACHED)) &&
        *recovery_attempts >= MAX_RECOVERY_ATTEMPTS && !*recovery_exhausted_logged) {
        fprintf(stderr,
                "sheng-kbd-keepalive: keyboard still unhealthy after %d reset attempts; pausing resets until connected for >=%ums\n",
                *recovery_attempts, STABLE_CONNECTED_RESET_MS);
        fflush(stderr);
        *recovery_exhausted_logged = true;
    }

    *out_screen_on = screen_on;
    *out_a2_state = got_a2 ? st : A2_NONE;
    *out_a2_seq = a2_seq;
}

static void migrate_cgroup(void) {
    char pid_buf[32];
    snprintf(pid_buf, sizeof(pid_buf), "%ld\n", (long)getpid());
    (void)write_text_file(CGROUP_PROCS_PATH, pid_buf);
}

static int acquire_lock(const char *lock_path) {
    int fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    char pid_buf[32];
    size_t len;

    if (fd < 0) {
        fprintf(stderr, "sheng-kbd-keepalive: open lock %s failed: %s\n",
                lock_path, strerror(errno));
        fflush(stderr);
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK || errno == EAGAIN) {
            close(fd);
            return -2;
        }
        fprintf(stderr, "sheng-kbd-keepalive: flock %s failed: %s\n",
                lock_path, strerror(errno));
        fflush(stderr);
        close(fd);
        return -1;
    }
    if (ftruncate(fd, 0) == 0) {
        off_t seek_res = lseek(fd, 0, SEEK_SET);
        ssize_t write_res;
        (void)seek_res;
        snprintf(pid_buf, sizeof(pid_buf), "%ld\n", (long)getpid());
        len = strlen(pid_buf);
        write_res = write(fd, pid_buf, len);
        (void)write_res;
    }
    return fd;
}

static bool parse_uint_arg(const char *s, unsigned long *out) {
    char *end = NULL;
    unsigned long val;

    if (*s == '\0' || !isdigit((unsigned char)*s)) {
        return false;
    }
    errno = 0;
    val = strtoul(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = val;
    return true;
}

int main(int argc, char **argv) {
    int target_debuglevel = DEFAULT_DEBUGLEVEL;
    uint64_t interval_ms = DEFAULT_INTERVAL_MS;
    uint64_t active_window_ms = DEFAULT_ACTIVE_WINDOW_MS;
    const char *lock_file = DEFAULT_LOCK_FILE;
    int lock_fd;
    int epfd = -1;
    struct sigaction sa;
    struct epoll_event ev;
    struct input_watch input_watches[MAX_INPUT_FDS];
    size_t input_watch_count = 0;
    struct irq_tracker irq_tr;

    bool prev_screen_on = false;
    bool kbd_connected = false;
    bool kbd_authenticated = false;
    bool idle_paused = false;
    bool have_prev_irqs = false;
    bool debuglevel_applied = false;
    bool debuglevel_warned = false;
    bool recovery_exhausted_logged = false;
    bool busy_retry_pending = false;
    bool awaiting_keepalive_reply = false;
    int recovery_attempts = 0;
    int auth_retry_count = 0;

    uint64_t prev_wakeup_irq = 0;
    uint64_t prev_io_irq = 0;
    uint64_t last_irq_check_ms = 0;
    uint64_t last_activity_ms = 0;
    uint64_t last_hid_event_ms = 0;
    uint64_t last_auth_attempt_ms = 0;
    uint64_t last_pkt_sent_ms = 0;
    uint64_t last_self_tx_ms = 0;
    uint64_t last_wakeup_action_ms = 0;
    uint64_t busy_retry_at_ms = 0;
    uint64_t connected_since_ms = 0;
    uint64_t keepalive_sent_reply_seq = 0;

    uint64_t seen_a2_seq = 0;
    uint64_t seen_wake_seq = 0;
    uint64_t seen_sleep_seq = 0;
    uint64_t seen_pwr_off_seq = 0;

    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--debuglevel=", 13) == 0) {
            unsigned long v = 0;
            if (!parse_uint_arg(argv[i] + 13, &v) || v > 15UL) {
                fprintf(stderr, "Invalid --debuglevel value: %s\n", argv[i] + 13);
                return 2;
            }
            target_debuglevel = (int)v;
        } else if (strncmp(argv[i], "--interval-ms=", 14) == 0) {
            unsigned long v = 0;
            if (!parse_uint_arg(argv[i] + 14, &v) || v < 1000UL || v > 18000UL) {
                fprintf(stderr, "Invalid --interval-ms value (1000..18000): %s\n", argv[i] + 14);
                return 2;
            }
            interval_ms = (uint64_t)v;
        } else if (strncmp(argv[i], "--active-window-ms=", 19) == 0) {
            unsigned long v = 0;
            if (!parse_uint_arg(argv[i] + 19, &v) || (v != 0UL && (v < 30000UL || v > 3600000UL))) {
                fprintf(stderr, "Invalid --active-window-ms value (0 or 30000..3600000): %s\n",
                        argv[i] + 19);
                return 2;
            }
            active_window_ms = (uint64_t)v;
        } else if (strncmp(argv[i], "--lock-file=", 12) == 0) {
            lock_file = argv[i] + 12;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: sheng-kbd-keepalive [--debuglevel=N] [--interval-ms=N] "
                   "[--active-window-ms=N] [--lock-file=PATH]\n");
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    migrate_cgroup();

    lock_fd = acquire_lock(lock_file);
    if (lock_fd == -2) {
        return 0;
    }
    if (lock_fd < 0) {
        return 1;
    }

    g_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_wake_efd < 0) {
        fprintf(stderr, "sheng-kbd-keepalive: eventfd failed: %s\n", strerror(errno));
        close(lock_fd);
        return 1;
    }

    epfd = epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) {
        fprintf(stderr, "sheng-kbd-keepalive: epoll_create1 failed: %s\n", strerror(errno));
        close(g_wake_efd);
        close(lock_fd);
        return 1;
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = g_wake_efd;
    if (epoll_ctl(epfd, EPOLL_CTL_ADD, g_wake_efd, &ev) != 0) {
        fprintf(stderr, "sheng-kbd-keepalive: epoll_ctl(eventfd) failed: %s\n", strerror(errno));
        close(epfd);
        close(g_wake_efd);
        close(lock_fd);
        return 1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGTERM, &sa, NULL);
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGUSR1, &sa, NULL);
    (void)signal(SIGPIPE, SIG_IGN);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigusr2;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* No SA_RESTART so blocking read() wakes immediately on EINTR */
    (void)sigaction(SIGUSR2, &sa, NULL);

    memset(&irq_tr, 0, sizeof(irq_tr));
    (void)resolve_nanosic_irq_numbers(&irq_tr);
    refresh_input_watches(epfd, input_watches, &input_watch_count);

    fprintf(stderr,
            "sheng-kbd-keepalive: started pid=%ld interval_ms=%llu active_window_ms=%llu "
            "debuglevel=%d irq_wakeup=%d irq_io=%d input_watches=%zu\n",
            (long)getpid(), (unsigned long long)interval_ms,
            (unsigned long long)active_window_ms, target_debuglevel,
            irq_tr.wakeup_irq_num, irq_tr.io_irq_num, input_watch_count);
    fflush(stderr);

    apply_debuglevel_if_needed(target_debuglevel, &debuglevel_applied, &debuglevel_warned);

    while (!g_stop) {
        bool screen_on;
        bool usr1_triggered = false;
        bool input_activity = false;
        bool input_wakeup = false;
        bool need_input_refresh = false;
        uint64_t t_ms;

        apply_debuglevel_if_needed(target_debuglevel, &debuglevel_applied, &debuglevel_warned);

        if (g_usr1_requested) {
            g_usr1_requested = 0;
            usr1_triggered = true;
        }

        screen_on = is_screen_on();
        t_ms = now_ms();

        /* Screen OFF: stop reader & close /dev/nanodev0 promptly so 5-004c relaxes */
        if (!screen_on) {
            if (usr1_triggered) {
                fprintf(stderr, "sheng-kbd-keepalive: ignoring SIGUSR1 while screen_on=0\n");
                fflush(stderr);
            }
            if (prev_screen_on) {
                fprintf(stderr, "sheng-kbd-keepalive: screen_off -> closing %s\n",
                        NANODEV_DEV_PATH);
                fflush(stderr);
            }
            prev_screen_on = false;
            kbd_connected = false;
            kbd_authenticated = false;
            auth_retry_count = 0;
            idle_paused = false;
            have_prev_irqs = false;
            busy_retry_pending = false;
            awaiting_keepalive_reply = false;
            connected_since_ms = 0;
            close_nanodev_and_stop_reader();

            struct epoll_event evs[8];
            int nfds = epoll_wait(epfd, evs, 8, POLL_SCREEN_OFF_MS);
            if (nfds > 0) {
                for (int i = 0; i < nfds; i++) {
                    if (evs[i].data.fd == g_wake_efd) {
                        drain_eventfd();
                    } else if ((evs[i].events & (EPOLLHUP | EPOLLERR)) != 0) {
                        need_input_refresh = true;
                    } else {
                        struct input_event ie[16];
                        while (read(evs[i].data.fd, ie, sizeof(ie)) > 0) {
                        }
                    }
                }
                if (need_input_refresh) {
                    refresh_input_watches(epfd, input_watches, &input_watch_count);
                }
            }
            continue;
        }

        /* Screen ON transition (0 -> 1, or initial startup with screen_on == 1) */
        if (!prev_screen_on) {
            enum a2_state probe_st = A2_NONE;
            uint8_t key_s = 0;
            uint8_t ocp_f = 0;
            uint64_t a2_seq = 0;
            bool got_a2;

            fprintf(stderr, "sheng-kbd-keepalive: screen_on -> settling %ums and probing MCU\n",
                    SCREEN_ON_SETTLE_MS);
            fflush(stderr);

            sleep_ms(SCREEN_ON_SETTLE_MS, true);
            if (g_stop) {
                break;
            }
            if (!is_screen_on()) {
                continue;
            }

            prev_screen_on = true;
            idle_paused = false;
            busy_retry_pending = false;
            awaiting_keepalive_reply = false;

            if (!ensure_nanodev_open("screen_on")) {
                kbd_connected = read_version176x_connected();
                sleep_ms(POLL_SCREEN_ON_MS, true);
                continue;
            }

            got_a2 = probe_mcu_status(epfd, true, "screen_on_probe", A2_PROBE_TIMEOUT_MS,
                                      &probe_st, &key_s, &ocp_f, &a2_seq, &last_self_tx_ms);
            if (g_stop || !is_screen_on()) {
                continue;
            }

            t_ms = now_ms();
            if (got_a2) {
                seen_a2_seq = a2_seq;
            }

            if (got_a2 && probe_st == A2_CONNECTED_OK) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: screen_on probe OK (KEY_S=0x%02x OCP=%u), starting %llus keepalive window\n",
                        key_s, (unsigned)ocp_f,
                        (unsigned long long)(active_window_ms / 1000ULL));
                fflush(stderr);
                (void)send_nanodev_packet(PKT_READ_KB_STATUS, false, "screen_on_init",
                                          &last_self_tx_ms);
                sleep_ms(AUTH_SETTLE_MS, false);
                if (!g_stop && is_screen_on()) {
                    last_auth_attempt_ms = now_ms();
                    kbd_authenticated = run_midevauth_handshake(epfd, "screen_on_init",
                                                                &last_self_tx_ms);
                    auth_retry_count = kbd_authenticated ? 0 : 1;
                }
                t_ms = now_ms();
                kbd_connected = true;
                connected_since_ms = t_ms;
                last_activity_ms = t_ms;
                last_pkt_sent_ms = t_ms;
                recovery_exhausted_logged = false;
            } else if (got_a2 && probe_st == A2_PHYSICALLY_DETACHED) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: screen_on probe: keyboard physically detached (KEY_S=0x00), staying quiet\n");
                fflush(stderr);
                kbd_connected = false;
                kbd_authenticated = false;
                auth_retry_count = 0;
                connected_since_ms = 0;
                idle_paused = true;
            } else {
                fprintf(stderr,
                        "sheng-kbd-keepalive: screen_on probe failed/unhealthy (got=%d state=%s KEY_S=0x%02x OCP=%u) -> recovering\n",
                        got_a2 ? 1 : 0, got_a2 ? a2_state_name(probe_st) : "TIMEOUT",
                        key_s, (unsigned)ocp_f);
                fflush(stderr);
                run_recovery(epfd, false, true, "screen_on_probe",
                             &recovery_attempts, &recovery_exhausted_logged,
                             &last_self_tx_ms, &screen_on, &probe_st, &a2_seq);
                if (g_stop || !screen_on) {
                    continue;
                }
                if (a2_seq != 0) {
                    seen_a2_seq = a2_seq;
                }
                if (probe_st == A2_CONNECTED_OK) {
                    sleep_ms(AUTH_SETTLE_MS, false);
                    if (!g_stop && is_screen_on()) {
                        last_auth_attempt_ms = now_ms();
                        kbd_authenticated = run_midevauth_handshake(epfd, "screen_on_recovery",
                                                                    &last_self_tx_ms);
                        auth_retry_count = kbd_authenticated ? 0 : 1;
                    }
                    t_ms = now_ms();
                    kbd_connected = true;
                    connected_since_ms = t_ms;
                    last_activity_ms = t_ms;
                    last_pkt_sent_ms = t_ms;
                    recovery_exhausted_logged = false;
                } else {
                    t_ms = now_ms();
                    kbd_connected = false;
                    kbd_authenticated = false;
                    auth_retry_count = 0;
                    connected_since_ms = 0;
                    idle_paused = true;
                }
            }

            if (read_nanosic_irqs_fast(&irq_tr, &prev_wakeup_irq, &prev_io_irq)) {
                have_prev_irqs = true;
                last_irq_check_ms = t_ms;
            }
            pthread_mutex_lock(&g_evt_mu);
            seen_wake_seq = g_evt.wake_seq;
            seen_sleep_seq = g_evt.sleep_seq;
            seen_pwr_off_seq = g_evt.pwr_off_seq;
            g_evt.unsolicited_wake = false;
            pthread_mutex_unlock(&g_evt_mu);
            continue;
        }

        /* Explicit SIGUSR1 forced recovery while screen ON */
        if (usr1_triggered) {
            enum a2_state st = A2_NONE;
            uint64_t a2_seq = 0;
            connected_since_ms = 0;
            kbd_authenticated = false;
            auth_retry_count = 0;
            run_recovery(epfd, true, true, "SIGUSR1",
                         &recovery_attempts, &recovery_exhausted_logged,
                         &last_self_tx_ms, &screen_on, &st, &a2_seq);
            if (g_stop || !screen_on) {
                continue;
            }
            if (a2_seq != 0) {
                seen_a2_seq = a2_seq;
            }
            kbd_connected = (st == A2_CONNECTED_OK);
            idle_paused = !kbd_connected;
            if (kbd_connected) {
                sleep_ms(AUTH_SETTLE_MS, false);
                if (!g_stop && is_screen_on()) {
                    last_auth_attempt_ms = now_ms();
                    kbd_authenticated = run_midevauth_handshake(epfd, "SIGUSR1_recovery",
                                                                &last_self_tx_ms);
                    auth_retry_count = kbd_authenticated ? 0 : 1;
                }
                t_ms = now_ms();
                connected_since_ms = t_ms;
                last_activity_ms = t_ms;
                last_pkt_sent_ms = t_ms;
            } else {
                t_ms = now_ms();
            }
            if (read_nanosic_irqs_fast(&irq_tr, &prev_wakeup_irq, &prev_io_irq)) {
                have_prev_irqs = true;
                last_irq_check_ms = t_ms;
            }
            continue;
        }

        /* Snapshot reader events atomically */
        struct nanodev_events ev_snap;
        pthread_mutex_lock(&g_evt_mu);
        ev_snap = g_evt;
        g_evt.fw_reset_pending = false;
        g_evt.reinit_req_pending = false;
        g_evt.reauth_req_pending = false;
        g_evt.kb_disabled_pending = false;
        g_evt.f0_disconn_pending = false;
        g_evt.f0_busy_pending = false;
        g_evt.unsolicited_wake = false;
        g_evt.reader_io_err = false;
        pthread_mutex_unlock(&g_evt_mu);

        if (ev_snap.reader_io_err) {
            fprintf(stderr, "sheng-kbd-keepalive: reopening %s after reader I/O error\n",
                    NANODEV_DEV_PATH);
            fflush(stderr);
            close_nanodev_and_stop_reader();
            (void)ensure_nanodev_open("reopen");
        }

        /* Clear keepalive reply watchdog when any valid reply arrives */
        if (awaiting_keepalive_reply) {
            if (ev_snap.f0_ok_seq != keepalive_sent_reply_seq ||
                ev_snap.pwr_on_ms >= last_pkt_sent_ms ||
                ev_snap.wake_ms >= last_pkt_sent_ms ||
                ev_snap.a2_ms >= last_pkt_sent_ms) {
                awaiting_keepalive_reply = false;
            } else if (t_ms >= last_pkt_sent_ms &&
                       (t_ms - last_pkt_sent_ms) >= KEEPALIVE_REPLY_TIMEOUT_MS) {
                enum a2_state st = A2_NONE;
                uint8_t key_s = 0;
                uint8_t ocp_f = 0;
                uint64_t a2_seq = 0;
                bool got_a2;

                awaiting_keepalive_reply = false;
                fprintf(stderr,
                        "sheng-kbd-keepalive: keepalive reply timeout (%ums), probing 0xA1\n",
                        KEEPALIVE_REPLY_TIMEOUT_MS);
                fflush(stderr);
                got_a2 = probe_mcu_status(epfd, false, "keepalive_timeout",
                                          A2_PROBE_TIMEOUT_MS, &st, &key_s, &ocp_f,
                                          &a2_seq, &last_self_tx_ms);
                if (got_a2) {
                    seen_a2_seq = a2_seq;
                }
                if (got_a2 && st == A2_PHYSICALLY_DETACHED) {
                    fprintf(stderr,
                            "sheng-kbd-keepalive: timeout probe shows physical detach (KEY_S=0x00)\n");
                    fflush(stderr);
                    kbd_connected = false;
                    kbd_authenticated = false;
                    auth_retry_count = 0;
                    connected_since_ms = 0;
                    idle_paused = true;
                } else if (!(got_a2 && st == A2_CONNECTED_OK)) {
                    kbd_authenticated = false;
                    auth_retry_count = 0;
                    run_recovery(epfd, false, true, "keepalive_timeout",
                                 &recovery_attempts, &recovery_exhausted_logged,
                                 &last_self_tx_ms, &screen_on, &st, &a2_seq);
                    if (g_stop || !screen_on) {
                        continue;
                    }
                    if (a2_seq != 0) {
                        seen_a2_seq = a2_seq;
                    }
                    kbd_connected = (st == A2_CONNECTED_OK);
                    idle_paused = !kbd_connected;
                    if (kbd_connected) {
                        sleep_ms(AUTH_SETTLE_MS, false);
                        if (!g_stop && is_screen_on()) {
                            last_auth_attempt_ms = now_ms();
                            kbd_authenticated = run_midevauth_handshake(epfd, "keepalive_timeout_recovery",
                                                                        &last_self_tx_ms);
                            auth_retry_count = kbd_authenticated ? 0 : 1;
                        }
                        t_ms = now_ms();
                        connected_since_ms = t_ms;
                        last_activity_ms = t_ms;
                        last_pkt_sent_ms = t_ms;
                    }
                    continue;
                }
            }
        }

        /* 0x20 (176x firmware self-reset) or 0x24 (0x00|0x01 init request) -> immediate re-init + MiDevAuth */
        if (ev_snap.fw_reset_pending || ev_snap.reinit_req_pending) {
            const char *why = ev_snap.fw_reset_pending ? "0x20 fw_reset" : "0x24 reinit_req";
            fprintf(stderr,
                    "sheng-kbd-keepalive: received %s -> sending 0x25 + 0xA1 + 0x52 re-init + MiDevAuth\n",
                    why);
            fflush(stderr);
            (void)send_nanodev_packet(PKT_SCREEN_ON, true, "reinit_pwr", &last_self_tx_ms);
            sleep_ms(PROBE_CMD_GAP_MS, false);
            (void)send_nanodev_packet(PKT_CHECK_MCU_STATUS, false, "reinit_a1", &last_self_tx_ms);
            sleep_ms(PROBE_CMD_GAP_MS, false);
            (void)send_nanodev_packet(PKT_READ_KB_STATUS, false, "reinit_52", &last_self_tx_ms);
            sleep_ms(AUTH_SETTLE_MS, false);
            if (!g_stop && is_screen_on()) {
                last_auth_attempt_ms = now_ms();
                kbd_authenticated = run_midevauth_handshake(epfd, why, &last_self_tx_ms);
                auth_retry_count = kbd_authenticated ? 0 : 1;
            }
            t_ms = now_ms();
            last_activity_ms = t_ms;
            last_pkt_sent_ms = t_ms;
            idle_paused = false;
        }

        /* 0x24 0x01 0x64 (COMMAND_FEATURE_RE_AUTH) -> immediate MiDevAuth handshake */
        if (ev_snap.reauth_req_pending && is_screen_on()) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: received 0x24 0x01 0x64 (re-auth request) -> running MiDevAuth\n");
            fflush(stderr);
            last_auth_attempt_ms = now_ms();
            kbd_authenticated = run_midevauth_handshake(epfd, "reauth_0x24_64", &last_self_tx_ms);
            auth_retry_count = kbd_authenticated ? 0 : 1;
            t_ms = now_ms();
        }

        /* 0x22 0x01 0x00 (COMMAND_KB_STATUS disabled / auth lockout) -> re-auth, escalate to reset+auth if needed */
        if (ev_snap.kb_disabled_pending && is_screen_on()) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: received 0x22 0x01 0x00 (keyboard input disabled) -> attempting MiDevAuth\n");
            fflush(stderr);
            last_auth_attempt_ms = now_ms();
            kbd_authenticated = run_midevauth_handshake(epfd, "kb_disabled_0x22", &last_self_tx_ms);
            if (!kbd_authenticated && !g_stop && is_screen_on()) {
                enum a2_state st = A2_NONE;
                uint64_t a2_seq = 0;
                fprintf(stderr,
                        "sheng-kbd-keepalive: direct MiDevAuth after 0x22 0x01 0x00 failed -> escalating to Stage-2 reset + MiDevAuth\n");
                fflush(stderr);
                connected_since_ms = 0;
                run_recovery(epfd, true, true, "kb_disabled_0x22",
                             &recovery_attempts, &recovery_exhausted_logged,
                             &last_self_tx_ms, &screen_on, &st, &a2_seq);
                if (g_stop || !screen_on) {
                    continue;
                }
                if (a2_seq != 0) {
                    seen_a2_seq = a2_seq;
                }
                kbd_connected = (st == A2_CONNECTED_OK);
                idle_paused = !kbd_connected;
                if (kbd_connected) {
                    sleep_ms(AUTH_SETTLE_MS, false);
                    if (!g_stop && is_screen_on()) {
                        last_auth_attempt_ms = now_ms();
                        kbd_authenticated = run_midevauth_handshake(epfd, "post_reset_0x22",
                                                                    &last_self_tx_ms);
                        auth_retry_count = kbd_authenticated ? 0 : 1;
                    }
                    t_ms = now_ms();
                    connected_since_ms = t_ms;
                    last_activity_ms = t_ms;
                    last_pkt_sent_ms = t_ms;
                }
                continue;
            }
            auth_retry_count = kbd_authenticated ? 0 : 1;
            t_ms = now_ms();
        }

        /* 0xF0 status 0x03 (MCU busy) -> bounded single retry after 150ms */
        if (ev_snap.f0_busy_pending) {
            fprintf(stderr,
                    "sheng-kbd-keepalive: 0xF0 MCU busy for cmd=0x%02x, scheduling retry in %ums\n",
                    ev_snap.f0_busy_cmd, BUSY_RETRY_DELAY_MS);
            fflush(stderr);
            busy_retry_pending = true;
            busy_retry_at_ms = t_ms + BUSY_RETRY_DELAY_MS;
        }

        if (busy_retry_pending && t_ms >= busy_retry_at_ms) {
            busy_retry_pending = false;
            if (is_screen_on()) {
                (void)send_nanodev_packet(PKT_SCREEN_ON, false, "busy_retry", &last_self_tx_ms);
                last_pkt_sent_ms = now_ms();
            }
        }

        /* 0xF0 status 0x02 (command write fail / disconnected) -> verify via 0xA1 */
        if (ev_snap.f0_disconn_pending) {
            enum a2_state st = A2_NONE;
            uint8_t key_s = 0;
            uint8_t ocp_f = 0;
            uint64_t a2_seq = 0;
            bool got_a2;

            fprintf(stderr,
                    "sheng-kbd-keepalive: 0xF0 status=0x02 (cmd=0x%02x) -> probing 0xA1\n",
                    ev_snap.f0_disconn_cmd);
            fflush(stderr);
            got_a2 = probe_mcu_status(epfd, false, "f0_disconn_probe", A2_PROBE_TIMEOUT_MS,
                                      &st, &key_s, &ocp_f, &a2_seq, &last_self_tx_ms);
            if (got_a2) {
                seen_a2_seq = a2_seq;
            }
            if (got_a2 && st == A2_PHYSICALLY_DETACHED) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: 0xF0 0x02 confirmed physical detach (KEY_S=0x00)\n");
                fflush(stderr);
                kbd_connected = false;
                kbd_authenticated = false;
                auth_retry_count = 0;
                connected_since_ms = 0;
                idle_paused = true;
            } else if (got_a2 && st == A2_CONNECTED_OK) {
                (void)send_nanodev_packet(PKT_SCREEN_ON, false, "f0_disconn_recover",
                                          &last_self_tx_ms);
                last_pkt_sent_ms = now_ms();
            } else {
                kbd_authenticated = false;
                auth_retry_count = 0;
                run_recovery(epfd, false, false, "f0_status_02",
                             &recovery_attempts, &recovery_exhausted_logged,
                             &last_self_tx_ms, &screen_on, &st, &a2_seq);
                if (g_stop || !screen_on) {
                    continue;
                }
                if (a2_seq != 0) {
                    seen_a2_seq = a2_seq;
                }
                kbd_connected = (st == A2_CONNECTED_OK);
                idle_paused = !kbd_connected;
                if (kbd_connected) {
                    sleep_ms(AUTH_SETTLE_MS, false);
                    if (!g_stop && is_screen_on()) {
                        last_auth_attempt_ms = now_ms();
                        kbd_authenticated = run_midevauth_handshake(epfd, "f0_disconn_recovery",
                                                                    &last_self_tx_ms);
                        auth_retry_count = kbd_authenticated ? 0 : 1;
                    }
                    t_ms = now_ms();
                    connected_since_ms = t_ms;
                    last_activity_ms = t_ms;
                    last_pkt_sent_ms = t_ms;
                }
                continue;
            }
        }

        /* Unsolicited 0xA2 status transitions */
        if (ev_snap.a2_seq != seen_a2_seq) {
            seen_a2_seq = ev_snap.a2_seq;
            if (ev_snap.a2_state == A2_CONNECTED_OK) {
                if (!kbd_connected) {
                    fprintf(stderr,
                            "sheng-kbd-keepalive: keyboard attached/healthy (0xA2 KEY_S=0x%02x OCP=%u)\n",
                            ev_snap.a2_key_s, (unsigned)ev_snap.a2_ocp_f);
                    fflush(stderr);
                    (void)send_nanodev_packet(PKT_SCREEN_ON, false, "attach_pwr",
                                              &last_self_tx_ms);
                    sleep_ms(PROBE_CMD_GAP_MS, false);
                    (void)send_nanodev_packet(PKT_READ_KB_STATUS, false, "attach_52",
                                              &last_self_tx_ms);
                    sleep_ms(AUTH_SETTLE_MS, false);
                    if (!g_stop && is_screen_on()) {
                        last_auth_attempt_ms = now_ms();
                        kbd_authenticated = run_midevauth_handshake(epfd, "attach_a2",
                                                                    &last_self_tx_ms);
                        auth_retry_count = kbd_authenticated ? 0 : 1;
                    }
                    t_ms = now_ms();
                    kbd_connected = true;
                    idle_paused = false;
                    connected_since_ms = t_ms;
                    last_activity_ms = t_ms;
                    last_pkt_sent_ms = t_ms;
                }
            } else if (ev_snap.a2_state == A2_PHYSICALLY_DETACHED) {
                if (kbd_connected) {
                    fprintf(stderr,
                            "sheng-kbd-keepalive: keyboard physically detached (0xA2 KEY_S=0x00), pausing keepalive\n");
                    fflush(stderr);
                }
                kbd_connected = false;
                kbd_authenticated = false;
                auth_retry_count = 0;
                connected_since_ms = 0;
                idle_paused = true;
            } else {
                enum a2_state st = A2_NONE;
                uint64_t a2_seq = 0;
                fprintf(stderr,
                        "sheng-kbd-keepalive: unhealthy 0xA2 state=%s (KEY_S=0x%02x OCP=%u) -> recovering\n",
                        a2_state_name(ev_snap.a2_state), ev_snap.a2_key_s,
                        (unsigned)ev_snap.a2_ocp_f);
                fflush(stderr);
                connected_since_ms = 0;
                kbd_authenticated = false;
                auth_retry_count = 0;
                run_recovery(epfd, false, false, a2_state_name(ev_snap.a2_state),
                             &recovery_attempts, &recovery_exhausted_logged,
                             &last_self_tx_ms, &screen_on, &st, &a2_seq);
                if (g_stop || !screen_on) {
                    continue;
                }
                if (a2_seq != 0) {
                    seen_a2_seq = a2_seq;
                }
                kbd_connected = (st == A2_CONNECTED_OK);
                idle_paused = !kbd_connected;
                if (kbd_connected) {
                    sleep_ms(AUTH_SETTLE_MS, false);
                    if (!g_stop && is_screen_on()) {
                        last_auth_attempt_ms = now_ms();
                        kbd_authenticated = run_midevauth_handshake(epfd, "unhealthy_a2_recovery",
                                                                    &last_self_tx_ms);
                        auth_retry_count = kbd_authenticated ? 0 : 1;
                    }
                    t_ms = now_ms();
                    connected_since_ms = t_ms;
                    last_activity_ms = t_ms;
                    last_pkt_sent_ms = t_ms;
                }
                continue;
            }
        }

        /* 0x28 sleep/wake notifications */
        if (ev_snap.sleep_seq != seen_sleep_seq) {
            seen_sleep_seq = ev_snap.sleep_seq;
            if (kbd_connected && !idle_paused &&
                (active_window_ms == 0 || (t_ms - last_activity_ms) < active_window_ms)) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: 0x28 sleep during active window -> sending PKT_SCREEN_ON\n");
                fflush(stderr);
                (void)send_nanodev_packet(PKT_SCREEN_ON, true, "wake_from_0x28",
                                          &last_self_tx_ms);
                last_pkt_sent_ms = now_ms();
            }
        }
        if (ev_snap.wake_seq != seen_wake_seq) {
            seen_wake_seq = ev_snap.wake_seq;
            bool is_unsolicited = ev_snap.unsolicited_wake ||
                                  idle_paused ||
                                  (t_ms >= last_self_tx_ms &&
                                   (t_ms - last_self_tx_ms) > SELF_TX_QUIET_MS);
            if (is_unsolicited) {
                last_activity_ms = t_ms;
                if (idle_paused || !kbd_connected) {
                    fprintf(stderr,
                            "sheng-kbd-keepalive: unsolicited 0x28 awake -> resuming keepalive window\n");
                    fflush(stderr);
                    idle_paused = false;
                    (void)send_nanodev_packet(PKT_SCREEN_ON, true, "0x28_awake",
                                              &last_self_tx_ms);
                    sleep_ms(PROBE_CMD_GAP_MS, false);
                    (void)send_nanodev_packet(PKT_CHECK_MCU_STATUS, false, "0x28_a1",
                                              &last_self_tx_ms);
                    last_pkt_sent_ms = now_ms();
                }
            }
        }

        /* Unexpected 0x25 0x00 (power low) while screen is genuinely ON */
        if (ev_snap.pwr_off_seq != seen_pwr_off_seq) {
            seen_pwr_off_seq = ev_snap.pwr_off_seq;
            if (kbd_connected && !idle_paused && is_screen_on()) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: unexpected 0x25 power-low while screen_on=1 -> probing\n");
                fflush(stderr);
                (void)send_nanodev_packet(PKT_SCREEN_ON, true, "pwr_low_recover",
                                          &last_self_tx_ms);
                sleep_ms(PROBE_CMD_GAP_MS, false);
                (void)send_nanodev_packet(PKT_CHECK_MCU_STATUS, false, "pwr_low_a1",
                                          &last_self_tx_ms);
                last_pkt_sent_ms = now_ms();
            }
        }

        /* Bounded retry if MiDevAuth has not yet succeeded while connected */
        if (kbd_connected && !kbd_authenticated && auth_retry_count < AUTH_MAX_RETRIES &&
            t_ms >= last_auth_attempt_ms &&
            (t_ms - last_auth_attempt_ms) >= AUTH_RETRY_INTERVAL_MS &&
            is_screen_on()) {
            last_auth_attempt_ms = t_ms;
            auth_retry_count++;
            kbd_authenticated = run_midevauth_handshake(epfd, "retry", &last_self_tx_ms);
            if (kbd_authenticated) {
                auth_retry_count = 0;
            }
            t_ms = now_ms();
        }

        /* Lightweight 1 Hz IRQ check (/sys/kernel/irq/<N>/per_cpu_count) */
        if (!have_prev_irqs || (t_ms >= last_irq_check_ms &&
                                (t_ms - last_irq_check_ms) >= POLL_SCREEN_ON_MS)) {
            uint64_t cur_wakeup = 0;
            uint64_t cur_io = 0;
            last_irq_check_ms = t_ms;
            if (read_nanosic_irqs_fast(&irq_tr, &cur_wakeup, &cur_io)) {
                if (!have_prev_irqs) {
                    prev_wakeup_irq = cur_wakeup;
                    prev_io_irq = cur_io;
                    have_prev_irqs = true;
                } else {
                    /*
                     * Bug C fix: Do NOT treat raw 8030_io_irq ticks as user activity.
                     * Keyboard G-sensor (0x64) ticks io_irq every 10-40s even on a desk;
                     * real user activity is tracked via HID input events (event8..11) so
                     * the 240s active window cleanly expires and releases 5-004c wakelock.
                     */
                    prev_io_irq = cur_io;

                    /*
                     * Bug B fix: 8030_io_wakeup also pulses on normal keypresses while active.
                     * Only issue a wake+probe when paused/disconnected/sleeping, or if wakeup_irq
                     * pulsed without any HID input event for >= WAKEUP_NO_HID_GRACE_MS.
                     */
                    if (cur_wakeup != prev_wakeup_irq) {
                        uint64_t old_wakeup = prev_wakeup_irq;
                        bool no_recent_hid = (last_hid_event_ms == 0) ||
                                             (t_ms >= last_hid_event_ms &&
                                              (t_ms - last_hid_event_ms) >= WAKEUP_NO_HID_GRACE_MS);
                        bool need_wake_action = !kbd_connected || idle_paused ||
                                                ev_snap.kbd_sleeping || no_recent_hid;
                        prev_wakeup_irq = cur_wakeup;
                        if (need_wake_action && is_screen_on() &&
                            (last_wakeup_action_ms == 0 ||
                             (t_ms >= last_wakeup_action_ms &&
                              (t_ms - last_wakeup_action_ms) >= WAKEUP_DEBOUNCE_MS))) {
                            fprintf(stderr,
                                    "sheng-kbd-keepalive: wakeup_irq pulse (%llu -> %llu, connected=%d, paused=%d, sleeping=%d, no_hid=%d) -> waking & verifying\n",
                                    (unsigned long long)old_wakeup,
                                    (unsigned long long)cur_wakeup,
                                    kbd_connected ? 1 : 0, idle_paused ? 1 : 0,
                                    ev_snap.kbd_sleeping ? 1 : 0,
                                    no_recent_hid ? 1 : 0);
                            fflush(stderr);
                            last_activity_ms = t_ms;
                            idle_paused = false;
                            (void)send_nanodev_packet(PKT_SCREEN_ON, true, "wakeup_irq",
                                                      &last_self_tx_ms);
                            sleep_ms(PROBE_CMD_GAP_MS, false);
                            (void)send_nanodev_packet(PKT_CHECK_MCU_STATUS, false,
                                                      "wakeup_irq_a1", &last_self_tx_ms);
                            t_ms = now_ms();
                            last_pkt_sent_ms = t_ms;
                            last_wakeup_action_ms = t_ms;
                            sleep_ms(PING_REPLY_WAIT_MS, false);
                            (void)read_nanosic_irqs_fast(&irq_tr, &prev_wakeup_irq, &prev_io_irq);
                        }
                    }
                }
            }
        }

        /* Reset recovery attempt counter after sustained healthy connection */
        if (kbd_connected) {
            if (connected_since_ms == 0) {
                connected_since_ms = t_ms;
            } else if ((recovery_attempts > 0 || recovery_exhausted_logged) &&
                       t_ms >= connected_since_ms &&
                       (t_ms - connected_since_ms) >= STABLE_CONNECTED_RESET_MS) {
                fprintf(stderr,
                        "sheng-kbd-keepalive: keyboard healthy >=%ums, resetting recovery_attempts=%d -> 0\n",
                        STABLE_CONNECTED_RESET_MS, recovery_attempts);
                fflush(stderr);
                recovery_attempts = 0;
                recovery_exhausted_logged = false;
            }
        } else {
            connected_since_ms = 0;
        }

        /* Adaptive screen-on keepalive */
        if (kbd_connected) {
            bool within_window = (active_window_ms == 0) ||
                                 (t_ms >= last_activity_ms &&
                                  (t_ms - last_activity_ms) < active_window_ms);
            if (within_window) {
                idle_paused = false;
                if (t_ms >= last_pkt_sent_ms &&
                    (t_ms - last_pkt_sent_ms) >= interval_ms) {
                    pthread_mutex_lock(&g_evt_mu);
                    keepalive_sent_reply_seq = g_evt.f0_ok_seq;
                    pthread_mutex_unlock(&g_evt_mu);

                    if (send_nanodev_packet(PKT_SCREEN_ON, true, "idle_keepalive",
                                            &last_self_tx_ms)) {
                        last_pkt_sent_ms = now_ms();
                        awaiting_keepalive_reply = true;
                        sleep_ms(PING_REPLY_WAIT_MS, false);
                        if (have_prev_irqs) {
                            uint64_t dummy_wake = prev_wakeup_irq;
                            uint64_t new_io = prev_io_irq;
                            if (read_nanosic_irqs_fast(&irq_tr, &dummy_wake, &new_io)) {
                                /* Only absorb io_irq from our own TX; NEVER absorb wakeup_irq! */
                                prev_io_irq = new_io;
                            }
                        }
                    }
                }
            } else if (!idle_paused) {
                idle_paused = true;
                awaiting_keepalive_reply = false;
                fprintf(stderr,
                        "sheng-kbd-keepalive: idle for %llus -> pausing periodic keepalive (allowing 5-004c wakelock release)\n",
                        (unsigned long long)(active_window_ms / 1000ULL));
                fflush(stderr);
            }
        }

        /* Compute next epoll timeout (capped at POLL_SCREEN_ON_MS = 1000ms) */
        int timeout_ms = (int)POLL_SCREEN_ON_MS;
        t_ms = now_ms();
        if (busy_retry_pending && busy_retry_at_ms > t_ms) {
            uint64_t rem = busy_retry_at_ms - t_ms;
            if (rem < (uint64_t)timeout_ms) {
                timeout_ms = (int)rem;
            }
        }
        if (awaiting_keepalive_reply) {
            uint64_t deadline = last_pkt_sent_ms + KEEPALIVE_REPLY_TIMEOUT_MS;
            if (deadline <= t_ms) {
                timeout_ms = 10;
            } else if ((deadline - t_ms) < (uint64_t)timeout_ms) {
                timeout_ms = (int)(deadline - t_ms);
            }
        }
        if (kbd_connected && !idle_paused) {
            uint64_t next_ka = last_pkt_sent_ms + interval_ms;
            if (next_ka <= t_ms) {
                timeout_ms = 10;
            } else if ((next_ka - t_ms) < (uint64_t)timeout_ms) {
                timeout_ms = (int)(next_ka - t_ms);
            }
        }

        struct epoll_event evs[8];
        int nfds = epoll_wait(epfd, evs, 8, timeout_ms);
        if (nfds > 0) {
            for (int i = 0; i < nfds; i++) {
                int fd = evs[i].data.fd;
                if (fd == g_wake_efd) {
                    drain_eventfd();
                    continue;
                }
                if ((evs[i].events & (EPOLLHUP | EPOLLERR)) != 0) {
                    need_input_refresh = true;
                    continue;
                }
                struct input_event ie[32];
                bool got_ev = false;
                while (read(fd, ie, sizeof(ie)) > 0) {
                    got_ev = true;
                }
                if (got_ev) {
                    for (size_t j = 0; j < input_watch_count; j++) {
                        if (input_watches[j].fd == fd) {
                            if (input_watches[j].role == INPUT_ROLE_ACTIVITY) {
                                input_activity = true;
                            } else if (input_watches[j].role == INPUT_ROLE_WAKEUP) {
                                input_wakeup = true;
                            }
                            break;
                        }
                    }
                }
            }
            if (need_input_refresh) {
                refresh_input_watches(epfd, input_watches, &input_watch_count);
            }
            if ((input_activity || input_wakeup) && is_screen_on()) {
                t_ms = now_ms();
                last_activity_ms = t_ms;
                if (input_activity) {
                    last_hid_event_ms = t_ms;
                }
                if (idle_paused || input_wakeup || !kbd_connected) {
                    if (idle_paused || !kbd_connected) {
                        fprintf(stderr,
                                "sheng-kbd-keepalive: %s input event -> resuming %llus keepalive window\n",
                                input_wakeup ? "wakeup" : "keyboard/touchpad",
                                (unsigned long long)(active_window_ms / 1000ULL));
                        fflush(stderr);
                    }
                    idle_paused = false;
                    if (input_wakeup || !kbd_connected ||
                        (t_ms >= last_pkt_sent_ms && (t_ms - last_pkt_sent_ms) >= WAKEUP_DEBOUNCE_MS)) {
                        (void)send_nanodev_packet(PKT_SCREEN_ON, true,
                                                  input_wakeup ? "input_wakeup" : "input_resume",
                                                  &last_self_tx_ms);
                        if (input_wakeup || !kbd_connected) {
                            sleep_ms(PROBE_CMD_GAP_MS, false);
                            (void)send_nanodev_packet(PKT_CHECK_MCU_STATUS, false,
                                                      "input_resume_a1", &last_self_tx_ms);
                        }
                        last_pkt_sent_ms = now_ms();
                    }
                }
            }
        }
    }

    fprintf(stderr, "sheng-kbd-keepalive: stopping pid=%ld\n", (long)getpid());
    fflush(stderr);
    close_nanodev_and_stop_reader();
    sheng_midevauth_reset();
    close_input_watches(epfd, input_watches, &input_watch_count);
    close(epfd);
    close(g_wake_efd);
    close(lock_fd);
    return 0;
}
