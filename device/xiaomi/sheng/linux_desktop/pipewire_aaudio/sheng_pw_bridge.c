/*
 * sheng_pw_bridge.c - PipeWire Audio/Sink to shared-memory ring bridge (Plan D3)
 *
 * Exposes a virtual PipeWire sink ("sheng_android_aaudio", 48000Hz, 2ch, F32LE,
 * low-latency 512/48000 quantum), selects it as default sink via wpctl, receives
 * an Android ASharedMemory/memfd fd over /run/sheng-hwc/audio.sock (SCM_RIGHTS),
 * copies non-silent PCM frames lock-free into a 69632-byte shared ring, and
 * emits 'P' (playing) / 'S' (2.0s silence or sink suspend) signaling bytes.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pipewire/pipewire.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <spa/param/audio/format-utils.h>
#include <spa/utils/result.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SOCK_PATH "/run/sheng-hwc/audio.sock"
#define DEFAULT_SINK_NAME "sheng_android_aaudio"
#define DEFAULT_SILENCE_MS 2000U

#define SHWC_AUDIO_MAGIC 0x53415544U /* 'SAUD' */
#define SHWC_AUDIO_HEADER_BYTES 4096U
#define SHWC_AUDIO_CAPACITY_FRAMES 8192U
#define SHWC_AUDIO_MAX_LEAD_FRAMES 2048U /* 42.7ms max ring backlog (4x 512-frame quanta) */
#define SHWC_AUDIO_SAMPLE_RATE 48000U
#define SHWC_AUDIO_CHANNELS 2U
#define SHWC_AUDIO_RING_BYTES \
    (SHWC_AUDIO_CAPACITY_FRAMES * SHWC_AUDIO_CHANNELS * (uint32_t)sizeof(float))
#define SHWC_AUDIO_SHM_SIZE (SHWC_AUDIO_HEADER_BYTES + SHWC_AUDIO_RING_BYTES)

#define SILENCE_THRESHOLD 1e-6f

struct ShwcAudioRingHeader {
    uint32_t magic;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    _Atomic uint64_t write_pos;
    _Atomic uint64_t read_pos;
    _Atomic uint32_t active;
};

_Static_assert(sizeof(struct ShwcAudioRingHeader) == 40U,
               "ShwcAudioRingHeader wire size mismatch");
_Static_assert(SHWC_AUDIO_SHM_SIZE == 69632U,
               "ShwcAudioRing SHM size must be 69632 bytes");

enum {
    EVT_PLAYING = 1U << 0,
    EVT_SUSPEND = 1U << 1,
    EVT_NODE_READY = 1U << 2,
    EVT_PW_DOWN = 1U << 3,
};

struct BridgeState {
    const char *sock_path;
    const char *sink_name;
    uint64_t silence_ns;
    bool set_default_sink;

    int epoll_fd;
    int listen_fd;
    int client_fd;
    bool client_has_shm;
    uint8_t *shm_base;
    struct ShwcAudioRingHeader *shm_hdr;
    float *shm_ring;

    int wakeup_efd;

    /* Lock-free synchronization between main thread and PipeWire RT thread */
    _Atomic int shm_ready;
    _Atomic int rt_reading_shm;
    _Atomic bool rt_playing;
    _Atomic uint64_t last_audible_ns;
    _Atomic uint32_t pending_events;
    _Atomic uint32_t pending_node_id;

    /* Main-thread state for client and wpctl retries */
    bool sent_playing;
    bool have_sent_state;
    uint32_t current_node_id;
    uint32_t default_set_node_id;
    int wpctl_retries_left;
    uint64_t next_wpctl_retry_ns;

    /* PipeWire handles */
    struct pw_thread_loop *pw_loop;
    struct pw_context *pw_ctx;
    struct pw_core *pw_core;
    struct spa_hook core_listener;
    struct pw_stream *pw_stream;
    struct spa_hook stream_listener;
    bool pw_connected;
    uint64_t next_pw_reconnect_ns;
};

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void notify_main(struct BridgeState *st, uint32_t event_bits) {
    atomic_fetch_or_explicit(&st->pending_events, event_bits, memory_order_release);
    uint64_t v = 1;
    ssize_t ignored = write(st->wakeup_efd, &v, sizeof(v));
    (void)ignored;
}

static void on_stream_state_changed(void *userdata,
                                    enum pw_stream_state old,
                                    enum pw_stream_state state,
                                    const char *error) {
    struct BridgeState *st = userdata;
    fprintf(stderr, "[pw] stream state: %s -> %s%s%s\n",
            pw_stream_state_as_string(old),
            pw_stream_state_as_string(state),
            error ? " err=" : "",
            error ? error : "");

    if (state != PW_STREAM_STATE_UNCONNECTED && state != PW_STREAM_STATE_ERROR) {
        uint32_t nid = pw_stream_get_node_id(st->pw_stream);
        if (nid != PW_ID_ANY) {
            atomic_store_explicit(&st->pending_node_id, nid, memory_order_release);
            notify_main(st, EVT_NODE_READY);
        }
    }

    if (state == PW_STREAM_STATE_PAUSED ||
        state == PW_STREAM_STATE_UNCONNECTED ||
        state == PW_STREAM_STATE_ERROR) {
        if (atomic_exchange_explicit(&st->rt_playing, false, memory_order_acq_rel)) {
            atomic_store_explicit(&st->rt_reading_shm, 1, memory_order_seq_cst);
            if (atomic_load_explicit(&st->shm_ready, memory_order_seq_cst) == 1 &&
                st->shm_hdr != NULL) {
                atomic_store_explicit(&st->shm_hdr->active, 0U, memory_order_release);
            }
            atomic_store_explicit(&st->rt_reading_shm, 0, memory_order_release);
            notify_main(st, EVT_SUSPEND);
        }
    }
}

static void on_stream_process(void *userdata) {
    struct BridgeState *st = userdata;
    struct pw_buffer *b = pw_stream_dequeue_buffer(st->pw_stream);
    if (!b) {
        return;
    }

    struct spa_buffer *buf = b->buffer;
    if (!buf || buf->n_datas < 1) {
        pw_stream_queue_buffer(st->pw_stream, b);
        return;
    }

    struct spa_data *d = &buf->datas[0];
    if (!d->data || !d->chunk || d->chunk->size == 0) {
        pw_stream_queue_buffer(st->pw_stream, b);
        return;
    }

    const uint32_t frame_bytes = SHWC_AUDIO_CHANNELS * (uint32_t)sizeof(float);
    uint32_t offset = d->chunk->offset;
    uint32_t avail_bytes = d->chunk->size;
    if (offset + avail_bytes > d->maxsize) {
        if (offset >= d->maxsize) {
            pw_stream_queue_buffer(st->pw_stream, b);
            return;
        }
        avail_bytes = d->maxsize - offset;
    }

    const float *samples = (const float *)((const uint8_t *)d->data + offset);
    uint32_t nframes = avail_bytes / frame_bytes;
    if (nframes == 0) {
        pw_stream_queue_buffer(st->pw_stream, b);
        return;
    }

    uint32_t nsamples = nframes * SHWC_AUDIO_CHANNELS;
    bool has_audio = false;
    for (uint32_t i = 0; i < nsamples; ++i) {
        float s = samples[i];
        if (s > SILENCE_THRESHOLD || s < -SILENCE_THRESHOLD) {
            has_audio = true;
            break;
        }
    }

    uint64_t now = monotonic_ns();
    bool was_playing = atomic_load_explicit(&st->rt_playing, memory_order_acquire);
    bool is_playing = was_playing;
    bool emit_p = false;
    bool emit_s = false;

    if (has_audio) {
        atomic_store_explicit(&st->last_audible_ns, now, memory_order_release);
        if (!was_playing) {
            atomic_store_explicit(&st->rt_playing, true, memory_order_release);
            is_playing = true;
            emit_p = true;
        }
    } else if (was_playing) {
        uint64_t last_ns = atomic_load_explicit(&st->last_audible_ns, memory_order_acquire);
        if (now >= last_ns && (now - last_ns) >= st->silence_ns) {
            atomic_store_explicit(&st->rt_playing, false, memory_order_release);
            is_playing = false;
            emit_s = true;
        }
    }

    if (is_playing || emit_s) {
        atomic_store_explicit(&st->rt_reading_shm, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&st->shm_ready, memory_order_seq_cst) == 1 &&
            st->shm_hdr != NULL && st->shm_ring != NULL) {
            struct ShwcAudioRingHeader *hdr = st->shm_hdr;
            if (is_playing) {
                uint32_t cap = hdr->capacity_frames;
                uint32_t max_lead = (cap < SHWC_AUDIO_MAX_LEAD_FRAMES) ? cap : SHWC_AUDIO_MAX_LEAD_FRAMES;
                uint64_t w = atomic_load_explicit(&hdr->write_pos, memory_order_relaxed);
                uint64_t r = atomic_load_explicit(&hdr->read_pos, memory_order_acquire);
                if (w < r) {
                    w = r;
                }
                uint64_t used = w - r;
                uint64_t free_frames = (used < max_lead) ? ((uint64_t)max_lead - used) : 0ULL;
                const float *src = samples;
                uint32_t to_write = nframes;
                if ((uint64_t)to_write > free_frames) {
                    /* Drop oldest portion in this burst if ring is nearly full, never overwriting unread frames */
                    uint32_t drop = (uint32_t)((uint64_t)to_write - free_frames);
                    src += (size_t)drop * SHWC_AUDIO_CHANNELS;
                    to_write = (uint32_t)free_frames;
                }
                if (to_write > 0 && cap > 0) {
                    uint32_t pos = (uint32_t)(w % cap);
                    uint32_t first = cap - pos;
                    if (first >= to_write) {
                        memcpy(&st->shm_ring[(size_t)pos * SHWC_AUDIO_CHANNELS],
                               src,
                               (size_t)to_write * frame_bytes);
                    } else {
                        memcpy(&st->shm_ring[(size_t)pos * SHWC_AUDIO_CHANNELS],
                               src,
                               (size_t)first * frame_bytes);
                        memcpy(&st->shm_ring[0],
                               src + (size_t)first * SHWC_AUDIO_CHANNELS,
                               (size_t)(to_write - first) * frame_bytes);
                    }
                    atomic_store_explicit(&hdr->write_pos, w + to_write, memory_order_release);
                }
                atomic_store_explicit(&hdr->active, 1U, memory_order_release);
            } else if (emit_s) {
                atomic_store_explicit(&hdr->active, 0U, memory_order_release);
            }
        }
        atomic_store_explicit(&st->rt_reading_shm, 0, memory_order_release);
    }

    if (emit_p) {
        notify_main(st, EVT_PLAYING);
    } else if (emit_s) {
        notify_main(st, EVT_SUSPEND);
    }

    pw_stream_queue_buffer(st->pw_stream, b);
}

static const struct pw_stream_events g_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_stream_state_changed,
    .process = on_stream_process,
};

static void on_core_error(void *userdata,
                          uint32_t id,
                          int seq,
                          int res,
                          const char *message) {
    struct BridgeState *st = userdata;
    fprintf(stderr, "[pw] core error id=%u seq=%d res=%d (%s): %s\n",
            id, seq, res, spa_strerror(res), message ? message : "");
    if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET || res == -ESHUTDOWN)) {
        notify_main(st, EVT_PW_DOWN);
    }
}

static const struct pw_core_events g_core_events = {
    PW_VERSION_CORE_EVENTS,
    .error = on_core_error,
};

static void pw_disconnect(struct BridgeState *st) {
    if (st->pw_loop) {
        pw_thread_loop_stop(st->pw_loop);
    }
    if (st->pw_stream) {
        spa_hook_remove(&st->stream_listener);
        pw_stream_destroy(st->pw_stream);
        st->pw_stream = NULL;
    }
    if (st->pw_core) {
        spa_hook_remove(&st->core_listener);
        pw_core_disconnect(st->pw_core);
        st->pw_core = NULL;
    }
    if (st->pw_ctx) {
        pw_context_destroy(st->pw_ctx);
        st->pw_ctx = NULL;
    }
    if (st->pw_loop) {
        pw_thread_loop_destroy(st->pw_loop);
        st->pw_loop = NULL;
    }
    st->pw_connected = false;
    st->current_node_id = PW_ID_ANY;
    st->default_set_node_id = PW_ID_ANY;

    if (atomic_exchange_explicit(&st->rt_playing, false, memory_order_acq_rel)) {
        atomic_store_explicit(&st->rt_reading_shm, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&st->shm_ready, memory_order_seq_cst) == 1 &&
            st->shm_hdr != NULL) {
            atomic_store_explicit(&st->shm_hdr->active, 0U, memory_order_release);
        }
        atomic_store_explicit(&st->rt_reading_shm, 0, memory_order_release);
        notify_main(st, EVT_SUSPEND);
    }
}

static bool pw_try_connect(struct BridgeState *st) {
    if (st->pw_connected) {
        return true;
    }

    st->pw_loop = pw_thread_loop_new("sheng-pw-loop", NULL);
    if (!st->pw_loop) {
        return false;
    }

    st->pw_ctx = pw_context_new(pw_thread_loop_get_loop(st->pw_loop), NULL, 0);
    if (!st->pw_ctx) {
        pw_disconnect(st);
        return false;
    }

    st->pw_core = pw_context_connect(st->pw_ctx, NULL, 0);
    if (!st->pw_core) {
        pw_disconnect(st);
        return false;
    }

    pw_core_add_listener(st->pw_core, &st->core_listener, &g_core_events, st);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CLASS, "Audio/Sink",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_NODE_NAME, st->sink_name,
        PW_KEY_NODE_DESCRIPTION, "Sheng Android AAudio",
        PW_KEY_NODE_NICK, "Android AAudio",
        PW_KEY_NODE_LATENCY, "512/48000",
        PW_KEY_NODE_RATE, "1/48000",
        PW_KEY_AUDIO_RATE, "48000",
        PW_KEY_AUDIO_CHANNELS, "2",
        PW_KEY_AUDIO_FORMAT, "F32LE",
        "audio.position", "FL,FR",
        PW_KEY_NODE_VIRTUAL, "true",
        "node.pause-on-idle", "true",
        "session.suspend-timeout-seconds", "3",
        PW_KEY_PRIORITY_SESSION, "2000",
        NULL);
    if (!props) {
        pw_disconnect(st);
        return false;
    }

    st->pw_stream = pw_stream_new(st->pw_core, st->sink_name, props);
    if (!st->pw_stream) {
        pw_disconnect(st);
        return false;
    }

    pw_stream_add_listener(st->pw_stream, &st->stream_listener, &g_stream_events, st);

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
        .format = SPA_AUDIO_FORMAT_F32_LE,
        .rate = SHWC_AUDIO_SAMPLE_RATE,
        .channels = SHWC_AUDIO_CHANNELS,
        .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR });
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    int res = pw_stream_connect(
        st->pw_stream,
        PW_DIRECTION_INPUT,
        PW_ID_ANY,
        (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                               PW_STREAM_FLAG_MAP_BUFFERS |
                               PW_STREAM_FLAG_RT_PROCESS),
        params,
        1);
    if (res < 0) {
        fprintf(stderr, "[pw] stream connect failed: %s\n", spa_strerror(res));
        pw_disconnect(st);
        return false;
    }

    if (pw_thread_loop_start(st->pw_loop) < 0) {
        fprintf(stderr, "[pw] failed to start thread loop\n");
        pw_disconnect(st);
        return false;
    }

    st->pw_connected = true;
    fprintf(stderr, "[pw] connected virtual sink '%s' (48000Hz 2ch F32LE, latency 512/48000)\n",
            st->sink_name);
    return true;
}

static bool run_wpctl_set_default(uint32_t node_id) {
    char id_str[32];
    snprintf(id_str, sizeof(id_str), "%u", node_id);

    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        const char *argv[] = {"wpctl", "set-default", id_str, NULL};
        execvp("wpctl", (char *const *)argv);
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return false;
        }
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void release_shm(struct BridgeState *st) {
    atomic_store_explicit(&st->shm_ready, 0, memory_order_seq_cst);
    while (atomic_load_explicit(&st->rt_reading_shm, memory_order_seq_cst) != 0) {
        struct timespec ts = {0, 100000};
        nanosleep(&ts, NULL);
    }
    if (st->shm_hdr != NULL) {
        atomic_store_explicit(&st->shm_hdr->active, 0U, memory_order_release);
    }
    if (st->shm_base != NULL) {
        munmap(st->shm_base, SHWC_AUDIO_SHM_SIZE);
    }
    st->shm_base = NULL;
    st->shm_hdr = NULL;
    st->shm_ring = NULL;
    st->client_has_shm = false;
}

static void close_client(struct BridgeState *st) {
    if (st->client_fd >= 0) {
        epoll_ctl(st->epoll_fd, EPOLL_CTL_DEL, st->client_fd, NULL);
        close(st->client_fd);
        st->client_fd = -1;
    }
    release_shm(st);
    st->sent_playing = false;
    st->have_sent_state = false;
}

static void send_client_byte(struct BridgeState *st, char ch) {
    if (st->client_fd < 0 || !st->client_has_shm) {
        return;
    }
    ssize_t n = send(st->client_fd, &ch, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n == 1) {
        st->sent_playing = (ch == 'P');
        st->have_sent_state = true;
        fprintf(stderr, "[sock] sent '%c' to Android client\n", ch);
    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        fprintf(stderr, "[sock] send('%c') failed (%s), closing client\n", ch, strerror(errno));
        close_client(st);
    }
}

static void attach_shm_fd(struct BridgeState *st, int shm_fd) {
    struct stat sb;
    if (fstat(shm_fd, &sb) < 0) {
        fprintf(stderr, "[shm] fstat failed: %s\n", strerror(errno));
        close(shm_fd);
        close_client(st);
        return;
    }
    off_t shm_size = sb.st_size;
    if (shm_size == 0 && S_ISCHR(sb.st_mode)) {
        int ashmem_sz = ioctl(shm_fd, _IO(0x77, 4)); /* ASHMEM_GET_SIZE */
        if (ashmem_sz > 0) {
            shm_size = (off_t)ashmem_sz;
        }
    }
    if (shm_size < (off_t)SHWC_AUDIO_SHM_SIZE) {
        fprintf(stderr, "[shm] shm fd too small (%lld < %u, mode=0%o)\n",
                (long long)shm_size, SHWC_AUDIO_SHM_SIZE, (unsigned int)sb.st_mode);
        close(shm_fd);
        close_client(st);
        return;
    }

    void *map = mmap(NULL, SHWC_AUDIO_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    close(shm_fd);
    if (map == MAP_FAILED) {
        fprintf(stderr, "[shm] mmap failed: %s\n", strerror(errno));
        close_client(st);
        return;
    }

    struct ShwcAudioRingHeader *hdr = (struct ShwcAudioRingHeader *)map;
    if (hdr->magic != SHWC_AUDIO_MAGIC ||
        hdr->sample_rate != SHWC_AUDIO_SAMPLE_RATE ||
        hdr->channels != SHWC_AUDIO_CHANNELS ||
        hdr->capacity_frames != SHWC_AUDIO_CAPACITY_FRAMES) {
        fprintf(stderr,
                "[shm] invalid header magic=0x%08x rate=%u ch=%u cap=%u\n",
                hdr->magic, hdr->sample_rate, hdr->channels, hdr->capacity_frames);
        munmap(map, SHWC_AUDIO_SHM_SIZE);
        close_client(st);
        return;
    }

    release_shm(st);
    st->shm_base = (uint8_t *)map;
    st->shm_hdr = hdr;
    st->shm_ring = (float *)(st->shm_base + SHWC_AUDIO_HEADER_BYTES);
    st->client_has_shm = true;

    bool currently_playing = atomic_load_explicit(&st->rt_playing, memory_order_acquire);
    atomic_store_explicit(&hdr->active, currently_playing ? 1U : 0U, memory_order_release);
    atomic_store_explicit(&st->shm_ready, 1, memory_order_seq_cst);

    fprintf(stderr, "[shm] attached 69632B ring (magic=0x%08x write=%llu read=%llu active=%u)\n",
            hdr->magic,
            (unsigned long long)atomic_load_explicit(&hdr->write_pos, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&hdr->read_pos, memory_order_relaxed),
            currently_playing ? 1U : 0U);

    if (currently_playing) {
        send_client_byte(st, 'P');
    }
}

static void handle_client_io(struct BridgeState *st, uint32_t events) {
    if (events & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) {
        fprintf(stderr, "[sock] client disconnected (events=0x%x)\n", events);
        close_client(st);
        return;
    }

    for (;;) {
        uint8_t buf[128];
        uint8_t cbuf[CMSG_SPACE(sizeof(int) * 4)];
        struct iovec iov = {.iov_base = buf, .iov_len = sizeof(buf)};
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);

        ssize_t n = recvmsg(st->client_fd, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            fprintf(stderr, "[sock] recvmsg error: %s\n", strerror(errno));
            close_client(st);
            return;
        }
        if (n == 0) {
            fprintf(stderr, "[sock] client EOF\n");
            close_client(st);
            return;
        }

        int received_fd = -1;
        for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cm->cmsg_len - CMSG_LEN(0);
                size_t count = data_len / sizeof(int);
                int *fds = (int *)CMSG_DATA(cm);
                for (size_t i = 0; i < count; ++i) {
                    if (received_fd < 0) {
                        received_fd = fds[i];
                    } else {
                        close(fds[i]);
                    }
                }
            }
        }

        if (received_fd >= 0) {
            attach_shm_fd(st, received_fd);
            if (st->client_fd < 0) {
                return;
            }
        }
    }
}

static void accept_client(struct BridgeState *st) {
    for (;;) {
        int cfd = accept4(st->listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            fprintf(stderr, "[sock] accept4 failed: %s\n", strerror(errno));
            break;
        }

        if (st->client_fd >= 0) {
            fprintf(stderr, "[sock] replacing previous audio client\n");
            close_client(st);
        }

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR;
        ev.data.fd = cfd;
        if (epoll_ctl(st->epoll_fd, EPOLL_CTL_ADD, cfd, &ev) < 0) {
            close(cfd);
            continue;
        }
        st->client_fd = cfd;
        st->sent_playing = false;
        st->have_sent_state = false;
        fprintf(stderr, "[sock] accepted audio client fd=%d\n", cfd);
    }
}

static bool setup_listen_socket(struct BridgeState *st) {
    /* Ensure parent dir exists if possible */
    const char *slash = strrchr(st->sock_path, '/');
    if (slash && slash > st->sock_path) {
        size_t dir_len = (size_t)(slash - st->sock_path);
        char *dir = strndup(st->sock_path, dir_len);
        if (dir) {
            mkdir(dir, 0777);
            chmod(dir, 0777);
            free(dir);
        }
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "[sock] socket() failed: %s\n", strerror(errno));
        return false;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(st->sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[sock] path too long: %s\n", st->sock_path);
        close(fd);
        return false;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", st->sock_path);
    unlink(st->sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[sock] bind(%s) failed: %s\n", st->sock_path, strerror(errno));
        close(fd);
        return false;
    }
    if (chmod(st->sock_path, 0666) < 0) {
        fprintf(stderr, "[sock] chmod(%s, 0666) failed: %s\n", st->sock_path, strerror(errno));
    }
    if (listen(fd, 4) < 0) {
        fprintf(stderr, "[sock] listen failed: %s\n", strerror(errno));
        close(fd);
        return false;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (epoll_ctl(st->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        close(fd);
        return false;
    }

    st->listen_fd = fd;
    fprintf(stderr, "[sock] listening on %s (mode 0666)\n", st->sock_path);
    return true;
}

static void process_events(struct BridgeState *st) {
    uint32_t ev = atomic_exchange_explicit(&st->pending_events, 0U, memory_order_acq_rel);

    if (ev & EVT_NODE_READY) {
        uint32_t nid = atomic_load_explicit(&st->pending_node_id, memory_order_acquire);
        if (nid != PW_ID_ANY && nid != st->current_node_id) {
            st->current_node_id = nid;
            st->default_set_node_id = PW_ID_ANY;
            st->wpctl_retries_left = 20;
            st->next_wpctl_retry_ns = monotonic_ns();
        }
    }

    if ((ev & EVT_PLAYING) || (ev & EVT_SUSPEND)) {
        bool playing_now = atomic_load_explicit(&st->rt_playing, memory_order_acquire);
        if (playing_now) {
            if (!st->sent_playing || !st->have_sent_state) {
                send_client_byte(st, 'P');
            }
        } else {
            if (st->sent_playing || !st->have_sent_state) {
                if (st->have_sent_state) {
                    send_client_byte(st, 'S');
                }
            }
        }
    }

    if (ev & EVT_PW_DOWN) {
        fprintf(stderr, "[pw] connection lost, scheduling reconnect\n");
        pw_disconnect(st);
        st->next_pw_reconnect_ns = monotonic_ns() + 500000000ULL;
    }
}

static void print_usage(const char *argv0) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --sock <path>         UNIX socket path (default: %s)\n"
            "  --sink-name <name>    PipeWire sink node name (default: %s)\n"
            "  --silence-ms <ms>     Silence timeout before 'S' (default: %u)\n"
            "  --no-default          Do not call wpctl set-default\n"
            "  --help                Show this help\n",
            argv0, DEFAULT_SOCK_PATH, DEFAULT_SINK_NAME, DEFAULT_SILENCE_MS);
}

static int compute_epoll_timeout_ms(const struct BridgeState *st) {
    uint64_t now = monotonic_ns();
    int timeout_ms = -1;

    if (atomic_load_explicit(&st->rt_playing, memory_order_acquire)) {
        uint64_t last_ns = atomic_load_explicit(&st->last_audible_ns, memory_order_acquire);
        uint64_t deadline = last_ns + st->silence_ns;
        int rem = (now >= deadline) ? 0 : (int)((deadline - now + 999999ULL) / 1000000ULL);
        if (rem < 50) {
            rem = 50;
        } else if (rem > 200) {
            rem = 200;
        }
        timeout_ms = rem;
    }

    if (!st->pw_connected) {
        int rem = (now >= st->next_pw_reconnect_ns)
            ? 0
            : (int)((st->next_pw_reconnect_ns - now + 999999ULL) / 1000000ULL);
        if (rem > 1000) {
            rem = 1000;
        }
        if (timeout_ms < 0 || rem < timeout_ms) {
            timeout_ms = rem;
        }
    }

    if (st->set_default_sink &&
        st->pw_connected &&
        st->current_node_id != PW_ID_ANY &&
        st->default_set_node_id != st->current_node_id &&
        st->wpctl_retries_left > 0) {
        int rem = (now >= st->next_wpctl_retry_ns)
            ? 0
            : (int)((st->next_wpctl_retry_ns - now + 999999ULL) / 1000000ULL);
        if (rem > 300) {
            rem = 300;
        }
        if (timeout_ms < 0 || rem < timeout_ms) {
            timeout_ms = rem;
        }
    }

    return timeout_ms;
}

int main(int argc, char **argv) {
    struct BridgeState st;
    memset(&st, 0, sizeof(st));
    st.sock_path = DEFAULT_SOCK_PATH;
    st.sink_name = DEFAULT_SINK_NAME;
    st.silence_ns = (uint64_t)DEFAULT_SILENCE_MS * 1000000ULL;
    st.set_default_sink = true;
    st.epoll_fd = -1;
    st.listen_fd = -1;
    st.client_fd = -1;
    st.wakeup_efd = -1;
    st.current_node_id = PW_ID_ANY;
    st.default_set_node_id = PW_ID_ANY;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) {
            st.sock_path = argv[++i];
        } else if (strcmp(argv[i], "--sink-name") == 0 && i + 1 < argc) {
            st.sink_name = argv[++i];
        } else if (strcmp(argv[i], "--silence-ms") == 0 && i + 1 < argc) {
            long ms = strtol(argv[++i], NULL, 10);
            if (ms < 100) {
                ms = 100;
            }
            st.silence_ns = (uint64_t)ms * 1000000ULL;
        } else if (strcmp(argv[i], "--no-default") == 0) {
            st.set_default_sink = false;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (!xdg || !xdg[0]) {
        setenv("XDG_RUNTIME_DIR", "/tmp/xdg-runtime-droid", 1);
    }

    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    pw_init(&argc, &argv);

    st.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    st.wakeup_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (st.epoll_fd < 0 || st.wakeup_efd < 0) {
        fprintf(stderr, "[init] epoll/eventfd failed: %s\n", strerror(errno));
        return 1;
    }

    struct epoll_event wev;
    memset(&wev, 0, sizeof(wev));
    wev.events = EPOLLIN;
    wev.data.fd = st.wakeup_efd;
    if (epoll_ctl(st.epoll_fd, EPOLL_CTL_ADD, st.wakeup_efd, &wev) < 0) {
        return 1;
    }

    if (!setup_listen_socket(&st)) {
        return 1;
    }

    if (!pw_try_connect(&st)) {
        fprintf(stderr, "[pw] initial PipeWire connect failed; retrying periodically\n");
        st.next_pw_reconnect_ns = monotonic_ns() + 500000000ULL;
    }

    while (!g_stop) {
        struct epoll_event events[8];
        int timeout_ms = compute_epoll_timeout_ms(&st);
        int n = epoll_wait(st.epoll_fd, events, 8, timeout_ms);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            if (fd == st.wakeup_efd) {
                uint64_t val = 0;
                while (read(st.wakeup_efd, &val, sizeof(val)) > 0) {
                }
                process_events(&st);
            } else if (fd == st.listen_fd) {
                accept_client(&st);
            } else if (fd == st.client_fd) {
                handle_client_io(&st, events[i].events);
            }
        }

        uint64_t now = monotonic_ns();

        /* Periodic silence fallback in case PipeWire stops invoking on_process */
        if (atomic_load_explicit(&st.rt_playing, memory_order_acquire)) {
            uint64_t last_ns = atomic_load_explicit(&st.last_audible_ns, memory_order_acquire);
            if (now >= last_ns && (now - last_ns) >= st.silence_ns) {
                if (atomic_exchange_explicit(&st.rt_playing, false, memory_order_acq_rel)) {
                    atomic_store_explicit(&st.rt_reading_shm, 1, memory_order_seq_cst);
                    if (atomic_load_explicit(&st.shm_ready, memory_order_seq_cst) == 1 &&
                        st.shm_hdr != NULL) {
                        atomic_store_explicit(&st.shm_hdr->active, 0U, memory_order_release);
                    }
                    atomic_store_explicit(&st.rt_reading_shm, 0, memory_order_release);
                    if (st.sent_playing) {
                        send_client_byte(&st, 'S');
                    }
                }
            }
        }

        /* Reconnect PipeWire if down */
        if (!st.pw_connected && now >= st.next_pw_reconnect_ns) {
            if (!pw_try_connect(&st)) {
                st.next_pw_reconnect_ns = now + 1000000000ULL;
            }
        }

        /* Make our virtual sink default via wpctl once WirePlumber indexes the node */
        if (st.set_default_sink &&
            st.pw_connected &&
            st.current_node_id != PW_ID_ANY &&
            st.default_set_node_id != st.current_node_id &&
            st.wpctl_retries_left > 0 &&
            now >= st.next_wpctl_retry_ns) {
            if (run_wpctl_set_default(st.current_node_id)) {
                st.default_set_node_id = st.current_node_id;
                st.wpctl_retries_left = 0;
                fprintf(stderr, "[wpctl] set default sink node_id=%u\n", st.current_node_id);
            } else {
                st.wpctl_retries_left--;
                st.next_wpctl_retry_ns = now + 300000000ULL;
            }
        }
    }

    close_client(&st);
    pw_disconnect(&st);
    if (st.listen_fd >= 0) {
        close(st.listen_fd);
        unlink(st.sock_path);
    }
    if (st.wakeup_efd >= 0) {
        close(st.wakeup_efd);
    }
    if (st.epoll_fd >= 0) {
        close(st.epoll_fd);
    }
    pw_deinit();
    return 0;
}
