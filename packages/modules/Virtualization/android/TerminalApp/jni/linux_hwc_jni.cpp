#define LOG_TAG "LinuxHwcJni"

#include <android/choreographer.h>
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <android/performance_hint.h>
#include <android/sharedmem.h>
#include <android/surface_control.h>
#include <jni.h>
#include <vndk/hardware_buffer.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr uint32_t kShwcMagic = 0x53485743u;  // 'SHWC'
constexpr uint32_t kDefaultWidth = 3048;
constexpr uint32_t kDefaultHeight = 2032;
constexpr uint32_t kSlotCount = 4;
constexpr uint32_t kDefaultRefreshMhz = 144000;
constexpr uint32_t kDefaultScaleX1000 = 2000;
constexpr uint64_t kDefaultPeriodNs = 6944444ULL;
constexpr uint32_t kMinSurfaceWidth = 320;
constexpr uint32_t kMinSurfaceHeight = 200;
constexpr uint32_t kMaxSurfaceWidth = 4096;
constexpr uint32_t kMaxSurfaceHeight = 4096;

constexpr uint32_t kDrmFormatXbgr8888 = 0x34324258u;
constexpr uint32_t kDrmFormatAbgr8888 = 0x34324241u;
constexpr uint32_t kDrmFormatXrgb8888 = 0x34325258u;
constexpr uint32_t kDrmFormatArgb8888 = 0x34325241u;
constexpr uint64_t kDrmModLinear = 0ULL;
constexpr uint64_t kDrmModQcomCompressed = 0x0500000000000001ULL;

constexpr int32_t kQtiPrivateHandleMagic = 0x676d736d;  // 'gmsm'
constexpr uint32_t kQtiPrivFlagsUbwcAligned = 0x08000000u;

constexpr uint16_t kTypeSwapchainInit = 1;
constexpr uint16_t kTypeReleaseSlot = 2;
constexpr uint16_t kTypeTouchEvent = 3;
constexpr uint16_t kTypeClipboardSet = 4;
constexpr uint16_t kTypeImeCommit = 5;
constexpr uint16_t kTypeUnlockedKeyMouse = 6;
constexpr uint16_t kTypeDirectBufAck = 7;
constexpr uint16_t kTypeReleaseDirectBuf = 8;
constexpr uint16_t kTypeCursorInit = 9;
constexpr uint16_t kTypeCursorRelease = 10;
constexpr uint16_t kTypePresentFrame = 101;
constexpr uint16_t kTypeClipboardNotify = 102;
constexpr uint16_t kTypeRegisterDirectBuf = 103;
constexpr uint16_t kTypeUnregisterDirectBuf = 104;
constexpr uint16_t kTypePresentDirectBuf = 105;
constexpr uint16_t kTypeCursorUpdate = 106;
constexpr uint16_t kTypePresentLayers = 107;
constexpr uint16_t kTypeSetNightLight = 108;

constexpr uint32_t kCursorSlotCount = 3;
constexpr uint32_t kCursorBufferSize = 128;
constexpr uint32_t kMaxDirectPlanes = 4;
constexpr uint32_t kPlaneFlagOpaque = 1u << 0;
constexpr uint32_t kPlaneFlagReuseBuf = 1u << 1;

constexpr uint64_t kVsyncIdlePauseNs = 300000000ULL;         // 300ms static idle -> pause Choreo/timerfd (0 wakes/s)
constexpr uint64_t kFrameRateVoteDropNs = 800000000ULL;      // 800ms static idle -> drop to 0Hz vote (SF -> 30Hz)
constexpr uint64_t kInputHighHzHoldNs = 1500000000ULL;       // 1500ms input quiet -> automatic 60Hz step-down
constexpr uint64_t kIdleLow30HoldNs = 2000000000ULL;         // 2000ms input quiet before allowing 30Hz idle tier
constexpr uint64_t kPresentWindowNs = 350000000ULL;          // 350ms frame-cadence observation window
constexpr uint64_t kLow30EnterQuietNs = 1000000000ULL;       // 1000ms sustained <=23 FPS before 60Hz -> 30Hz step-down
constexpr float kAdaptiveLowFps = 60.0f;
constexpr float kAdaptiveIdleFps = 30.0f;
constexpr float kLow30EnterMaxFps = 23.0f;                   // Matches KWin 15-20Hz idle web pacing (keeps 24/30fps video at 60Hz)
constexpr float kLow30ExitMinFps = 26.5f;                    // Anti-trap: 60fps video starting at 30Hz VSync exits in <=350ms
constexpr uint64_t kAdaptiveLowPeriodNs = 16666667ULL;       // 60.00 Hz period
constexpr uint64_t kAdaptiveIdlePeriodNs = 33333333ULL;      // 30.00 Hz period
constexpr uint64_t kAdaptiveLowGateMinNs = 14500000ULL;      // 60Hz defense-in-depth VSync gate (passes 60Hz 1:1)
constexpr uint64_t kChoreoSwPaceMarginNs = 2000000ULL;       // Avoid spinning Choreographer when hw VSync is >2ms faster than target
constexpr uint64_t kPerfBurstPingIntervalNs = 300000000ULL;  // <=3.3Hz fire-and-forget burst ping

enum class AdaptiveTier : uint8_t {
    Peak = 0,
    Low60 = 1,
    Low30 = 2,
};
constexpr size_t kBufferReleasePoolSize = 32;
constexpr size_t kMaxDirectBufs = 32;
constexpr size_t kMaxDirectTemplates = 12;
constexpr size_t kVsyncShmSize = 4096;
constexpr size_t kMaxPayloadBytes = 4u * 1024u * 1024u;
constexpr int kMaxAncillaryFds = 8;
constexpr int kSocketBufBytes = 256 * 1024;
constexpr int kSocketSendTimeoutMs = 250;
constexpr uint64_t kExtPllSampleStride = 16;

struct ShwcMsgHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t fd_count;
    uint32_t payload_len;
};
static_assert(sizeof(ShwcMsgHeader) == 12, "ShwcMsgHeader size mismatch");

struct ShwcSlotDesc {
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcSlotDesc) == 16, "ShwcSlotDesc size mismatch");

struct ShwcSwapchainInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    uint32_t refresh_mhz;
    uint32_t scale_x1000;
    ShwcSlotDesc slots[kSlotCount];
};
static_assert(sizeof(ShwcSwapchainInit) == 88, "ShwcSwapchainInit size mismatch");

struct ShwcPresentFrame {
    uint32_t slot_index;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentFrame) == 20, "ShwcPresentFrame size mismatch");

struct ShwcReleaseSlot {
    uint32_t slot_index;
};
static_assert(sizeof(ShwcReleaseSlot) == 4, "ShwcReleaseSlot size mismatch");

struct ShwcRegisterDirectBuf {
    uint32_t buf_id;
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcRegisterDirectBuf) == 32, "ShwcRegisterDirectBuf size mismatch");

struct ShwcUnregisterDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcUnregisterDirectBuf) == 4, "ShwcUnregisterDirectBuf size mismatch");

struct ShwcPresentDirectBuf {
    uint32_t buf_id;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentDirectBuf) == 20, "ShwcPresentDirectBuf size mismatch");

struct ShwcDirectBufAck {
    uint32_t buf_id;
    uint32_t status;
};
static_assert(sizeof(ShwcDirectBufAck) == 8, "ShwcDirectBufAck size mismatch");

struct ShwcReleaseDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcReleaseDirectBuf) == 4, "ShwcReleaseDirectBuf size mismatch");

struct ShwcCursorInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    ShwcSlotDesc slots[kCursorSlotCount];
};
static_assert(sizeof(ShwcCursorInit) == 64, "ShwcCursorInit size mismatch");

struct ShwcCursorUpdate {
    uint32_t visible;
    int32_t x;
    int32_t y;
    uint32_t slot_index;
    uint32_t has_new_buffer;
};
static_assert(sizeof(ShwcCursorUpdate) == 20, "ShwcCursorUpdate size mismatch");

struct ShwcLayerDesc {
    uint32_t buf_id;
    uint32_t flags;
    int32_t src_x;
    int32_t src_y;
    int32_t src_w;
    int32_t src_h;
    int32_t dst_x;
    int32_t dst_y;
    int32_t dst_w;
    int32_t dst_h;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
    float alpha;
    uint32_t reserved;
};
static_assert(sizeof(ShwcLayerDesc) == 64, "ShwcLayerDesc size mismatch");

struct ShwcPresentLayers {
    uint32_t layer_count;
    uint32_t flags;
    ShwcLayerDesc layers[kMaxDirectPlanes];
};
static_assert(sizeof(ShwcPresentLayers) == 8 + 64 * kMaxDirectPlanes,
              "ShwcPresentLayers size mismatch");

struct ShwcSetNightLight {
    uint32_t active;
    uint32_t temperature;
    float r;
    float g;
    float b;
};
static_assert(sizeof(ShwcSetNightLight) == 20, "ShwcSetNightLight size mismatch");

struct ShwcTouchEvent {
    uint32_t action;
    int32_t pointer_id;
    float x_norm;
    float y_norm;
    uint64_t time_ns;
};
static_assert(sizeof(ShwcTouchEvent) == 24, "ShwcTouchEvent size mismatch");

struct ShwcUnlockedKeyMouse {
    uint32_t kind;
    int32_t code_or_btn;
    int32_t state;
    float x_norm;
    float y_norm;
    float axis_v;
    float axis_h;
};
static_assert(sizeof(ShwcUnlockedKeyMouse) == 28, "ShwcUnlockedKeyMouse size mismatch");

struct ShwcVsyncShm {
    std::atomic<uint64_t> frame_time_ns;
    std::atomic<uint64_t> period_ns;
    std::atomic<uint64_t> seq;
    std::atomic<uint32_t> display_visible;
};
static_assert(sizeof(ShwcVsyncShm) <= kVsyncShmSize, "ShwcVsyncShm exceeds page");

struct MuxControlMsg {
    uint8_t grab_enable;
    uint8_t reserved[3];
};
static_assert(sizeof(MuxControlMsg) == 4, "MuxControlMsg size mismatch");

struct MuxHotkeyEvent {
    uint32_t hotkey_id;
};
static_assert(sizeof(MuxHotkeyEvent) == 4, "MuxHotkeyEvent size mismatch");

uint64_t MonotonicNowNs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL +
           static_cast<uint64_t>(ts.tv_nsec);
}

pid_t GetCurrentTid() {
    return static_cast<pid_t>(syscall(SYS_gettid));
}

void ConfigureThreadPriority(const char* name, int target_nice) {
    if (name) {
        pthread_setname_np(pthread_self(), name);
    }
    if (setpriority(PRIO_PROCESS, 0, target_nice) != 0 && target_nice < -10) {
        setpriority(PRIO_PROCESS, 0, -10);
    }
}

void CloseFdSafe(int* fd) {
    if (*fd >= 0) {
        close(*fd);
        *fd = -1;
    }
}

void CloseFds(std::vector<int>& fds) {
    for (int fd : fds) {
        if (fd >= 0) {
            close(fd);
        }
    }
    fds.clear();
}

int ConnectUnixSocket(const std::string& path, int snd_timeout_ms = kSocketSendTimeoutMs) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    int buf_sz = kSocketBufBytes;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    if (snd_timeout_ms > 0) {
        struct timeval tv {
                .tv_sec = snd_timeout_ms / 1000,
                .tv_usec = (snd_timeout_ms % 1000) * 1000,
        };
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

class StreamRxBuffer {
public:
    StreamRxBuffer() { buf_.reserve(8192); }
    ~StreamRxBuffer() { Clear(); }

    void Clear() {
        buf_.clear();
        head_ = 0;
        while (!fds_.empty()) {
            if (fds_.front() >= 0) {
                close(fds_.front());
            }
            fds_.pop_front();
        }
    }

    size_t AvailableBytes() const { return buf_.size() - head_; }
    size_t AvailableFds() const { return fds_.size(); }
    const uint8_t* Data() const { return buf_.data() + head_; }

    void ConsumeBytes(size_t n) {
        head_ += n;
        if (head_ >= buf_.size()) {
            buf_.clear();
            head_ = 0;
        } else if (head_ >= 4096) {
            const size_t rem = buf_.size() - head_;
            memmove(buf_.data(), buf_.data() + head_, rem);
            buf_.resize(rem);
            head_ = 0;
        }
    }

    int PopFd() {
        if (fds_.empty()) {
            return -1;
        }
        int fd = fds_.front();
        fds_.pop_front();
        return fd;
    }

    void DiscardFds(size_t count) {
        while (count > 0 && !fds_.empty()) {
            int fd = fds_.front();
            fds_.pop_front();
            if (fd >= 0) {
                close(fd);
            }
            count--;
        }
    }

    bool PollAndRecv(int fd, int wake_fd) {
        for (;;) {
            struct pollfd pfds[2] = {
                    {.fd = fd, .events = POLLIN, .revents = 0},
                    {.fd = wake_fd, .events = POLLIN, .revents = 0},
            };
            int pr = poll(pfds, 2, -1);
            if (pr < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (pfds[1].revents & POLLIN) {
                return false;
            }
            if (!(pfds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
                continue;
            }

            uint8_t tmp[4096];
            alignas(cmsghdr) char cmsg_buf[CMSG_SPACE(sizeof(int) * kMaxAncillaryFds)] = {};
            struct iovec iov = {
                    .iov_base = tmp,
                    .iov_len = sizeof(tmp),
            };
            struct msghdr msg {};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cmsg_buf;
            msg.msg_controllen = sizeof(cmsg_buf);

            ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr;
                     cm = CMSG_NXTHDR(&msg, cm)) {
                    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                        size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                        const int* rfds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                        for (size_t i = 0; i < cnt; ++i) {
                            if (rfds[i] >= 0) close(rfds[i]);
                        }
                    }
                }
                return false;
            }

            buf_.insert(buf_.end(), tmp, tmp + n);
            for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr;
                 cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                    size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                    const int* rfds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                    for (size_t i = 0; i < cnt; ++i) {
                        if (rfds[i] >= 0) {
                            fds_.push_back(rfds[i]);
                        }
                    }
                }
            }
            return true;
        }
    }

private:
    std::vector<uint8_t> buf_;
    size_t head_ = 0;
    std::deque<int> fds_;
};

bool SendAllMsg(int fd, const void* hdr, size_t hdr_len, const void* payload,
                size_t payload_len, const int* fds, size_t fd_count) {
    if (fd < 0) {
        return false;
    }
    struct iovec iov[2];
    size_t iov_cnt = 0;
    if (hdr && hdr_len > 0) {
        iov[iov_cnt].iov_base = const_cast<void*>(hdr);
        iov[iov_cnt].iov_len = hdr_len;
        iov_cnt++;
    }
    if (payload && payload_len > 0) {
        iov[iov_cnt].iov_base = const_cast<void*>(payload);
        iov[iov_cnt].iov_len = payload_len;
        iov_cnt++;
    }
    if (iov_cnt == 0) {
        return true;
    }

    char cmsg_buf[CMSG_SPACE(sizeof(int) * kMaxAncillaryFds)] = {};
    struct msghdr msg {};
    msg.msg_iov = iov;
    msg.msg_iovlen = iov_cnt;
    if (fds && fd_count > 0) {
        if (fd_count > kMaxAncillaryFds) {
            return false;
        }
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_count);
        struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fd_count);
        memcpy(CMSG_DATA(cmsg), fds, sizeof(int) * fd_count);
    }

    // Send first chunk (including any SCM_RIGHTS fds), then finish remaining bytes.
    ssize_t sent = -1;
    do {
        sent = sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    if (sent <= 0) {
        return false;
    }

    size_t remaining_skip = static_cast<size_t>(sent);
    for (size_t i = 0; i < iov_cnt; ++i) {
        const uint8_t* ptr = static_cast<const uint8_t*>(iov[i].iov_base);
        size_t len = iov[i].iov_len;
        if (remaining_skip >= len) {
            remaining_skip -= len;
            continue;
        }
        ptr += remaining_skip;
        len -= remaining_skip;
        remaining_skip = 0;
        while (len > 0) {
            ssize_t n = send(fd, ptr, len, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (n == 0) {
                return false;
            }
            ptr += n;
            len -= static_cast<size_t>(n);
        }
    }
    return true;
}

bool RecvExactWithFds(int fd, int wake_fd, void* buf, size_t len, std::vector<int>& out_fds) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < len) {
        struct pollfd pfds[2] = {
                {.fd = fd, .events = POLLIN, .revents = 0},
                {.fd = wake_fd, .events = POLLIN, .revents = 0},
        };
        int pr = poll(pfds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (pfds[1].revents & POLLIN) {
            return false;
        }
        if (!(pfds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
            continue;
        }

        char cmsg_buf[CMSG_SPACE(sizeof(int) * kMaxAncillaryFds)] = {};
        struct iovec iov = {
                .iov_base = dst + got,
                .iov_len = len - got,
        };
        struct msghdr msg {};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf;
        msg.msg_controllen = sizeof(cmsg_buf);

        ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr;
                 cm = CMSG_NXTHDR(&msg, cm)) {
                if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                    size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                    const int* rfds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                    for (size_t i = 0; i < cnt; ++i) {
                        if (rfds[i] >= 0) close(rfds[i]);
                    }
                }
            }
            return false;
        }
        for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr;
             cm = CMSG_NXTHDR(&msg, cm)) {
            if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
                size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
                const int* rfds = reinterpret_cast<const int*>(CMSG_DATA(cm));
                for (size_t i = 0; i < cnt; ++i) {
                    if (rfds[i] >= 0) {
                        out_fds.push_back(rfds[i]);
                    }
                }
            }
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool WaitWithWake(int wake_fd, int timeout_ms) {
    struct pollfd pfd = {.fd = wake_fd, .events = POLLIN, .revents = 0};
    int r = poll(&pfd, 1, timeout_ms);
    if (r > 0 && (pfd.revents & POLLIN)) {
        return false;
    }
    return true;
}

class JniEnvScope {
public:
    explicit JniEnvScope(JavaVM* vm) : vm_(vm) {
        if (!vm_) return;
        jint st = vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6);
        if (st == JNI_EDETACHED) {
            char cur_name[16] = {};
            JavaVMAttachArgs args{JNI_VERSION_1_6, nullptr, nullptr};
            if (pthread_getname_np(pthread_self(), cur_name, sizeof(cur_name)) == 0 &&
                cur_name[0] != '\0') {
                args.name = cur_name;
            }
            if (vm_->AttachCurrentThread(&env_, &args) == JNI_OK) {
                attached_ = true;
            } else {
                env_ = nullptr;
            }
        }
    }
    ~JniEnvScope() {
        if (attached_ && vm_) {
            vm_->DetachCurrentThread();
        }
    }
    JNIEnv* env() const { return env_; }

private:
    JavaVM* vm_ = nullptr;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

struct DisplayConfig {
    uint32_t width = kDefaultWidth;
    uint32_t height = kDefaultHeight;
    uint32_t refresh_mhz = kDefaultRefreshMhz;
    uint32_t scale_x1000 = kDefaultScaleX1000;
    bool allow_fps_vote = true;

    bool SwapchainMatches(const DisplayConfig& o) const {
        return width == o.width && height == o.height && refresh_mhz == o.refresh_mhz &&
               scale_x1000 == o.scale_x1000;
    }
};

DisplayConfig NormalizeDisplayConfig(int32_t width, int32_t height, int32_t refresh_mhz,
                                     int32_t scale_x1000, bool allow_fps_vote) {
    DisplayConfig cfg{};
    uint32_t w = width > 0 ? static_cast<uint32_t>(width) : kDefaultWidth;
    uint32_t h = height > 0 ? static_cast<uint32_t>(height) : kDefaultHeight;
    w = std::clamp(w, kMinSurfaceWidth, kMaxSurfaceWidth);
    h = std::clamp(h, kMinSurfaceHeight, kMaxSurfaceHeight);
    w &= ~1u;
    h &= ~1u;
    if (w < kMinSurfaceWidth) w = kMinSurfaceWidth;
    if (h < kMinSurfaceHeight) h = kMinSurfaceHeight;
    cfg.width = w;
    cfg.height = h;
    cfg.refresh_mhz = (refresh_mhz >= 24000 && refresh_mhz <= 240000)
                              ? static_cast<uint32_t>(refresh_mhz)
                              : kDefaultRefreshMhz;
    cfg.scale_x1000 = (scale_x1000 >= 500 && scale_x1000 <= 4000)
                              ? static_cast<uint32_t>(scale_x1000)
                              : kDefaultScaleX1000;
    cfg.allow_fps_vote = allow_fps_vote;
    return cfg;
}

struct SwapchainSlot {
    AHardwareBuffer* ahb = nullptr;
    int dmabuf_fd = -1;
    uint32_t stride_bytes = 0;
    uint32_t offset_bytes = 0;
    uint64_t drm_modifier = 0;
};

struct Swapchain {
    uint32_t width = kDefaultWidth;
    uint32_t height = kDefaultHeight;
    uint32_t refresh_mhz = kDefaultRefreshMhz;
    uint32_t scale_x1000 = kDefaultScaleX1000;
    uint32_t drm_format = kDrmFormatXbgr8888;
    SwapchainSlot slots[kSlotCount];

    ~Swapchain() {
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            if (slots[i].ahb) {
                AHardwareBuffer_release(slots[i].ahb);
                slots[i].ahb = nullptr;
            }
            slots[i].dmabuf_fd = -1;
        }
    }
};

struct CursorSwapchain {
    uint32_t width = kCursorBufferSize;
    uint32_t height = kCursorBufferSize;
    uint32_t drm_format = kDrmFormatAbgr8888;
    SwapchainSlot slots[kCursorSlotCount];

    ~CursorSwapchain() {
        for (uint32_t i = 0; i < kCursorSlotCount; ++i) {
            if (slots[i].ahb) {
                AHardwareBuffer_release(slots[i].ahb);
                slots[i].ahb = nullptr;
            }
            slots[i].dmabuf_fd = -1;
        }
    }
};

struct SurfaceControlHolder {
    struct PlaneState {
        ASurfaceControl* sc = nullptr;
        bool props_applied = false;
        bool active = false;
        bool opaque = false;
        uint32_t latched_buf_id = 0;
        int32_t src_x = 0;
        int32_t src_y = 0;
        int32_t src_w = -1;
        int32_t src_h = -1;
        int32_t dst_x = 0;
        int32_t dst_y = 0;
        int32_t dst_w = -1;
        int32_t dst_h = -1;
        float alpha = -1.0f;
    };

    ANativeWindow* anw = nullptr;
    ASurfaceControl* sc = nullptr;       // Pure parent container (never owns a buffer directly)
    ASurfaceControl* main_sc = nullptr;  // Child Z=0 layer for GL swapchain / 1-plane direct
    ASurfaceControl* cursor_sc = nullptr;
    bool cursor_props_applied = false;
    bool cursor_visible = false;
    PlaneState planes[kMaxDirectPlanes];
    int32_t dst_w = static_cast<int32_t>(kDefaultWidth);
    int32_t dst_h = static_cast<int32_t>(kDefaultHeight);
    bool has_presented_buffer = false;
    bool main_props_applied = false;
    std::shared_ptr<Swapchain> active_swapchain;
    float voted_fps = 0.0f;
    bool static_props_applied = false;
    int32_t applied_src_w = -1;
    int32_t applied_src_h = -1;
    int32_t applied_dst_w = -1;
    int32_t applied_dst_h = -1;

    ~SurfaceControlHolder() {
        if (cursor_sc) {
            ASurfaceControl_release(cursor_sc);
            cursor_sc = nullptr;
        }
        for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
            if (planes[p].sc) {
                ASurfaceControl_release(planes[p].sc);
                planes[p].sc = nullptr;
            }
        }
        if (main_sc) {
            ASurfaceControl_release(main_sc);
            main_sc = nullptr;
        }
        if (sc) {
            ASurfaceControl_release(sc);
            sc = nullptr;
        }
        if (anw) {
            ANativeWindow_release(anw);
            anw = nullptr;
        }
    }
};

struct DirectBufHolder {
    AHardwareBuffer* ahb = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    bool staging_upload = false;
    int src_dmabuf_fd = -1;
    void* src_map = nullptr;
    size_t src_map_size = 0;
    uint32_t src_stride_bytes = 0;
    uint32_t dst_stride_bytes = 0;

    ~DirectBufHolder() {
        if (src_map && src_map != MAP_FAILED && src_map_size > 0) {
            munmap(src_map, src_map_size);
            src_map = nullptr;
        }
        if (src_dmabuf_fd >= 0) {
            close(src_dmabuf_fd);
            src_dmabuf_fd = -1;
        }
        if (ahb) {
            AHardwareBuffer_release(ahb);
            ahb = nullptr;
        }
    }
};

struct DirectTemplateKey {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t ahb_format = 0;
    bool ubwc = false;
    bool cpu_linear = false;

    bool operator==(const DirectTemplateKey& o) const {
        return width == o.width && height == o.height && ahb_format == o.ahb_format &&
               ubwc == o.ubwc && cpu_linear == o.cpu_linear;
    }
};

struct DirectTemplateKeyHash {
    size_t operator()(const DirectTemplateKey& k) const {
        uint64_t h = (static_cast<uint64_t>(k.width) << 32) ^
                     (static_cast<uint64_t>(k.height) << 16) ^
                     (static_cast<uint64_t>(k.ahb_format) << 2) ^
                     (k.ubwc ? 2ULL : 0ULL) ^ (k.cpu_linear ? 1ULL : 0ULL);
        return std::hash<uint64_t>{}(h);
    }
};

class HwcClient;
struct BufferReleasePool;

enum class BufferReleaseKind : uint8_t {
    SwapchainSlot = 0,
    DirectBuf = 1,
    CursorSlot = 2,
};

struct BufferReleaseCtx {
    std::weak_ptr<HwcClient> client;
    std::shared_ptr<Swapchain> swapchain;
    std::shared_ptr<DirectBufHolder> direct_buf;
    std::shared_ptr<CursorSwapchain> cursor_swapchain;
    std::shared_ptr<BufferReleasePool> pool;
    uint64_t session_id = 0;
    uint32_t slot_index = 0;
    BufferReleaseKind kind = BufferReleaseKind::SwapchainSlot;
    int pool_index = -1;
};

struct BufferReleasePool {
    struct Entry {
        std::atomic<bool> in_use{false};
        BufferReleaseCtx ctx;
    };
    std::array<Entry, kBufferReleasePoolSize> entries;

    static BufferReleaseCtx* Acquire(const std::shared_ptr<BufferReleasePool>& pool,
                                     std::weak_ptr<HwcClient> client,
                                     const std::shared_ptr<Swapchain>& sc,
                                     const std::shared_ptr<DirectBufHolder>& direct_buf,
                                     const std::shared_ptr<CursorSwapchain>& cursor_sc,
                                     uint64_t session_id, uint32_t slot_index,
                                     BufferReleaseKind kind) {
        if (pool) {
            for (size_t i = 0; i < pool->entries.size(); ++i) {
                bool expected = false;
                if (pool->entries[i].in_use.compare_exchange_strong(
                            expected, true, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                    BufferReleaseCtx& c = pool->entries[i].ctx;
                    c.client = std::move(client);
                    c.swapchain = sc;
                    c.direct_buf = direct_buf;
                    c.cursor_swapchain = cursor_sc;
                    c.pool = pool;
                    c.session_id = session_id;
                    c.slot_index = slot_index;
                    c.kind = kind;
                    c.pool_index = static_cast<int>(i);
                    return &c;
                }
            }
        }
        auto* heap_ctx = new BufferReleaseCtx();
        heap_ctx->client = std::move(client);
        heap_ctx->swapchain = sc;
        heap_ctx->direct_buf = direct_buf;
        heap_ctx->cursor_swapchain = cursor_sc;
        heap_ctx->pool = nullptr;
        heap_ctx->session_id = session_id;
        heap_ctx->slot_index = slot_index;
        heap_ctx->kind = kind;
        heap_ctx->pool_index = -1;
        return heap_ctx;
    }

    static void Release(BufferReleaseCtx* ctx) {
        if (!ctx) {
            return;
        }
        if (ctx->pool_index >= 0 && ctx->pool) {
            const int idx = ctx->pool_index;
            std::shared_ptr<BufferReleasePool> keep_pool = std::move(ctx->pool);
            ctx->client.reset();
            ctx->swapchain.reset();
            ctx->direct_buf.reset();
            ctx->cursor_swapchain.reset();
            ctx->session_id = 0;
            ctx->slot_index = 0;
            ctx->kind = BufferReleaseKind::SwapchainSlot;
            ctx->pool_index = -1;
            keep_pool->entries[static_cast<size_t>(idx)].in_use.store(false,
                                                                      std::memory_order_release);
        } else {
            delete ctx;
        }
    }
};

struct OnCommitCtx {
    std::weak_ptr<HwcClient> client;
    uint64_t config_gen = 0;
};

class HwcClient : public std::enable_shared_from_this<HwcClient> {
public:
    HwcClient(JavaVM* jvm, jobject callback_global_ref, jmethodID on_clip_mid,
              jmethodID on_hotkey_mid, jmethodID on_display_connected_mid,
              jmethodID on_input_grab_changed_mid, std::string display_sock_path,
              std::string input_sock_path, const DisplayConfig& initial_cfg)
        : jvm_(jvm),
          callback_ref_(callback_global_ref),
          on_clip_mid_(on_clip_mid),
          on_hotkey_mid_(on_hotkey_mid),
          on_display_connected_mid_(on_display_connected_mid),
          on_input_grab_changed_mid_(on_input_grab_changed_mid),
          display_sock_path_(std::move(display_sock_path)),
          input_sock_path_(std::move(input_sock_path)),
          desired_cfg_(initial_cfg),
          allow_fps_vote_(initial_cfg.allow_fps_vote),
          target_refresh_mhz_(initial_cfg.refresh_mhz),
          release_pool_(std::make_shared<BufferReleasePool>()) {}

    ~HwcClient() {
        Stop();
        CloseAdpfSession();
        ClearDirectBuffers();
        active_cursor_swapchain_.reset();
        active_swapchain_.reset();
        {
            std::lock_guard<std::mutex> lk(perf_sock_mutex_);
            CloseFdSafe(&perf_sock_fd_);
        }
        if (!wake_sock_path_.empty()) {
            unlink(wake_sock_path_.c_str());
        }
        CloseFdSafe(&wake_sock_fd_);
        CloseFdSafe(&ext_vsync_timerfd_);
        CloseFdSafe(&vsync_eventfd_);
        if (vsync_shm_ != nullptr && vsync_shm_ != MAP_FAILED) {
            munmap(vsync_shm_, kVsyncShmSize);
            vsync_shm_ = nullptr;
        }
        CloseFdSafe(&vsync_shm_fd_);
        CloseFdSafe(&quit_eventfd_);
        if (callback_ref_ && jvm_) {
            JniEnvScope scope(jvm_);
            if (scope.env()) {
                scope.env()->DeleteGlobalRef(callback_ref_);
            }
            callback_ref_ = nullptr;
        }
    }

    bool InitResources() {
        quit_eventfd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (quit_eventfd_ < 0) {
            ALOGE("eventfd(quit) failed: %s", strerror(errno));
            return false;
        }

        vsync_shm_fd_ = ASharedMemory_create("sheng_vsync", kVsyncShmSize);
        if (vsync_shm_fd_ < 0) {
            ALOGE("ASharedMemory_create(sheng_vsync) failed");
            return false;
        }
        void* mapped = mmap(nullptr, kVsyncShmSize, PROT_READ | PROT_WRITE, MAP_SHARED,
                            vsync_shm_fd_, 0);
        if (mapped == MAP_FAILED) {
            ALOGE("mmap(sheng_vsync) failed: %s", strerror(errno));
            return false;
        }
        memset(mapped, 0, kVsyncShmSize);
        vsync_shm_ = new (mapped) ShwcVsyncShm();
        const uint32_t init_mhz = target_refresh_mhz_.load(std::memory_order_acquire);
        const uint64_t init_period =
                init_mhz > 0 ? (1000000000000ULL / init_mhz) : kDefaultPeriodNs;
        const uint64_t init_now = MonotonicNowNs();
        last_activity_ns_.store(init_now, std::memory_order_release);
        last_input_ns_.store(init_now, std::memory_order_release);
        hw_vsync_period_ns_.store(init_period, std::memory_order_release);
        vsync_shm_->frame_time_ns.store(init_now, std::memory_order_relaxed);
        vsync_shm_->period_ns.store(init_period, std::memory_order_relaxed);
        vsync_shm_->seq.store(0, std::memory_order_relaxed);
        vsync_shm_->display_visible.store(0, std::memory_order_release);

        vsync_eventfd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (vsync_eventfd_ < 0) {
            ALOGE("eventfd(vsync) failed: %s", strerror(errno));
            return false;
        }

        ext_vsync_timerfd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (ext_vsync_timerfd_ < 0) {
            ALOGW("timerfd_create(ext_vsync) failed: %s", strerror(errno));
        }

        SetupWakeSocket();
        sysctrl_app_sock_path_ = DeriveSiblingSockPath(display_sock_path_, "sysctrl_app.sock");
        return true;
    }

    static std::string DeriveSiblingSockPath(const std::string& display_sock_path,
                                             const char* filename) {
        const size_t slash = display_sock_path.find_last_of('/');
        if (slash == std::string::npos) {
            return filename;
        }
        return display_sock_path.substr(0, slash + 1) + filename;
    }

    void SetupWakeSocket() {
        wake_sock_path_ = DeriveSiblingSockPath(display_sock_path_, "wake.sock");
        if (wake_sock_path_.empty() || wake_sock_path_.size() >= sizeof(sockaddr_un::sun_path)) {
            ALOGW("Invalid wake.sock path: %s", wake_sock_path_.c_str());
            return;
        }
        int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            ALOGW("socket(wake.sock) failed: %s", strerror(errno));
            return;
        }
        unlink(wake_sock_path_.c_str());
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        memcpy(addr.sun_path, wake_sock_path_.data(), wake_sock_path_.size());
        socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                               wake_sock_path_.size() + 1);
        if (bind(fd, reinterpret_cast<const sockaddr*>(&addr), len) != 0) {
            ALOGW("bind(%s) failed: %s", wake_sock_path_.c_str(), strerror(errno));
            close(fd);
            return;
        }
        if (chmod(wake_sock_path_.c_str(), 0666) != 0) {
            ALOGW("chmod(%s, 0666) deferred: %s", wake_sock_path_.c_str(), strerror(errno));
        }
        wake_sock_fd_ = fd;
        ALOGI("Listening for wake datagrams at %s", wake_sock_path_.c_str());
    }

    void Start() {
        if (running_.exchange(true)) {
            return;
        }
        uint64_t val = 0;
        while (read(quit_eventfd_, &val, sizeof(val)) > 0) {
        }
        const uint64_t start_now = MonotonicNowNs();
        last_activity_ns_.store(start_now, std::memory_order_release);
        last_input_ns_.store(start_now, std::memory_order_release);
        ResetAdaptiveState();
        choreo_thread_ = std::thread([self = shared_from_this()]() { self->ChoreographerLoop(); });
        display_thread_ = std::thread([self = shared_from_this()]() { self->DisplayLoop(); });
        input_thread_ = std::thread([self = shared_from_this()]() { self->InputMuxLoop(); });
    }

    void Stop() {
        if (!running_.exchange(false)) {
            return;
        }
        uint64_t one = 1;
        if (quit_eventfd_ >= 0) {
            ssize_t ignored = write(quit_eventfd_, &one, sizeof(one));
            (void)ignored;
        }
        {
            std::lock_guard<std::mutex> lk(display_fd_mutex_);
            int dfd = display_fd_.load(std::memory_order_acquire);
            if (dfd >= 0) {
                shutdown(dfd, SHUT_RDWR);
            }
        }
        {
            std::lock_guard<std::mutex> lk(input_fd_mutex_);
            if (input_fd_ >= 0) {
                shutdown(input_fd_, SHUT_RDWR);
            }
        }
        WakeLooper();
        if (choreo_thread_.joinable()) {
            choreo_thread_.join();
        }
        if (display_thread_.joinable()) {
            display_thread_.join();
        }
        if (input_thread_.joinable()) {
            input_thread_.join();
        }
        CloseAdpfSession();
        ClearNightLightIfActive();
        choreo_tid_.store(0, std::memory_order_release);
        display_tid_.store(0, std::memory_order_release);
        input_tid_.store(0, std::memory_order_release);
        input_connected_.store(false, std::memory_order_release);
        SyncInputGrabNotification();
    }

    void ConfigureDisplay(int32_t width, int32_t height, int32_t refresh_mhz,
                          int32_t scale_x1000, bool allow_fps_vote) {
        DisplayConfig next = NormalizeDisplayConfig(width, height, refresh_mhz, scale_x1000,
                                                    allow_fps_vote);
        bool swapchain_changed = false;
        bool vote_policy_changed = false;
        {
            std::lock_guard<std::mutex> lk(config_mutex_);
            swapchain_changed = !desired_cfg_.SwapchainMatches(next);
            vote_policy_changed = (desired_cfg_.allow_fps_vote != next.allow_fps_vote) ||
                                  (desired_cfg_.refresh_mhz != next.refresh_mhz);
            desired_cfg_ = next;
            if (swapchain_changed) {
                config_gen_.fetch_add(1, std::memory_order_acq_rel);
            }
        }
        allow_fps_vote_.store(next.allow_fps_vote, std::memory_order_release);
        target_refresh_mhz_.store(next.refresh_mhz, std::memory_order_release);
        ResetAdaptiveState();
        last_input_ns_.store(MonotonicNowNs(), std::memory_order_release);
        ext_vsync_resched_.store(false, std::memory_order_release);
        ext_latch_time_ns_.store(0, std::memory_order_release);
        ext_pll_frame_counter_.store(0, std::memory_order_release);

        if (next.refresh_mhz > 0) {
            const uint64_t period_ns = 1000000000000ULL / next.refresh_mhz;
            hw_vsync_period_ns_.store(period_ns, std::memory_order_release);
            if (vsync_shm_) {
                vsync_shm_->period_ns.store(period_ns, std::memory_order_release);
            }
            UpdateAdpfTarget(static_cast<int64_t>(period_ns));
        }

        if (vote_policy_changed) {
            std::shared_ptr<SurfaceControlHolder> holder;
            float target_vote = 0.0f;
            bool need_apply = false;
            {
                std::lock_guard<std::mutex> lk(surface_mutex_);
                if (sc_holder_ && sc_holder_->sc) {
                    const float desired = visible_.load(std::memory_order_acquire)
                                                  ? GetActiveVoteFps()
                                                  : 0.0f;
                    if (sc_holder_->voted_fps != desired) {
                        sc_holder_->voted_fps = desired;
                        holder = sc_holder_;
                        target_vote = desired;
                        need_apply = true;
                    }
                    fps_vote_dropped_.store(desired <= 0.0f, std::memory_order_release);
                }
            }
            if (need_apply && holder) {
                ApplySurfaceFrameRateVote(holder, target_vote);
            }
            WakeLooper();
        }

        if (swapchain_changed) {
            ALOGI("Display config updated: %ux%u @ %umHz scale=%u/1000 fps_vote=%d",
                  next.width, next.height, next.refresh_mhz, next.scale_x1000,
                  next.allow_fps_vote ? 1 : 0);
            immediate_reconnect_.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lk(display_fd_mutex_);
            int dfd = display_fd_.load(std::memory_order_acquire);
            if (dfd >= 0) {
                shutdown(dfd, SHUT_RDWR);
            }
        }
    }

    void SetSurface(JNIEnv* env, jobject surface_obj, int32_t width, int32_t height) {
        std::shared_ptr<SurfaceControlHolder> old_holder;
        std::shared_ptr<SurfaceControlHolder> new_holder;

        DisplayConfig fallback_cfg{};
        {
            std::lock_guard<std::mutex> lk(config_mutex_);
            fallback_cfg = desired_cfg_;
        }

        if (surface_obj != nullptr) {
            ANativeWindow* anw = ANativeWindow_fromSurface(env, surface_obj);
            if (!anw) {
                ALOGE("ANativeWindow_fromSurface returned null");
                return;
            }
            ASurfaceControl* sc =
                    ASurfaceControl_createFromWindow(anw, "ShengLinuxWaylandHwc");
            if (!sc) {
                ALOGE("ASurfaceControl_createFromWindow failed");
                ANativeWindow_release(anw);
                return;
            }
            new_holder = std::make_shared<SurfaceControlHolder>();
            new_holder->anw = anw;
            new_holder->sc = sc;
            new_holder->dst_w = width > 0 ? width : ANativeWindow_getWidth(anw);
            new_holder->dst_h = height > 0 ? height : ANativeWindow_getHeight(anw);
            if (new_holder->dst_w <= 0) {
                new_holder->dst_w = static_cast<int32_t>(fallback_cfg.width);
            }
            if (new_holder->dst_h <= 0) {
                new_holder->dst_h = static_cast<int32_t>(fallback_cfg.height);
            }
        }

        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            old_holder = std::move(sc_holder_);
            if (old_holder) {
                old_holder->has_presented_buffer = false;
                old_holder->active_swapchain.reset();
            }
            sc_holder_ = new_holder;
        }

        if (old_holder && old_holder->sc) {
            ASurfaceTransaction* tx = ASurfaceTransaction_create();
            ASurfaceTransaction_setVisibility(tx, old_holder->sc,
                                              ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_reparent(tx, old_holder->sc, nullptr);
            ASurfaceTransaction_apply(tx);
            ASurfaceTransaction_delete(tx);
            // Any buffer held by old_holder->sc is released via OnBufferRelease when SF
            // destroys the unparented Layer.
        }

        float apply_vote_fps = 0.0f;
        bool apply_vote = false;
        if (new_holder && new_holder->sc && visible_.load(std::memory_order_acquire)) {
            const float desired_vote = GetActiveVoteFps();
            if (desired_vote > 0.0f) {
                std::lock_guard<std::mutex> lk(surface_mutex_);
                if (sc_holder_ == new_holder && new_holder->voted_fps != desired_vote) {
                    new_holder->voted_fps = desired_vote;
                    apply_vote_fps = desired_vote;
                    apply_vote = true;
                }
                fps_vote_dropped_.store(false, std::memory_order_release);
            }
        }
        UpdateAdpfSurface(new_holder);
        UpdateVsyncVisibilityLocked();
        if (apply_vote) {
            ApplySurfaceFrameRateVote(new_holder, apply_vote_fps);
        }
        if (new_holder) {
            WakeVsync();
        }
    }

    void UpdateSurfaceSize(int32_t width, int32_t height) {
        if (width <= 0 || height <= 0) {
            return;
        }
        std::shared_ptr<SurfaceControlHolder> holder;
        std::shared_ptr<Swapchain> sc;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (!sc_holder_ || !sc_holder_->sc) {
                return;
            }
            sc_holder_->dst_w = width;
            sc_holder_->dst_h = height;
            sc_holder_->applied_dst_w = -1;
            sc_holder_->applied_dst_h = -1;
            for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
                sc_holder_->planes[p].dst_w = -1;
                sc_holder_->planes[p].dst_h = -1;
            }
            if (!sc_holder_->main_sc || !sc_holder_->active_swapchain) {
                WakeVsync();
                return;
            }
            holder = sc_holder_;
            sc = sc_holder_->active_swapchain;
            ASurfaceTransaction* tx = ASurfaceTransaction_create();
            ARect src{0, 0, static_cast<int32_t>(sc->width), static_cast<int32_t>(sc->height)};
            ARect dst{0, 0, width, height};
            ASurfaceTransaction_setGeometry(tx, holder->main_sc, src, dst,
                                            ANATIVEWINDOW_TRANSFORM_IDENTITY);
            ASurfaceTransaction_apply(tx);
            ASurfaceTransaction_delete(tx);
        }
        WakeVsync();
    }

    static int8_t GetVoteCompat(float frame_rate) {
        return (frame_rate > 0.0f && frame_rate <= kAdaptiveLowFps + 1.0f)
                       ? ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE
                       : ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT;
    }

    void ApplySurfaceFrameRateVote(const std::shared_ptr<SurfaceControlHolder>& holder,
                                   float frame_rate) {
        if (!holder || !holder->sc) {
            return;
        }
        ASurfaceTransaction* tx = ASurfaceTransaction_create();
        ASurfaceTransaction_setFrameRate(tx, holder->sc, frame_rate, GetVoteCompat(frame_rate));
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);
    }

    void SetVisible(bool visible) {
        visible_.store(visible, std::memory_order_release);
        if (visible) {
            ResetAdaptiveState();
            last_input_ns_.store(MonotonicNowNs(), std::memory_order_release);
        }
        std::shared_ptr<SurfaceControlHolder> holder;
        float target_fps = 0.0f;
        bool need_vote = false;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (sc_holder_ && sc_holder_->sc) {
                const float desired = visible ? GetActiveVoteFps() : 0.0f;
                if (sc_holder_->voted_fps != desired) {
                    sc_holder_->voted_fps = desired;
                    holder = sc_holder_;
                    target_fps = desired;
                    need_vote = true;
                }
                fps_vote_dropped_.store(desired <= 0.0f, std::memory_order_release);
            }
        }
        UpdateVsyncVisibilityLocked();
        if (need_vote && holder) {
            ApplySurfaceFrameRateVote(holder, target_fps);
        }
        SetAdpfIdle(!visible, visible /* workload_reset */);
        if (visible) {
            WakeVsync();
        } else {
            WakeLooper();
        }
    }

    void EnsureFrameRateVote() {
        if (!visible_.load(std::memory_order_acquire) ||
            !display_connected_.load(std::memory_order_acquire)) {
            return;
        }
        const float desired = GetActiveVoteFps();
        if (desired <= 0.0f) {
            fps_vote_dropped_.store(false, std::memory_order_release);
            return;
        }
        std::shared_ptr<SurfaceControlHolder> holder;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (sc_holder_ && sc_holder_->sc && sc_holder_->voted_fps != desired) {
                sc_holder_->voted_fps = desired;
                holder = sc_holder_;
            }
            fps_vote_dropped_.store(false, std::memory_order_release);
        }
        if (holder) {
            ApplySurfaceFrameRateVote(holder, desired);
        }
    }

    bool IsVsyncArmed() const {
        return choreo_armed_.load(std::memory_order_acquire) ||
               ext_timer_armed_.load(std::memory_order_acquire);
    }

    void WakeLooper() {
        std::lock_guard<std::mutex> lk(looper_mutex_);
        if (looper_) {
            ALooper_wake(looper_);
        }
    }

    bool SendSysctrlJsonLineLocked(const char* msg, size_t len, bool allow_retry) {
        if (sysctrl_app_sock_path_.empty() ||
            sysctrl_app_sock_path_.size() >= sizeof(sockaddr_un::sun_path)) {
            return false;
        }
        for (int attempt = 0; attempt < (allow_retry ? 2 : 1); ++attempt) {
            if (perf_sock_fd_ < 0) {
                int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                if (fd < 0) {
                    return false;
                }
                sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                memcpy(addr.sun_path, sysctrl_app_sock_path_.data(), sysctrl_app_sock_path_.size());
                socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                                            sysctrl_app_sock_path_.size() + 1);
                if (connect(fd, reinterpret_cast<const sockaddr*>(&addr), addr_len) != 0 &&
                    errno != EINPROGRESS) {
                    close(fd);
                    return false;
                }
                perf_sock_fd_ = fd;
            }
            ssize_t n = send(perf_sock_fd_, msg, len, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n == static_cast<ssize_t>(len)) {
                return true;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS)) {
                return false;
            }
            CloseFdSafe(&perf_sock_fd_);
        }
        return false;
    }

    void SendSysctrlNightLight(bool active, uint32_t temperature, float r, float g, float b) {
        if (sysctrl_app_sock_path_.empty()) {
            return;
        }
        const uint32_t clamped_temp = std::clamp<uint32_t>(temperature, 1000u, 6500u);
        const float cr = std::clamp(r, 0.0f, 1.0f);
        const float cg = std::clamp(g, 0.0f, 1.0f);
        const float cb = std::clamp(b, 0.0f, 1.0f);
        char msg[256];
        int len = snprintf(msg, sizeof(msg),
                           "{\"id\":0,\"method\":\"set_night_light_cct\",\"quiet\":true,"
                           "\"params\":{\"active\":%s,\"temperature\":%u,\"r\":%.4f,\"g\":%.4f,\"b\":%.4f}}\n",
                           active ? "true" : "false", clamped_temp, cr, cg, cb);
        if (len <= 0 || static_cast<size_t>(len) >= sizeof(msg)) {
            return;
        }
        std::lock_guard<std::mutex> lk(perf_sock_mutex_);
        (void)SendSysctrlJsonLineLocked(msg, static_cast<size_t>(len), /*allow_retry=*/true);
    }

    void ClearNightLightIfActive() {
        if (night_light_active_.exchange(false, std::memory_order_acq_rel)) {
            SendSysctrlNightLight(false, 6500u, 1.0f, 1.0f, 1.0f);
        }
    }

    void MaybeNotifySysctrlPerfBurst(uint64_t now) {
        if (!visible_.load(std::memory_order_acquire) || sysctrl_app_sock_path_.empty()) {
            return;
        }
        uint64_t prev = last_perf_burst_ping_ns_.load(std::memory_order_acquire);
        if (prev != 0 && now > prev && (now - prev) < kPerfBurstPingIntervalNs) {
            return;
        }
        if (!last_perf_burst_ping_ns_.compare_exchange_strong(
                    prev, now, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return;
        }
        std::unique_lock<std::mutex> lk(perf_sock_mutex_, std::try_to_lock);
        if (!lk.owns_lock()) {
            return;
        }
        static constexpr char kBurstMsg[] =
                "{\"id\":0,\"method\":\"perf_burst\",\"quiet\":true,\"params\":{\"durationMs\":800}}\n";
        (void)SendSysctrlJsonLineLocked(kBurstMsg, sizeof(kBurstMsg) - 1, /*allow_retry=*/false);
    }

    void MarkInputActivity(bool wake_looper) {
        const uint64_t now = MonotonicNowNs();
        last_input_ns_.store(now, std::memory_order_release);
        last_activity_ns_.store(now, std::memory_order_release);
        const AdaptiveTier prev_tier = static_cast<AdaptiveTier>(
                adaptive_tier_.exchange(static_cast<uint8_t>(AdaptiveTier::Peak),
                                        std::memory_order_acq_rel));
        low_rate_since_ns_.store(0, std::memory_order_release);
        measured_present_fps_x10_.store(0, std::memory_order_release);
        present_reset_gen_.fetch_add(1, std::memory_order_acq_rel);
        const bool was_throttled = (prev_tier != AdaptiveTier::Peak);
        const bool is_internal = allow_fps_vote_.load(std::memory_order_acquire);
        bool need_wake = wake_looper && !IsVsyncArmed();
        if (was_throttled) {
            const uint64_t peak_period = GetPeakPeriodNs();
            if (vsync_shm_) {
                const uint64_t hw_period = hw_vsync_period_ns_.load(std::memory_order_acquire);
                const uint64_t restore_period =
                        (is_internal && hw_period >= 4000000ULL && hw_period < kAdaptiveLowPeriodNs)
                                ? hw_period
                                : peak_period;
                vsync_shm_->period_ns.store(restore_period, std::memory_order_release);
            }
            if (is_internal) {
                EnsureFrameRateVote();
                // Wake looper immediately so if HwcChoreo was on timerfd while Display 0 was at
                // 60/30/144Hz, it disarms timerfd and snaps back to 1:1 hardware AChoreographer.
                ext_vsync_resched_.store(true, std::memory_order_release);
                need_wake = true;
            } else {
                // External DP stays locked at physical 120Hz; snap software timerfd back to 120Hz
                // within 1 frame.
                ext_vsync_resched_.store(true, std::memory_order_release);
                need_wake = true;
            }
        } else if (fps_vote_dropped_.load(std::memory_order_acquire)) {
            EnsureFrameRateVote();
        }
        MaybeNotifySysctrlPerfBurst(now);
        if (need_wake) {
            WakeLooper();
        }
    }

    void OnActivityWake(bool wake_looper) {
        const uint64_t now = MonotonicNowNs();
        last_activity_ns_.store(now, std::memory_order_release);
        UpdateAdaptiveInputState(now);
        if (fps_vote_dropped_.load(std::memory_order_acquire)) {
            EnsureFrameRateVote();
        }
        // Never write synthetic VSync ticks into vsync_eventfd_ here; only wake
        // ChoreographerLoop when VSync pacing had gone idle so real hardware VSync
        // (or PLL external timerfd) resumes cleanly without corrupting KWin phase.
        if (wake_looper && !IsVsyncArmed()) {
            WakeLooper();
        }
    }

    static int OnWakeSocketEvent(int fd, int events, void* data) {
        uint8_t buf[256];
        bool saw_input = false;
        ssize_t n = 0;
        while ((n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == 'I') {
                    saw_input = true;
                }
            }
        }
        auto* self = static_cast<HwcClient*>(data);
        if (self && (events & ALOOPER_EVENT_INPUT) &&
            self->running_.load(std::memory_order_acquire)) {
            if (saw_input) {
                self->MarkInputActivity(false);
            } else {
                self->OnActivityWake(false);
            }
        }
        return 1;
    }

    void WakeVsync() { OnActivityWake(true); }

    void SetShortcutGrabEnabled(bool enabled) {
        grab_enabled_.store(enabled ? 1 : 0, std::memory_order_release);
        SendMuxGrabState();
        SyncInputGrabNotification();
    }

    bool IsInputGrabActive() const {
        return input_connected_.load(std::memory_order_acquire) &&
               grab_enabled_.load(std::memory_order_acquire) != 0;
    }

    bool SendTouchEvent(uint32_t action, int32_t pointer_id, float x_norm, float y_norm,
                        uint64_t /*time_ns*/) {
        // Refresh full input activity on DOWN (0), UP (2), CANCEL (3), or FRAME (4),
        // and keep last_input_ns_ fresh on MOVE (1) so continuous drags stay at 144Hz.
        const uint64_t now = MonotonicNowNs();
        if (action != 1u || IsAdaptiveThrottled()) {
            MarkInputActivity(true);
        } else {
            last_input_ns_.store(now, std::memory_order_release);
        }
        ShwcTouchEvent ev{
                .action = action,
                .pointer_id = pointer_id,
                .x_norm = x_norm,
                .y_norm = y_norm,
                .time_ns = now,
        };
        return SendDisplayPacket(kTypeTouchEvent, &ev, sizeof(ev), nullptr, 0);
    }

    bool SendClipboardSet(const uint8_t* data, size_t len) {
        return SendDisplayPacket(kTypeClipboardSet, data, len, nullptr, 0);
    }

    bool SendImeCommit(const uint8_t* data, size_t len) {
        MarkInputActivity(true);
        return SendDisplayPacket(kTypeImeCommit, data, len, nullptr, 0);
    }

    bool SendUnlockedKeyMouse(uint32_t kind, int32_t code_or_btn, int32_t state,
                              float x_norm, float y_norm, float axis_v, float axis_h) {
        MarkInputActivity(true);
        ShwcUnlockedKeyMouse pkt{
                .kind = kind,
                .code_or_btn = code_or_btn,
                .state = state,
                .x_norm = x_norm,
                .y_norm = y_norm,
                .axis_v = axis_v,
                .axis_h = axis_h,
        };
        return SendDisplayPacket(kTypeUnlockedKeyMouse, &pkt, sizeof(pkt), nullptr, 0);
    }

private:
    AdaptiveTier GetAdaptiveTier() const {
        return static_cast<AdaptiveTier>(adaptive_tier_.load(std::memory_order_acquire));
    }

    bool IsAdaptiveThrottled() const { return GetAdaptiveTier() != AdaptiveTier::Peak; }

    void ResetAdaptiveState() {
        adaptive_tier_.store(static_cast<uint8_t>(AdaptiveTier::Peak), std::memory_order_release);
        low_rate_since_ns_.store(0, std::memory_order_release);
        measured_present_fps_x10_.store(0, std::memory_order_release);
        last_present_ns_.store(0, std::memory_order_release);
        present_reset_gen_.fetch_add(1, std::memory_order_acq_rel);
    }

    void NotePresentSubmission(uint64_t now) {
        const uint64_t reset_gen = present_reset_gen_.load(std::memory_order_acquire);
        const uint64_t prev_present = last_present_ns_.exchange(now, std::memory_order_acq_rel);
        const bool gap_reset = (prev_present == 0) || (now > prev_present && (now - prev_present) >= 500000000ULL);
        if (reset_gen != display_present_reset_gen_ || display_present_window_start_ns_ == 0 ||
            gap_reset) {
            display_present_reset_gen_ = reset_gen;
            display_present_window_start_ns_ = now;
            display_present_window_frames_ = 1;
            low_rate_since_ns_.store(0, std::memory_order_release);
            return;
        }
        display_present_window_frames_++;
        if (now <= display_present_window_start_ns_) {
            return;
        }
        const uint64_t elapsed_ns = now - display_present_window_start_ns_;
        if (elapsed_ns < kPresentWindowNs) {
            return;
        }
        // Exclude the first boundary frame so interval count matches elapsed time accurately.
        const uint32_t intervals =
                display_present_window_frames_ > 1 ? (display_present_window_frames_ - 1) : 1;
        const double fps =
                (static_cast<double>(intervals) * 1000000000.0) / static_cast<double>(elapsed_ns);
        const uint32_t fps_x10 = static_cast<uint32_t>(std::lround(std::clamp(fps, 0.0, 240.0) * 10.0));
        measured_present_fps_x10_.store(fps_x10, std::memory_order_release);
        display_present_window_start_ns_ = now;
        display_present_window_frames_ = 1;

        if (fps <= static_cast<double>(kLow30EnterMaxFps) && fps >= 0.5) {
            uint64_t expected = 0;
            low_rate_since_ns_.compare_exchange_strong(expected, now, std::memory_order_acq_rel,
                                                       std::memory_order_relaxed);
        } else {
            low_rate_since_ns_.store(0, std::memory_order_release);
        }
    }

    float GetPeakVoteFps() const {
        if (!allow_fps_vote_.load(std::memory_order_acquire)) {
            return 0.0f;
        }
        const uint32_t mhz = target_refresh_mhz_.load(std::memory_order_acquire);
        return mhz > 0 ? (static_cast<float>(mhz) / 1000.0f) : 144.0f;
    }

    float GetActiveVoteFps() const {
        const float peak = GetPeakVoteFps();
        if (peak <= 0.0f) {
            return 0.0f;
        }
        const AdaptiveTier tier = GetAdaptiveTier();
        if (tier == AdaptiveTier::Low30) {
            return kAdaptiveIdleFps;
        }
        if (tier == AdaptiveTier::Low60 && peak > kAdaptiveLowFps + 5.0f) {
            return kAdaptiveLowFps;
        }
        return peak;
    }

    uint64_t GetPeakPeriodNs() const {
        const uint32_t mhz = target_refresh_mhz_.load(std::memory_order_acquire);
        return (mhz >= 24000u && mhz <= 240000u) ? (1000000000000ULL / mhz) : kDefaultPeriodNs;
    }

    uint64_t GetDesiredPacePeriodNs() const {
        const uint32_t mhz = target_refresh_mhz_.load(std::memory_order_acquire);
        const uint64_t peak_period = GetPeakPeriodNs();
        const AdaptiveTier tier = GetAdaptiveTier();
        if (!allow_fps_vote_.load(std::memory_order_acquire)) {
            // Exact integer division on external DP (1:2 = 60Hz, 1:4 = 30Hz on 120Hz) avoids
            // pulldown judder while keeping the physical DP link completely untouched.
            if (tier == AdaptiveTier::Low30) {
                if (mhz >= 115000u && mhz <= 125000u) {
                    return peak_period * 4ULL;
                }
                if (mhz >= 55000u && mhz <= 65000u) {
                    return peak_period * 2ULL;
                }
                return kAdaptiveIdlePeriodNs;
            }
            if (tier == AdaptiveTier::Low60 && mhz > 65000u) {
                if (mhz >= 115000u && mhz <= 125000u) {
                    return peak_period * 2ULL;
                }
                return kAdaptiveLowPeriodNs;
            }
            return peak_period;
        }
        if (tier == AdaptiveTier::Low30) {
            return kAdaptiveIdlePeriodNs;
        }
        if (tier == AdaptiveTier::Low60 && mhz > 65000u) {
            return kAdaptiveLowPeriodNs;
        }
        return peak_period;
    }

    bool ShouldUseDirectChoreographer() const {
        if (!allow_fps_vote_.load(std::memory_order_acquire) || !choreographer_) {
            return false;
        }
        if (ext_vsync_timerfd_ < 0) {
            return true;
        }
        const uint64_t hw_period = hw_vsync_period_ns_.load(std::memory_order_acquire);
        const uint64_t target_period = GetDesiredPacePeriodNs();
        // Never spin AChoreographer at 144Hz/120Hz when target pacing is 60Hz/30Hz (e.g. while
        // SF switches modes or when mcfr=0 in extend mode). Use timerfd until OnRefreshRateChanged
        // confirms Display 0 hardware VSync matches target_period.
        if (hw_period > 0 && hw_period + kChoreoSwPaceMarginNs < target_period) {
            return false;
        }
        return true;
    }

    void UpdateAdaptiveInputState(uint64_t now) {
        const uint32_t peak_mhz = target_refresh_mhz_.load(std::memory_order_acquire);
        const uint64_t last_in = last_input_ns_.load(std::memory_order_acquire);
        const uint64_t input_quiet_ns =
                (last_in == 0 || now <= last_in) ? (last_in == 0 ? kIdleLow30HoldNs : 0ULL)
                                                 : (now - last_in);
        const AdaptiveTier cur_tier = GetAdaptiveTier();
        AdaptiveTier target_tier = cur_tier;

        if (input_quiet_ns < kInputHighHzHoldNs) {
            target_tier = AdaptiveTier::Peak;
        } else {
            const uint32_t fps_x10 = measured_present_fps_x10_.load(std::memory_order_acquire);
            const uint64_t low_since = low_rate_since_ns_.load(std::memory_order_acquire);
            const uint64_t last_pres = last_present_ns_.load(std::memory_order_acquire);
            const bool recent_presents =
                    (last_pres > 0) && (now >= last_pres) && ((now - last_pres) < kFrameRateVoteDropNs);
            const bool sustained_low_rate =
                    recent_presents && (input_quiet_ns >= kIdleLow30HoldNs) && (low_since > 0) &&
                    (now >= low_since) && ((now - low_since) >= kLow30EnterQuietNs);
            const AdaptiveTier base_quiet_tier =
                    (peak_mhz > 65000u) ? AdaptiveTier::Low60 : AdaptiveTier::Peak;

            if (cur_tier == AdaptiveTier::Low30) {
                if (fps_x10 >= static_cast<uint32_t>(kLow30ExitMinFps * 10.0f)) {
                    target_tier = base_quiet_tier;
                } else {
                    target_tier = AdaptiveTier::Low30;
                }
            } else if (sustained_low_rate) {
                target_tier = AdaptiveTier::Low30;
            } else {
                target_tier = base_quiet_tier;
            }
        }

        if (target_tier == cur_tier) {
            return;
        }
        uint8_t expected = static_cast<uint8_t>(cur_tier);
        if (!adaptive_tier_.compare_exchange_strong(expected, static_cast<uint8_t>(target_tier),
                                                    std::memory_order_acq_rel,
                                                    std::memory_order_relaxed)) {
            return;
        }

        const bool is_internal = allow_fps_vote_.load(std::memory_order_acquire);
        const uint64_t paced_period = GetDesiredPacePeriodNs();
        if (vsync_shm_) {
            vsync_shm_->period_ns.store(paced_period, std::memory_order_release);
        }
        const float target_hz =
                (paced_period > 0) ? (1000000000.0f / static_cast<float>(paced_period)) : 60.0f;
        ALOGI("Adaptive refresh -> %.0fHz (tier=%u->%u, submit=%.1ffps, mode=%s, peak=%.0fHz)",
              target_hz, static_cast<unsigned>(cur_tier), static_cast<unsigned>(target_tier),
              static_cast<double>(measured_present_fps_x10_.load(std::memory_order_acquire)) / 10.0,
              is_internal ? "internal-sf" : "external-sw-pace",
              static_cast<double>(peak_mhz) / 1000.0);
        if (is_internal && !fps_vote_dropped_.load(std::memory_order_acquire)) {
            EnsureFrameRateVote();
        }
        if (static_cast<uint8_t>(target_tier) < static_cast<uint8_t>(cur_tier)) {
            // Speeding up (e.g. Low30 -> Low60 on 60fps video start): pull timerfd deadline in.
            ext_vsync_resched_.store(true, std::memory_order_release);
        }
        WakeLooper();
    }

    std::shared_ptr<Swapchain> AllocateSwapchain(const DisplayConfig& cfg) {
        char prop_buf[PROP_VALUE_MAX] = {};
        int prop_len = __system_property_get("persist.sheng.hwc.linear", prop_buf);
        bool force_linear = (prop_len > 0 && strcmp(prop_buf, "1") == 0);

        uint64_t base_usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                              AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                              AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        uint64_t ubwc_usage = base_usage | AHARDWAREBUFFER_USAGE_VENDOR_0;

        uint32_t chosen_format = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM;
        uint64_t chosen_usage = force_linear ? base_usage : ubwc_usage;

        auto sc = std::make_shared<Swapchain>();
        sc->width = cfg.width;
        sc->height = cfg.height;
        sc->refresh_mhz = cfg.refresh_mhz;
        sc->scale_x1000 = cfg.scale_x1000;

        for (uint32_t i = 0; i < kSlotCount; ++i) {
            AHardwareBuffer_Desc desc{};
            desc.width = cfg.width;
            desc.height = cfg.height;
            desc.layers = 1;
            desc.format = chosen_format;
            desc.usage = chosen_usage;

            AHardwareBuffer* ahb = nullptr;
            int rc = AHardwareBuffer_allocate(&desc, &ahb);
            if (rc != 0 && !force_linear && i == 0) {
                ALOGW("AHardwareBuffer_allocate RGBX+UBWC rc=%d, retrying base usage", rc);
                chosen_usage = base_usage;
                desc.usage = chosen_usage;
                rc = AHardwareBuffer_allocate(&desc, &ahb);
            }
            if (rc != 0 && i == 0 && chosen_format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM) {
                ALOGW("AHardwareBuffer_allocate RGBX failed rc=%d, falling back to RGBA", rc);
                chosen_format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
                chosen_usage = force_linear ? base_usage : ubwc_usage;
                desc.format = chosen_format;
                desc.usage = chosen_usage;
                rc = AHardwareBuffer_allocate(&desc, &ahb);
                if (rc != 0 && !force_linear) {
                    chosen_usage = base_usage;
                    desc.usage = chosen_usage;
                    rc = AHardwareBuffer_allocate(&desc, &ahb);
                }
            }
            if (rc != 0 || !ahb) {
                ALOGE("AHardwareBuffer_allocate slot %u (%ux%u) failed rc=%d", i, cfg.width,
                      cfg.height, rc);
                return nullptr;
            }

            AHardwareBuffer_Desc actual{};
            AHardwareBuffer_describe(ahb, &actual);
            const native_handle_t* nh = AHardwareBuffer_getNativeHandle(ahb);
            if (!nh || nh->numFds < 1 || nh->data[0] < 0) {
                ALOGE("AHardwareBuffer slot %u missing valid native dmabuf handle", i);
                AHardwareBuffer_release(ahb);
                return nullptr;
            }

            bool is_ubwc = false;
            uint32_t qti_flags = 0;
            uint32_t qti_aligned_w = 0;
            if (nh->numInts >= 8 && nh->data[nh->numFds + 0] == kQtiPrivateHandleMagic) {
                qti_flags = static_cast<uint32_t>(nh->data[nh->numFds + 1]);
                qti_aligned_w = static_cast<uint32_t>(nh->data[nh->numFds + 2]);
                is_ubwc = !force_linear && ((qti_flags & kQtiPrivFlagsUbwcAligned) != 0);
            } else {
                ALOGW("Slot %u native handle non-QTI magic=0x%x numFds=%d numInts=%d", i,
                      nh->numInts > 0 ? nh->data[nh->numFds] : 0, nh->numFds, nh->numInts);
            }

            off_t dmabuf_size = lseek(nh->data[0], 0, SEEK_END);
            uint32_t stride_bytes = actual.stride * 4u;
            uint64_t drm_modifier = is_ubwc ? kDrmModQcomCompressed : kDrmModLinear;

            sc->slots[i].ahb = ahb;
            sc->slots[i].dmabuf_fd = nh->data[0];
            sc->slots[i].stride_bytes = stride_bytes;
            sc->slots[i].offset_bytes = 0;
            sc->slots[i].drm_modifier = drm_modifier;

            ALOGI("Swapchain slot %u: %ux%u @ %umHz scale=%u fmt=0x%x stride=%u (%uB) qtiW=%u "
                  "flags=0x%x ubwc=%d mod=0x%llx dmabuf_size=%lld",
                  i, actual.width, actual.height, cfg.refresh_mhz, cfg.scale_x1000, actual.format,
                  actual.stride, stride_bytes, qti_aligned_w, qti_flags, is_ubwc ? 1 : 0,
                  static_cast<unsigned long long>(drm_modifier),
                  static_cast<long long>(dmabuf_size));
        }

        sc->drm_format = (chosen_format == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM)
                                 ? kDrmFormatXbgr8888
                                 : kDrmFormatAbgr8888;
        return sc;
    }

    std::shared_ptr<CursorSwapchain> AllocateCursorSwapchain() {
        auto csc = std::make_shared<CursorSwapchain>();
        csc->width = kCursorBufferSize;
        csc->height = kCursorBufferSize;
        csc->drm_format = kDrmFormatAbgr8888;

        const uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                               AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                               AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

        for (uint32_t i = 0; i < kCursorSlotCount; ++i) {
            AHardwareBuffer_Desc desc{};
            desc.width = kCursorBufferSize;
            desc.height = kCursorBufferSize;
            desc.layers = 1;
            desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            desc.usage = usage;

            AHardwareBuffer* ahb = nullptr;
            int rc = AHardwareBuffer_allocate(&desc, &ahb);
            if (rc != 0 || !ahb) {
                ALOGW("AllocateCursorSwapchain slot %u failed rc=%d", i, rc);
                return nullptr;
            }
            AHardwareBuffer_Desc actual{};
            AHardwareBuffer_describe(ahb, &actual);
            const native_handle_t* nh = AHardwareBuffer_getNativeHandle(ahb);
            if (!nh || nh->numFds < 1 || nh->data[0] < 0) {
                AHardwareBuffer_release(ahb);
                return nullptr;
            }
            bool is_ubwc = false;
            if (nh->numInts >= 8 && nh->data[nh->numFds + 0] == kQtiPrivateHandleMagic) {
                uint32_t qti_flags = static_cast<uint32_t>(nh->data[nh->numFds + 1]);
                is_ubwc = ((qti_flags & kQtiPrivFlagsUbwcAligned) != 0);
            }
            csc->slots[i].ahb = ahb;
            csc->slots[i].dmabuf_fd = nh->data[0];
            csc->slots[i].stride_bytes = actual.stride * 4u;
            csc->slots[i].offset_bytes = 0;
            csc->slots[i].drm_modifier = is_ubwc ? kDrmModQcomCompressed : kDrmModLinear;
        }
        ALOGI("Allocated %u hardware cursor slots (%ux%u stride=%uB mod=0x%llx)",
              kCursorSlotCount, csc->width, csc->height, csc->slots[0].stride_bytes,
              static_cast<unsigned long long>(csc->slots[0].drm_modifier));
        return csc;
    }

    bool SendCursorInit(int fd, const CursorSwapchain& csc) {
        ShwcCursorInit init{};
        init.width = csc.width;
        init.height = csc.height;
        init.drm_format = csc.drm_format;
        init.slot_count = kCursorSlotCount;
        int fds[kCursorSlotCount];
        for (uint32_t i = 0; i < kCursorSlotCount; ++i) {
            fds[i] = csc.slots[i].dmabuf_fd;
            init.slots[i].stride_bytes = csc.slots[i].stride_bytes;
            init.slots[i].offset_bytes = csc.slots[i].offset_bytes;
            init.slots[i].drm_modifier = csc.slots[i].drm_modifier;
        }
        ShwcMsgHeader hdr{
                .magic = kShwcMagic,
                .type = kTypeCursorInit,
                .fd_count = static_cast<uint16_t>(kCursorSlotCount),
                .payload_len = sizeof(init),
        };
        std::lock_guard<std::mutex> send_lk(display_send_mutex_);
        return SendAllMsg(fd, &hdr, sizeof(hdr), &init, sizeof(init), fds, kCursorSlotCount);
    }

    void UpdateVsyncVisibilityLocked() {
        bool has_surface = false;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            has_surface = (sc_holder_ != nullptr && sc_holder_->sc != nullptr);
        }
        uint32_t vis = (visible_.load(std::memory_order_acquire) && has_surface) ? 1u : 0u;
        if (vsync_shm_) {
            uint32_t prev = vsync_shm_->display_visible.exchange(vis, std::memory_order_acq_rel);
            if (prev == 0 && vis != 0 && vsync_eventfd_ >= 0) {
                // Single wakeup on hidden -> visible transition so KWin exits its 500ms
                // visibility poll immediately; active frame pacing remains real-VSync driven.
                uint64_t one = 1;
                ssize_t ignored = write(vsync_eventfd_, &one, sizeof(one));
                (void)ignored;
            }
        }
    }

    bool SendDisplayPacket(uint16_t type, const void* payload, size_t payload_len,
                           const int* fds, size_t fd_count) {
        if (display_fd_.load(std::memory_order_acquire) < 0) {
            return false;
        }
        ShwcMsgHeader hdr{
                .magic = kShwcMagic,
                .type = type,
                .fd_count = static_cast<uint16_t>(fd_count),
                .payload_len = static_cast<uint32_t>(payload_len),
        };
        std::lock_guard<std::mutex> send_lk(display_send_mutex_);
        int fd = display_fd_.load(std::memory_order_acquire);
        if (fd < 0) {
            return false;
        }
        return SendAllMsg(fd, &hdr, sizeof(hdr), payload, payload_len, fds, fd_count);
    }

    bool SendSwapchainInit(int fd, const Swapchain& sc) {
        ShwcSwapchainInit init{};
        init.width = sc.width;
        init.height = sc.height;
        init.drm_format = sc.drm_format;
        init.slot_count = kSlotCount;
        init.refresh_mhz = sc.refresh_mhz;
        init.scale_x1000 = sc.scale_x1000;
        int fds[kSlotCount + 2];
        for (uint32_t i = 0; i < kSlotCount; ++i) {
            fds[i] = sc.slots[i].dmabuf_fd;
            init.slots[i].stride_bytes = sc.slots[i].stride_bytes;
            init.slots[i].offset_bytes = sc.slots[i].offset_bytes;
            init.slots[i].drm_modifier = sc.slots[i].drm_modifier;
        }
        fds[kSlotCount] = vsync_shm_fd_;
        fds[kSlotCount + 1] = vsync_eventfd_;
        ShwcMsgHeader hdr{
                .magic = kShwcMagic,
                .type = kTypeSwapchainInit,
                .fd_count = static_cast<uint16_t>(kSlotCount + 2),
                .payload_len = sizeof(init),
        };
        std::lock_guard<std::mutex> send_lk(display_send_mutex_);
        return SendAllMsg(fd, &hdr, sizeof(hdr), &init, sizeof(init), fds, kSlotCount + 2);
    }

    void SendReleaseSlot(uint64_t session_id, uint32_t slot_index, int release_fence_fd) {
        if (session_id != current_session_id_.load(std::memory_order_acquire)) {
            CloseFdSafe(&release_fence_fd);
            return;
        }
        // Skip kernel SCM_RIGHTS fd dup/install when SurfaceFlinger returns an already-signaled fence.
        if (release_fence_fd >= 0) {
            struct pollfd pfd {};
            pfd.fd = release_fence_fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
                CloseFdSafe(&release_fence_fd);
            }
        }
        ShwcReleaseSlot rel{.slot_index = slot_index};
        int fds[1] = {release_fence_fd};
        size_t fd_cnt = (release_fence_fd >= 0) ? 1u : 0u;
        SendDisplayPacket(kTypeReleaseSlot, &rel, sizeof(rel), fd_cnt ? fds : nullptr, fd_cnt);
        CloseFdSafe(&release_fence_fd);
    }

    void SendReleaseDirectBuf(uint64_t session_id, uint32_t buf_id, int release_fence_fd) {
        if (session_id != current_session_id_.load(std::memory_order_acquire)) {
            CloseFdSafe(&release_fence_fd);
            return;
        }
        if (release_fence_fd >= 0) {
            struct pollfd pfd {};
            pfd.fd = release_fence_fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
                CloseFdSafe(&release_fence_fd);
            }
        }
        ShwcReleaseDirectBuf rel{.buf_id = buf_id};
        int fds[1] = {release_fence_fd};
        size_t fd_cnt = (release_fence_fd >= 0) ? 1u : 0u;
        SendDisplayPacket(kTypeReleaseDirectBuf, &rel, sizeof(rel), fd_cnt ? fds : nullptr, fd_cnt);
        CloseFdSafe(&release_fence_fd);
    }

    void SendReleaseCursorSlot(uint64_t session_id, uint32_t slot_index, int release_fence_fd) {
        if (session_id != current_session_id_.load(std::memory_order_acquire)) {
            CloseFdSafe(&release_fence_fd);
            return;
        }
        if (release_fence_fd >= 0) {
            struct pollfd pfd {};
            pfd.fd = release_fence_fd;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN)) {
                CloseFdSafe(&release_fence_fd);
            }
        }
        ShwcReleaseSlot rel{.slot_index = slot_index};
        int fds[1] = {release_fence_fd};
        size_t fd_cnt = (release_fence_fd >= 0) ? 1u : 0u;
        SendDisplayPacket(kTypeCursorRelease, &rel, sizeof(rel), fd_cnt ? fds : nullptr, fd_cnt);
        CloseFdSafe(&release_fence_fd);
    }

    void SendDirectBufAck(uint32_t buf_id, uint32_t status) {
        ShwcDirectBufAck ack{.buf_id = buf_id, .status = status};
        SendDisplayPacket(kTypeDirectBufAck, &ack, sizeof(ack), nullptr, 0);
    }

    void ClearDirectBuffers() {
        direct_bufs_.clear();
        for (auto& kv : direct_templates_) {
            if (kv.second) {
                AHardwareBuffer_release(kv.second);
            }
        }
        direct_templates_.clear();
    }

    AHardwareBuffer* GetOrAllocDirectTemplate(const std::shared_ptr<Swapchain>& session_sc,
                                              uint32_t width, uint32_t height,
                                              uint32_t ahb_format, bool want_ubwc,
                                              bool cpu_linear = false) {
        if (!cpu_linear && session_sc && session_sc->width == width &&
            session_sc->height == height && session_sc->slots[0].ahb) {
            const uint32_t sc_fmt = (session_sc->drm_format == kDrmFormatXbgr8888)
                                            ? AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM
                                            : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            const bool sc_ubwc = (session_sc->slots[0].drm_modifier == kDrmModQcomCompressed);
            if (sc_fmt == ahb_format && sc_ubwc == want_ubwc) {
                return session_sc->slots[0].ahb;
            }
        }
        DirectTemplateKey key{width, height, ahb_format, want_ubwc, cpu_linear};
        auto it = direct_templates_.find(key);
        if (it != direct_templates_.end()) {
            return it->second;
        }
        if (direct_templates_.size() >= kMaxDirectTemplates) {
            for (auto& kv : direct_templates_) {
                if (kv.second) {
                    AHardwareBuffer_release(kv.second);
                }
            }
            direct_templates_.clear();
        }
        uint64_t usage = cpu_linear
                                 ? (AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                                    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN)
                                 : (AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                                    AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                                    AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY);
        if (want_ubwc && !cpu_linear) {
            usage |= AHARDWAREBUFFER_USAGE_VENDOR_0;
        }
        AHardwareBuffer_Desc desc{};
        desc.width = width;
        desc.height = height;
        desc.layers = 1;
        desc.format = ahb_format;
        desc.usage = usage;
        AHardwareBuffer* tmpl = nullptr;
        if (AHardwareBuffer_allocate(&desc, &tmpl) != 0 || !tmpl) {
            return nullptr;
        }
        direct_templates_[key] = tmpl;
        return tmpl;
    }

    static bool CopyDmabufMetadata(int src_fd, int dst_fd, size_t size) {
        if (src_fd < 0 || dst_fd < 0 || size == 0 || size > 1048576u) {
            return false;
        }
        void* src_map = mmap(nullptr, size, PROT_READ, MAP_SHARED, src_fd, 0);
        if (src_map == MAP_FAILED) {
            return false;
        }
        void* dst_map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, dst_fd, 0);
        if (dst_map == MAP_FAILED) {
            munmap(src_map, size);
            return false;
        }
        struct dma_buf_sync start_r{.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        struct dma_buf_sync start_w{.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE};
        (void)ioctl(src_fd, DMA_BUF_IOCTL_SYNC, &start_r);
        (void)ioctl(dst_fd, DMA_BUF_IOCTL_SYNC, &start_w);
        memcpy(dst_map, src_map, size);
        struct dma_buf_sync end_w{.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE};
        struct dma_buf_sync end_r{.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
        (void)ioctl(dst_fd, DMA_BUF_IOCTL_SYNC, &end_w);
        (void)ioctl(src_fd, DMA_BUF_IOCTL_SYNC, &end_r);
        munmap(dst_map, size);
        munmap(src_map, size);
        return true;
    }

    static bool RefreshStagingDirectBuf(const DirectBufHolder& h) {
        if (!h.staging_upload || !h.ahb || !h.src_map || h.src_map == MAP_FAILED ||
            h.src_dmabuf_fd < 0 || h.width == 0 || h.height == 0) {
            return false;
        }
        // Wait briefly for the client's implicit dma_resv GPU write fence on the dmabuf.
        struct pollfd pfd {};
        pfd.fd = h.src_dmabuf_fd;
        pfd.events = POLLIN;
        (void)poll(&pfd, 1, 8);

        struct dma_buf_sync start_r{.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
        (void)ioctl(h.src_dmabuf_fd, DMA_BUF_IOCTL_SYNC, &start_r);

        void* dst_ptr = nullptr;
        const int lrc = AHardwareBuffer_lock(h.ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1,
                                             nullptr, &dst_ptr);
        if (lrc != 0 || !dst_ptr) {
            struct dma_buf_sync end_r{.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
            (void)ioctl(h.src_dmabuf_fd, DMA_BUF_IOCTL_SYNC, &end_r);
            return false;
        }

        const size_t row_bytes = static_cast<size_t>(h.width) * 4u;
        const auto* src_base = static_cast<const uint8_t*>(h.src_map);
        auto* dst_base = static_cast<uint8_t*>(dst_ptr);
        if (h.src_stride_bytes == h.dst_stride_bytes && h.src_stride_bytes >= row_bytes) {
            memcpy(dst_base, src_base, static_cast<size_t>(h.src_stride_bytes) * h.height);
        } else {
            for (uint32_t y = 0; y < h.height; ++y) {
                memcpy(dst_base + static_cast<size_t>(y) * h.dst_stride_bytes,
                       src_base + static_cast<size_t>(y) * h.src_stride_bytes, row_bytes);
            }
        }

        AHardwareBuffer_unlock(h.ahb, nullptr);
        struct dma_buf_sync end_r{.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
        (void)ioctl(h.src_dmabuf_fd, DMA_BUF_IOCTL_SYNC, &end_r);
        return true;
    }

    void HandleRegisterDirectBuf(const std::shared_ptr<Swapchain>& session_sc,
                                 const ShwcRegisterDirectBuf& reg, int dmabuf_fd) {
        auto reject = [&](const char* reason) {
            ALOGW("Direct scanout reject buf_id=%u (%ux%u fmt=0x%x mod=0x%llx stride=%u): %s",
                  reg.buf_id, reg.width, reg.height, reg.drm_format,
                  static_cast<unsigned long long>(reg.drm_modifier), reg.stride_bytes, reason);
            CloseFdSafe(&dmabuf_fd);
            SendDirectBufAck(reg.buf_id, 0u);
        };

        char prop_buf[PROP_VALUE_MAX] = {};
        if (__system_property_get("persist.sheng.hwc.direct_scanout", prop_buf) > 0 &&
            strcmp(prop_buf, "0") == 0) {
            reject("disabled by property");
            return;
        }
        if (!session_sc || dmabuf_fd < 0 || reg.buf_id == 0 || reg.offset_bytes != 0 ||
            reg.width == 0 || reg.height == 0 || reg.width > kMaxSurfaceWidth ||
            reg.height > kMaxSurfaceHeight) {
            reject("invalid params or out-of-range size");
            return;
        }
        if (direct_bufs_.size() >= kMaxDirectBufs && direct_bufs_.find(reg.buf_id) == direct_bufs_.end()) {
            reject("direct buffer table full");
            return;
        }

        uint32_t ahb_format = 0;
        bool want_ubwc = false;
        if (reg.drm_modifier == kDrmModQcomCompressed) {
            want_ubwc = true;
            if (reg.drm_format == kDrmFormatXbgr8888) {
                ahb_format = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM;
            } else if (reg.drm_format == kDrmFormatAbgr8888) {
                ahb_format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            } else {
                reject("format unsupported for QTI UBWC");
                return;
            }
        } else if (reg.drm_modifier == kDrmModLinear) {
            want_ubwc = false;
            if (reg.drm_format == kDrmFormatXbgr8888) {
                ahb_format = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM;
            } else if (reg.drm_format == kDrmFormatAbgr8888) {
                ahb_format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            } else if (reg.drm_format == kDrmFormatXrgb8888 || reg.drm_format == kDrmFormatArgb8888) {
                ahb_format = AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM;
            } else {
                reject("format unsupported for linear scanout");
                return;
            }
        } else {
            reject("unsupported drm modifier");
            return;
        }

        AHardwareBuffer* tmpl_ahb = GetOrAllocDirectTemplate(
                session_sc, reg.width, reg.height, ahb_format, want_ubwc, /*cpu_linear=*/false);
        if (!tmpl_ahb) {
            reject("template AHardwareBuffer allocation failed");
            return;
        }

        AHardwareBuffer_Desc tmpl_desc{};
        AHardwareBuffer_describe(tmpl_ahb, &tmpl_desc);
        // For linear dmabufs (e.g. Plasma Vulkan WSI ARGB8888/XRGB8888), Adreno GPU-readable
        // usage pads width (e.g. 2560 -> 2624) while Mesa uses exact 256B-aligned stride.
        // Cloning without GPU_SAMPLED_IMAGE causes SurfaceFlinger RenderEngine & screencap to
        // black out the layer ("not gpu readable"). Instead, back mismatched linear planes with a
        // GPU-readable B8G8R8A8_UNORM AHB (0x930) refreshed ONLY when the plane actually updates
        // (0.000ms during steady-state Chrome scrolling/video via kPlaneFlagReuseBuf!).
        if (!want_ubwc && tmpl_desc.stride * 4u != reg.stride_bytes) {
            const off_t src_sz = lseek(dmabuf_fd, 0, SEEK_END);
            const size_t min_bytes = static_cast<size_t>(reg.stride_bytes) * reg.height;
            if (src_sz <= 0 || static_cast<size_t>(src_sz) < min_bytes ||
                reg.stride_bytes < reg.width * 4u) {
                reject("linear staging dmabuf too small");
                return;
            }
            void* mapped = mmap(nullptr, static_cast<size_t>(src_sz), PROT_READ, MAP_SHARED,
                                dmabuf_fd, 0);
            if (mapped == MAP_FAILED) {
                reject("linear staging dmabuf mmap failed");
                return;
            }
            AHardwareBuffer_Desc stg_desc{};
            stg_desc.width = reg.width;
            stg_desc.height = reg.height;
            stg_desc.layers = 1;
            stg_desc.format = ahb_format;
            stg_desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                             AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                             AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
            AHardwareBuffer* stg_ahb = nullptr;
            if (AHardwareBuffer_allocate(&stg_desc, &stg_ahb) != 0 || !stg_ahb) {
                munmap(mapped, static_cast<size_t>(src_sz));
                reject("linear staging AHardwareBuffer_allocate failed");
                return;
            }
            AHardwareBuffer_Desc stg_actual{};
            AHardwareBuffer_describe(stg_ahb, &stg_actual);
            auto holder = std::make_shared<DirectBufHolder>();
            holder->ahb = stg_ahb;
            holder->width = reg.width;
            holder->height = reg.height;
            holder->staging_upload = true;
            holder->src_dmabuf_fd = dmabuf_fd;
            holder->src_map = mapped;
            holder->src_map_size = static_cast<size_t>(src_sz);
            holder->src_stride_bytes = reg.stride_bytes;
            holder->dst_stride_bytes = stg_actual.stride * 4u;
            dmabuf_fd = -1;  // ownership transferred to holder
            direct_bufs_[reg.buf_id] = std::move(holder);
            ALOGI("Direct scanout registered staging buf_id=%u (%ux%u fmt=0x%x srcStride=%u "
                  "dstStride=%u size=%lld)",
                  reg.buf_id, reg.width, reg.height, reg.drm_format, reg.stride_bytes,
                  stg_actual.stride * 4u, static_cast<long long>(src_sz));
            SendDirectBufAck(reg.buf_id, 1u);
            return;
        }
        tmpl_desc.rfu0 = 0;
        tmpl_desc.rfu1 = 0;
        const native_handle_t* tmpl_nh = AHardwareBuffer_getNativeHandle(tmpl_ahb);
        if (!tmpl_nh || tmpl_nh->numFds != 2 || tmpl_nh->numInts < 24 ||
            tmpl_nh->data[2] != kQtiPrivateHandleMagic) {
            reject("non-QTI template native handle");
            return;
        }
        const bool tmpl_ubwc =
                ((static_cast<uint32_t>(tmpl_nh->data[3]) & kQtiPrivFlagsUbwcAligned) != 0);
        if (tmpl_ubwc != want_ubwc) {
            reject("template UBWC flag mismatch");
            return;
        }
        if (tmpl_desc.stride * 4u != reg.stride_bytes) {
            ALOGW("Direct scanout stride mismatch buf_id=%u: client=%uB tmpl=%uB",
                  reg.buf_id, reg.stride_bytes, tmpl_desc.stride * 4u);
            reject("stride mismatch with QTI template");
            return;
        }

        const off_t client_size = lseek(dmabuf_fd, 0, SEEK_END);
        off_t tmpl_size = lseek(tmpl_nh->data[0], 0, SEEK_END);
        uint32_t tmpl_height = reg.height;
        // QTI Gralloc4 validateBufferSize() requires exact size == ion_fd_size.
        // Mesa Turnip linear dmabufs (e.g. Plasma panel ARGB8888) may pad allocation height beyond
        // reg.height (e.g. 55 -> 76 rows). Match the exact dmabuf byte size via a taller linear
        // template while preserving holder->height = reg.height and cropping to srcRect in HWC.
        if (!want_ubwc && client_size > tmpl_size && reg.stride_bytes > 0) {
            const uint32_t h_floor = static_cast<uint32_t>(client_size / reg.stride_bytes);
            const uint32_t h_ceil =
                    static_cast<uint32_t>((client_size + reg.stride_bytes - 1) / reg.stride_bytes);
            const uint32_t try_heights[2] = {h_floor, h_ceil};
            for (uint32_t h_try : try_heights) {
                if (h_try < reg.height || h_try > kMaxSurfaceHeight || h_try == tmpl_height) {
                    continue;
                }
                AHardwareBuffer* sized_tmpl = GetOrAllocDirectTemplate(
                        session_sc, reg.width, h_try, ahb_format, false, /*cpu_linear=*/true);
                if (!sized_tmpl) {
                    continue;
                }
                AHardwareBuffer_Desc sized_desc{};
                AHardwareBuffer_describe(sized_tmpl, &sized_desc);
                sized_desc.rfu0 = 0;
                sized_desc.rfu1 = 0;
                const native_handle_t* sized_nh = AHardwareBuffer_getNativeHandle(sized_tmpl);
                if (!sized_nh || sized_nh->numFds != 2 || sized_nh->numInts < 24 ||
                    sized_nh->data[2] != kQtiPrivateHandleMagic) {
                    continue;
                }
                const off_t sized_bytes = lseek(sized_nh->data[0], 0, SEEK_END);
                if (sized_desc.stride * 4u == reg.stride_bytes && sized_bytes == client_size) {
                    tmpl_ahb = sized_tmpl;
                    tmpl_desc = sized_desc;
                    tmpl_nh = sized_nh;
                    tmpl_size = sized_bytes;
                    tmpl_height = h_try;
                    break;
                }
            }
        }
        if (client_size <= 0 || tmpl_size <= 0 || client_size != tmpl_size) {
            ALOGW("Direct scanout size mismatch buf_id=%u (%ux%u tmpl_h=%u fmt=0x%x): "
                  "client=%lld tmpl=%lld stride=%u ubwc=%d",
                  reg.buf_id, reg.width, reg.height, tmpl_height, reg.drm_format,
                  static_cast<long long>(client_size), static_cast<long long>(tmpl_size),
                  reg.stride_bytes, want_ubwc ? 1 : 0);
            reject("dmabuf size mismatch with QTI template");
            return;
        }
        if (tmpl_nh->data[6] != static_cast<int>(reg.width) ||
            tmpl_nh->data[7] != static_cast<int>(tmpl_height) ||
            static_cast<uint32_t>(tmpl_nh->data[15]) != static_cast<uint32_t>(tmpl_size)) {
            reject("QTI private_handle_t layout invariant failed");
            return;
        }

        // Allocate a tiny 1x1 AHB solely for a clean QTI-owned metadata dmabuf, then clone the
        // template's MetaData_t (graphics_metadata/crop) into it.
        AHardwareBuffer_Desc meta_desc{};
        meta_desc.width = 1;
        meta_desc.height = 1;
        meta_desc.layers = 1;
        meta_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        meta_desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                          AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        AHardwareBuffer* meta_ahb = nullptr;
        if (AHardwareBuffer_allocate(&meta_desc, &meta_ahb) != 0 || !meta_ahb) {
            reject("metadata helper AHB allocation failed");
            return;
        }
        const native_handle_t* meta_nh = AHardwareBuffer_getNativeHandle(meta_ahb);
        const off_t tmpl_meta_sz = lseek(tmpl_nh->data[1], 0, SEEK_END);
        const off_t fresh_meta_sz =
                (meta_nh && meta_nh->numFds >= 2) ? lseek(meta_nh->data[1], 0, SEEK_END) : -1;
        if (!meta_nh || meta_nh->numFds != 2 || tmpl_meta_sz <= 0 ||
            fresh_meta_sz != tmpl_meta_sz ||
            !CopyDmabufMetadata(tmpl_nh->data[1], meta_nh->data[1],
                                static_cast<size_t>(tmpl_meta_sz))) {
            AHardwareBuffer_release(meta_ahb);
            reject("metadata dmabuf copy failed");
            return;
        }

        const size_t nh_bytes =
                sizeof(native_handle_t) +
                static_cast<size_t>(tmpl_nh->numFds + tmpl_nh->numInts) * sizeof(int);
        std::vector<uint8_t> raw_clone(nh_bytes);
        memcpy(raw_clone.data(), tmpl_nh, nh_bytes);
        auto* clone_nh = reinterpret_cast<native_handle_t*>(raw_clone.data());
        clone_nh->data[0] = dmabuf_fd;
        clone_nh->data[1] = meta_nh->data[1];
        const uint64_t unique_id =
                0x5348574300000000ULL |
                next_direct_handle_id_.fetch_add(1, std::memory_order_relaxed);
        memcpy(&clone_nh->data[11], &unique_id, sizeof(unique_id));
        clone_nh->data[16] = 0;  // offset
        clone_nh->data[17] = 0;  // offset_metadata
        memset(&clone_nh->data[18], 0, 6 * sizeof(int));  // base, base_metadata, gpuaddr

        AHardwareBuffer* imported_ahb = nullptr;
        const int rc = AHardwareBuffer_createFromHandle(
                &tmpl_desc, clone_nh, AHARDWAREBUFFER_CREATE_FROM_HANDLE_METHOD_CLONE,
                &imported_ahb);
        AHardwareBuffer_release(meta_ahb);
        CloseFdSafe(&dmabuf_fd);

        if (rc != 0 || !imported_ahb) {
            ALOGW("Direct scanout AHardwareBuffer_createFromHandle failed rc=%d buf_id=%u "
                  "(%ux%u tmpl_h=%u fmt=0x%x stride=%u client=%lld tmpl=%lld)",
                  rc, reg.buf_id, reg.width, reg.height, tmpl_height, reg.drm_format,
                  reg.stride_bytes, static_cast<long long>(client_size),
                  static_cast<long long>(tmpl_size));
            SendDirectBufAck(reg.buf_id, 0u);
            return;
        }

        auto holder = std::make_shared<DirectBufHolder>();
        holder->ahb = imported_ahb;
        holder->width = reg.width;
        holder->height = reg.height;
        direct_bufs_[reg.buf_id] = std::move(holder);
        ALOGI("Direct scanout registered buf_id=%u (%ux%u fmt=0x%x mod=0x%llx stride=%u size=%lld)",
              reg.buf_id, reg.width, reg.height, reg.drm_format,
              static_cast<unsigned long long>(reg.drm_modifier), reg.stride_bytes,
              static_cast<long long>(client_size));
        SendDirectBufAck(reg.buf_id, 1u);
    }

    void HandleUnregisterDirectBuf(uint32_t buf_id) {
        direct_bufs_.erase(buf_id);
    }

    static void OnBufferRelease(void* context, int release_fence_fd) {
        auto* ctx = static_cast<BufferReleaseCtx*>(context);
        if (!ctx) {
            CloseFdSafe(&release_fence_fd);
            return;
        }
        auto client = ctx->client.lock();
        const uint64_t session_id = ctx->session_id;
        const uint32_t slot_index = ctx->slot_index;
        const BufferReleaseKind kind = ctx->kind;
        BufferReleasePool::Release(ctx);
        if (client) {
            if (kind == BufferReleaseKind::DirectBuf) {
                client->SendReleaseDirectBuf(session_id, slot_index, release_fence_fd);
            } else if (kind == BufferReleaseKind::CursorSlot) {
                client->SendReleaseCursorSlot(session_id, slot_index, release_fence_fd);
            } else {
                client->SendReleaseSlot(session_id, slot_index, release_fence_fd);
            }
            release_fence_fd = -1;
        }
        CloseFdSafe(&release_fence_fd);
    }

    static void OnTransactionCommit(void* context, ASurfaceTransactionStats* stats) {
        std::unique_ptr<OnCommitCtx> ctx(static_cast<OnCommitCtx*>(context));
        if (!ctx || !stats) {
            return;
        }
        int64_t latch_ns = ASurfaceTransactionStats_getLatchTime(stats);
        if (latch_ns > 0) {
            if (auto client = ctx->client.lock()) {
                client->RecordExternalLatchTime(ctx->config_gen, static_cast<uint64_t>(latch_ns));
            }
        }
    }

    void RecordExternalLatchTime(uint64_t gen, uint64_t latch_ns) {
        if (gen == config_gen_.load(std::memory_order_acquire) &&
            !allow_fps_vote_.load(std::memory_order_acquire)) {
            ext_latch_time_ns_.store(latch_ns, std::memory_order_release);
        }
    }

    void SubmitBufferToSurfaceControl(uint64_t session_id, uint64_t config_gen,
                                      const std::shared_ptr<Swapchain>& session_sc,
                                      const std::shared_ptr<DirectBufHolder>& direct_buf,
                                      AHardwareBuffer* ahb, uint32_t id_or_slot, bool is_direct,
                                      int32_t dmg_x, int32_t dmg_y, int32_t dmg_w, int32_t dmg_h,
                                      int render_fence_fd) {
        const uint64_t now = MonotonicNowNs();
        NotePresentSubmission(now);
        OnActivityWake(false);

        if (is_direct && direct_buf && direct_buf->staging_upload) {
            RefreshStagingDirectBuf(*direct_buf);
        }

        const int32_t src_w = static_cast<int32_t>(is_direct ? direct_buf->width : session_sc->width);
        const int32_t src_h =
                static_cast<int32_t>(is_direct ? direct_buf->height : session_sc->height);

        std::shared_ptr<SurfaceControlHolder> holder;
        ASurfaceControl* main_layer = nullptr;
        int32_t dst_w = src_w;
        int32_t dst_h = src_h;
        float desired_vote_fps = GetActiveVoteFps();
        bool need_vote = false;
        bool need_parent_show = false;
        bool need_main_init = false;
        bool need_geometry = false;
        ASurfaceControl* planes_to_destroy[kMaxDirectPlanes] = {};
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (visible_.load(std::memory_order_acquire) && sc_holder_ && sc_holder_->sc) {
                holder = sc_holder_;
                if (!holder->main_sc) {
                    holder->main_sc = ASurfaceControl_create(holder->sc, "ShengLinuxMain");
                    if (!holder->main_sc) {
                        ALOGE("ASurfaceControl_create(ShengLinuxMain) failed");
                        holder.reset();
                    } else {
                        holder->main_props_applied = false;
                        holder->applied_src_w = -1;
                        holder->applied_src_h = -1;
                        holder->applied_dst_w = -1;
                        holder->applied_dst_h = -1;
                    }
                }
                if (holder) {
                    main_layer = holder->main_sc;
                    holder->has_presented_buffer = true;
                    holder->active_swapchain = session_sc;
                    dst_w = holder->dst_w;
                    dst_h = holder->dst_h;
                    if (holder->voted_fps != desired_vote_fps) {
                        holder->voted_fps = desired_vote_fps;
                        need_vote = true;
                    }
                    fps_vote_dropped_.store(false, std::memory_order_release);
                    need_parent_show = !holder->static_props_applied;
                    holder->static_props_applied = true;
                    need_main_init = !holder->main_props_applied;
                    holder->main_props_applied = true;
                    need_geometry = need_main_init ||
                                    holder->applied_src_w != src_w ||
                                    holder->applied_src_h != src_h ||
                                    holder->applied_dst_w != dst_w ||
                                    holder->applied_dst_h != dst_h;
                    holder->applied_src_w = src_w;
                    holder->applied_src_h = src_h;
                    holder->applied_dst_w = dst_w;
                    holder->applied_dst_h = dst_h;
                    // Reparent & destroy plane child layers instead of setBuffer(nullptr):
                    // Android 16 Layer::setBuffer(nullptr) wipes releaseBufferListener without
                    // firing OnBufferRelease, whereas Layer::~Layer() on reparent(nullptr)
                    // guarantees OnBufferRelease fires with the exact hardware retire fence.
                    for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
                        if (holder->planes[p].sc) {
                            planes_to_destroy[p] = holder->planes[p].sc;
                            holder->planes[p] = SurfaceControlHolder::PlaneState{};
                        }
                    }
                }
            }
        }

        if (!holder || !main_layer) {
            CloseFdSafe(&render_fence_fd);
            if (is_direct) {
                SendReleaseDirectBuf(session_id, id_or_slot, -1);
            } else {
                SendReleaseSlot(session_id, id_or_slot, -1);
            }
            return;
        }

        ASurfaceTransaction* tx = ASurfaceTransaction_create();
        for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
            if (planes_to_destroy[p]) {
                ASurfaceTransaction_setVisibility(tx, planes_to_destroy[p],
                                                  ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                ASurfaceTransaction_reparent(tx, planes_to_destroy[p], nullptr);
            }
        }
        if (need_parent_show) {
            ASurfaceTransaction_setVisibility(tx, holder->sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        }
        if (need_main_init) {
            ASurfaceTransaction_setZOrder(tx, main_layer, 0);
            ASurfaceTransaction_setVisibility(tx, main_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
            ASurfaceTransaction_setBufferTransparency(tx, main_layer,
                                                      ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
            ASurfaceTransaction_setBufferDataSpace(tx, main_layer, ADATASPACE_SRGB);
        }

        if (need_geometry) {
            ARect src{0, 0, src_w, src_h};
            ARect dst{0, 0, dst_w, dst_h};
            ASurfaceTransaction_setGeometry(tx, main_layer, src, dst,
                                            ANATIVEWINDOW_TRANSFORM_IDENTITY);
        }

        auto* rel_ctx = BufferReleasePool::Acquire(
                release_pool_, weak_from_this(), session_sc, direct_buf, nullptr, session_id,
                id_or_slot,
                is_direct ? BufferReleaseKind::DirectBuf : BufferReleaseKind::SwapchainSlot);
        ASurfaceTransaction_setBufferWithRelease(tx, main_layer, ahb, render_fence_fd, rel_ctx,
                                                 &HwcClient::OnBufferRelease);
        // ASurfaceTransaction_setBufferWithRelease takes ownership of render_fence_fd.

        if (dmg_w > 0 && dmg_h > 0) {
            int32_t l = std::max<int32_t>(0, dmg_x);
            int32_t t = std::max<int32_t>(0, dmg_y);
            int32_t r = std::min<int32_t>(src_w, dmg_x + dmg_w);
            int32_t b = std::min<int32_t>(src_h, dmg_y + dmg_h);
            if (r > l && b > t) {
                ARect dmg{l, t, r, b};
                ASurfaceTransaction_setDamageRegion(tx, main_layer, &dmg, 1);
            } else {
                ASurfaceTransaction_setDamageRegion(tx, main_layer, nullptr, 0);
            }
        } else {
            ASurfaceTransaction_setDamageRegion(tx, main_layer, nullptr, 0);
        }

        if (need_vote) {
            ASurfaceTransaction_setFrameRate(tx, holder->sc, desired_vote_fps,
                                             GetVoteCompat(desired_vote_fps));
        }

        // On external follower displays, sparsely sample SurfaceFlinger's latch timestamp via
        // OnCommit so our external timerfd PLL stays phase-locked to the external display's VSync.
        if (!allow_fps_vote_.load(std::memory_order_acquire)) {
            uint64_t frame_num = ext_pll_frame_counter_.fetch_add(1, std::memory_order_relaxed);
            if (frame_num < 4 || (frame_num % kExtPllSampleStride) == 0) {
                auto* commit_ctx = new OnCommitCtx{weak_from_this(), config_gen};
                ASurfaceTransaction_setOnCommit(tx, commit_ctx, &HwcClient::OnTransactionCommit);
            }
        }

        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);

        for (uint32_t p = 0; p < kMaxDirectPlanes; ++p) {
            if (planes_to_destroy[p]) {
                ASurfaceControl_release(planes_to_destroy[p]);
            }
        }

        // Re-arm VSync pacing / wake looper only if it had gone idle.
        if (!IsVsyncArmed()) {
            WakeLooper();
        }
    }

    void HandlePresentFrame(uint64_t session_id, uint64_t config_gen,
                            const std::shared_ptr<Swapchain>& session_sc,
                            const ShwcPresentFrame& pkt, int render_fence_fd) {
        if (!session_sc || pkt.slot_index >= kSlotCount ||
            !session_sc->slots[pkt.slot_index].ahb) {
            ALOGE("Invalid slot_index %u in TYPE_PRESENT_FRAME", pkt.slot_index);
            CloseFdSafe(&render_fence_fd);
            return;
        }
        SubmitBufferToSurfaceControl(session_id, config_gen, session_sc, nullptr,
                                     session_sc->slots[pkt.slot_index].ahb, pkt.slot_index,
                                     false, pkt.dmg_x, pkt.dmg_y, pkt.dmg_w, pkt.dmg_h,
                                     render_fence_fd);
    }

    void HandlePresentDirectBuf(uint64_t session_id, uint64_t config_gen,
                                const std::shared_ptr<Swapchain>& session_sc,
                                const ShwcPresentDirectBuf& pkt, int render_fence_fd) {
        auto it = direct_bufs_.find(pkt.buf_id);
        if (it == direct_bufs_.end() || !it->second || !it->second->ahb) {
            ALOGW("Unknown direct buf_id=%u in TYPE_PRESENT_DIRECT_BUF", pkt.buf_id);
            CloseFdSafe(&render_fence_fd);
            SendReleaseDirectBuf(session_id, pkt.buf_id, -1);
            return;
        }
        SubmitBufferToSurfaceControl(session_id, config_gen, session_sc, it->second,
                                     it->second->ahb, pkt.buf_id, true, pkt.dmg_x, pkt.dmg_y,
                                     pkt.dmg_w, pkt.dmg_h, render_fence_fd);
    }

    void HandlePresentLayers(uint64_t session_id, uint64_t config_gen,
                             const std::shared_ptr<Swapchain>& session_sc,
                             const ShwcPresentLayers& pkt) {
        const uint32_t count = std::min(pkt.layer_count, kMaxDirectPlanes);
        auto release_new_bufs = [&]() {
            for (uint32_t p = 0; p < count; ++p) {
                if ((pkt.layers[p].flags & kPlaneFlagReuseBuf) == 0u && pkt.layers[p].buf_id != 0) {
                    SendReleaseDirectBuf(session_id, pkt.layers[p].buf_id, -1);
                }
            }
        };
        if (!session_sc || count == 0 || pkt.layer_count > kMaxDirectPlanes) {
            release_new_bufs();
            return;
        }

        std::array<std::shared_ptr<DirectBufHolder>, kMaxDirectPlanes> resolved{};
        for (uint32_t p = 0; p < count; ++p) {
            auto it = direct_bufs_.find(pkt.layers[p].buf_id);
            if (it == direct_bufs_.end() || !it->second || !it->second->ahb) {
                ALOGW("Unknown buf_id=%u in TYPE_PRESENT_LAYERS plane %u", pkt.layers[p].buf_id, p);
                release_new_bufs();
                return;
            }
            resolved[p] = it->second;
        }

        const uint64_t now = MonotonicNowNs();
        NotePresentSubmission(now);
        OnActivityWake(false);

        std::shared_ptr<SurfaceControlHolder> holder;
        int32_t dst_w = static_cast<int32_t>(session_sc->width);
        int32_t dst_h = static_cast<int32_t>(session_sc->height);
        float desired_vote_fps = GetActiveVoteFps();
        bool need_vote = false;
        bool need_parent_show = false;
        ASurfaceControl* main_to_destroy = nullptr;

        struct PlaneOp {
            ASurfaceControl* sc = nullptr;
            bool need_init = false;
            bool need_transparency = false;
            bool need_alpha = false;
            bool need_geometry = false;
            bool need_show = false;
            bool submit_buf = false;
            bool opaque = false;
            float alpha = 1.0f;
            ARect src{};
            ARect dst{};
        };
        PlaneOp ops[kMaxDirectPlanes];
        ASurfaceControl* planes_to_destroy[kMaxDirectPlanes] = {};
        bool create_failed = false;

        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (visible_.load(std::memory_order_acquire) && sc_holder_ && sc_holder_->sc) {
                holder = sc_holder_;
                holder->has_presented_buffer = true;
                holder->active_swapchain = session_sc;
                dst_w = holder->dst_w;
                dst_h = holder->dst_h;
                const float sx = static_cast<float>(dst_w) /
                                 static_cast<float>(std::max<uint32_t>(1u, session_sc->width));
                const float sy = static_cast<float>(dst_h) /
                                 static_cast<float>(std::max<uint32_t>(1u, session_sc->height));

                if (holder->voted_fps != desired_vote_fps) {
                    holder->voted_fps = desired_vote_fps;
                    need_vote = true;
                }
                fps_vote_dropped_.store(false, std::memory_order_release);

                if (!holder->static_props_applied) {
                    holder->static_props_applied = true;
                    need_parent_show = true;
                }

                for (uint32_t p = 0; p < count; ++p) {
                    auto& ps = holder->planes[p];
                    if (!ps.sc) {
                        char name[32];
                        snprintf(name, sizeof(name), "ShengLinuxPlane%u", p);
                        ps.sc = ASurfaceControl_create(holder->sc, name);
                        if (!ps.sc) {
                            ALOGE("ASurfaceControl_create(%s) failed", name);
                            create_failed = true;
                            break;
                        }
                        ps.props_applied = false;
                        ps.active = false;
                        ps.latched_buf_id = 0;
                    }
                    const ShwcLayerDesc& d = pkt.layers[p];
                    const bool is_opaque = (d.flags & kPlaneFlagOpaque) != 0u;
                    const bool reuse_req = (d.flags & kPlaneFlagReuseBuf) != 0u;
                    const bool actually_reuse =
                            reuse_req && ps.active && ps.latched_buf_id == d.buf_id;
                    const float clamped_alpha = std::clamp(d.alpha, 0.0f, 1.0f);
                    const int32_t s_dst_x = static_cast<int32_t>(std::lroundf(d.dst_x * sx));
                    const int32_t s_dst_y = static_cast<int32_t>(std::lroundf(d.dst_y * sy));
                    const int32_t s_dst_r =
                            static_cast<int32_t>(std::lroundf((d.dst_x + d.dst_w) * sx));
                    const int32_t s_dst_b =
                            static_cast<int32_t>(std::lroundf((d.dst_y + d.dst_h) * sy));
                    const int32_t s_dst_w = std::max<int32_t>(1, s_dst_r - s_dst_x);
                    const int32_t s_dst_h = std::max<int32_t>(1, s_dst_b - s_dst_y);

                    PlaneOp& op = ops[p];
                    op.sc = ps.sc;
                    op.need_init = !ps.props_applied;
                    op.opaque = is_opaque;
                    op.alpha = clamped_alpha;
                    op.need_transparency = op.need_init || (ps.opaque != is_opaque);
                    op.need_alpha = op.need_init || (std::fabs(ps.alpha - clamped_alpha) > 1e-4f);
                    op.need_geometry = op.need_init ||
                                       ps.src_x != d.src_x || ps.src_y != d.src_y ||
                                       ps.src_w != d.src_w || ps.src_h != d.src_h ||
                                       ps.dst_x != s_dst_x || ps.dst_y != s_dst_y ||
                                       ps.dst_w != s_dst_w || ps.dst_h != s_dst_h;
                    op.src = ARect{d.src_x, d.src_y, d.src_x + d.src_w, d.src_y + d.src_h};
                    op.dst = ARect{s_dst_x, s_dst_y, s_dst_x + s_dst_w, s_dst_y + s_dst_h};
                    op.need_show = !ps.active;
                    op.submit_buf = !actually_reuse;

                    ps.props_applied = true;
                    ps.active = true;
                    ps.opaque = is_opaque;
                    ps.alpha = clamped_alpha;
                    ps.latched_buf_id = d.buf_id;
                    ps.src_x = d.src_x;
                    ps.src_y = d.src_y;
                    ps.src_w = d.src_w;
                    ps.src_h = d.src_h;
                    ps.dst_x = s_dst_x;
                    ps.dst_y = s_dst_y;
                    ps.dst_w = s_dst_w;
                    ps.dst_h = s_dst_h;
                }
                if (!create_failed) {
                    if (holder->main_sc) {
                        main_to_destroy = holder->main_sc;
                        holder->main_sc = nullptr;
                        holder->main_props_applied = false;
                    }
                    for (uint32_t p = count; p < kMaxDirectPlanes; ++p) {
                        if (holder->planes[p].sc) {
                            planes_to_destroy[p] = holder->planes[p].sc;
                            holder->planes[p] = SurfaceControlHolder::PlaneState{};
                        }
                    }
                }
            }
        }

        if (!holder || create_failed) {
            release_new_bufs();
            return;
        }

        ASurfaceTransaction* tx = ASurfaceTransaction_create();
        if (need_parent_show) {
            ASurfaceTransaction_setVisibility(tx, holder->sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        }
        if (main_to_destroy) {
            ASurfaceTransaction_setVisibility(tx, main_to_destroy,
                                              ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_reparent(tx, main_to_destroy, nullptr);
        }

        for (uint32_t p = 0; p < count; ++p) {
            const PlaneOp& op = ops[p];
            const ShwcLayerDesc& d = pkt.layers[p];
            if (op.need_init) {
                ASurfaceTransaction_setZOrder(tx, op.sc, static_cast<int32_t>(1 + p));
                ASurfaceTransaction_setBufferDataSpace(tx, op.sc, ADATASPACE_SRGB);
            }
            if (op.need_transparency) {
                ASurfaceTransaction_setBufferTransparency(
                        tx, op.sc,
                        op.opaque ? ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE
                                  : ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
            }
            if (op.need_alpha) {
                ASurfaceTransaction_setBufferAlpha(tx, op.sc, op.alpha);
            }
            if (op.need_geometry) {
                ASurfaceTransaction_setGeometry(tx, op.sc, op.src, op.dst,
                                                ANATIVEWINDOW_TRANSFORM_IDENTITY);
            }
            if (op.submit_buf) {
                if (resolved[p]->staging_upload) {
                    RefreshStagingDirectBuf(*resolved[p]);
                }
                auto* rel_ctx = BufferReleasePool::Acquire(
                        release_pool_, weak_from_this(), session_sc, resolved[p], nullptr,
                        session_id, d.buf_id, BufferReleaseKind::DirectBuf);
                ASurfaceTransaction_setBufferWithRelease(tx, op.sc, resolved[p]->ahb, -1,
                                                         rel_ctx, &HwcClient::OnBufferRelease);
                if (d.dmg_w > 0 && d.dmg_h > 0) {
                    const int32_t bw = static_cast<int32_t>(resolved[p]->width);
                    const int32_t bh = static_cast<int32_t>(resolved[p]->height);
                    const int32_t l = std::max<int32_t>(0, d.dmg_x);
                    const int32_t t = std::max<int32_t>(0, d.dmg_y);
                    const int32_t r = std::min<int32_t>(bw, d.dmg_x + d.dmg_w);
                    const int32_t b = std::min<int32_t>(bh, d.dmg_y + d.dmg_h);
                    if (r > l && b > t) {
                        ARect dmg{l, t, r, b};
                        ASurfaceTransaction_setDamageRegion(tx, op.sc, &dmg, 1);
                    } else {
                        ASurfaceTransaction_setDamageRegion(tx, op.sc, nullptr, 0);
                    }
                } else {
                    ASurfaceTransaction_setDamageRegion(tx, op.sc, nullptr, 0);
                }
            }
            if (op.need_show) {
                ASurfaceTransaction_setVisibility(tx, op.sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
            }
        }

        for (uint32_t p = count; p < kMaxDirectPlanes; ++p) {
            if (planes_to_destroy[p]) {
                ASurfaceTransaction_setVisibility(tx, planes_to_destroy[p],
                                                  ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                ASurfaceTransaction_reparent(tx, planes_to_destroy[p], nullptr);
            }
        }

        if (need_vote) {
            ASurfaceTransaction_setFrameRate(tx, holder->sc, desired_vote_fps,
                                             GetVoteCompat(desired_vote_fps));
        }

        if (!allow_fps_vote_.load(std::memory_order_acquire)) {
            uint64_t frame_num = ext_pll_frame_counter_.fetch_add(1, std::memory_order_relaxed);
            if (frame_num < 4 || (frame_num % kExtPllSampleStride) == 0) {
                auto* commit_ctx = new OnCommitCtx{weak_from_this(), config_gen};
                ASurfaceTransaction_setOnCommit(tx, commit_ctx, &HwcClient::OnTransactionCommit);
            }
        }

        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);

        if (main_to_destroy) {
            ASurfaceControl_release(main_to_destroy);
        }
        for (uint32_t p = count; p < kMaxDirectPlanes; ++p) {
            if (planes_to_destroy[p]) {
                ASurfaceControl_release(planes_to_destroy[p]);
            }
        }

        if (!IsVsyncArmed()) {
            WakeLooper();
        }
    }

    void HandleCursorUpdate(uint64_t session_id, const std::shared_ptr<Swapchain>& session_sc,
                            const std::shared_ptr<CursorSwapchain>& cursor_sc,
                            const ShwcCursorUpdate& pkt, int render_fence_fd) {
        const bool has_buf = (pkt.has_new_buffer != 0u);
        if (has_buf && (!cursor_sc || pkt.slot_index >= kCursorSlotCount ||
                        !cursor_sc->slots[pkt.slot_index].ahb)) {
            CloseFdSafe(&render_fence_fd);
            return;
        }

        std::shared_ptr<SurfaceControlHolder> holder;
        ASurfaceControl* cursor_layer = nullptr;
        bool need_init = false;
        bool need_parent_show = false;
        float sx = 1.0f;
        float sy = 1.0f;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            if (visible_.load(std::memory_order_acquire) && sc_holder_ && sc_holder_->sc &&
                session_sc) {
                holder = sc_holder_;
                sx = static_cast<float>(holder->dst_w) /
                     static_cast<float>(std::max<uint32_t>(1u, session_sc->width));
                sy = static_cast<float>(holder->dst_h) /
                     static_cast<float>(std::max<uint32_t>(1u, session_sc->height));
                if (!holder->cursor_sc && (pkt.visible != 0u || has_buf)) {
                    holder->cursor_sc = ASurfaceControl_create(holder->sc, "ShengLinuxCursor");
                    holder->cursor_props_applied = false;
                }
                cursor_layer = holder->cursor_sc;
                if (cursor_layer) {
                    need_init = !holder->cursor_props_applied;
                    holder->cursor_props_applied = true;
                    holder->cursor_visible = (pkt.visible != 0u);
                    if (!holder->static_props_applied && pkt.visible != 0u) {
                        holder->static_props_applied = true;
                        need_parent_show = true;
                    }
                }
            }
        }

        if (!holder || !cursor_layer) {
            CloseFdSafe(&render_fence_fd);
            if (has_buf) {
                SendReleaseCursorSlot(session_id, pkt.slot_index, -1);
            }
            return;
        }

        ASurfaceTransaction* tx = ASurfaceTransaction_create();
        if (need_parent_show) {
            ASurfaceTransaction_setVisibility(tx, holder->sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        }
        if (need_init) {
            ASurfaceTransaction_setZOrder(tx, cursor_layer, 10);
            ASurfaceTransaction_setBufferTransparency(
                    tx, cursor_layer, ASURFACE_TRANSACTION_TRANSPARENCY_TRANSLUCENT);
            ASurfaceTransaction_setBufferDataSpace(tx, cursor_layer, ADATASPACE_SRGB);
            ASurfaceTransaction_setBufferTransform(tx, cursor_layer,
                                                   ANATIVEWINDOW_TRANSFORM_IDENTITY);
            ARect crop{0, 0, static_cast<int32_t>(cursor_sc ? cursor_sc->width : kCursorBufferSize),
                       static_cast<int32_t>(cursor_sc ? cursor_sc->height : kCursorBufferSize)};
            ASurfaceTransaction_setCrop(tx, cursor_layer, crop);
        }
        if (has_buf) {
            auto* rel_ctx = BufferReleasePool::Acquire(
                    release_pool_, weak_from_this(), session_sc, nullptr, cursor_sc, session_id,
                    pkt.slot_index, BufferReleaseKind::CursorSlot);
            ASurfaceTransaction_setBufferWithRelease(tx, cursor_layer,
                                                     cursor_sc->slots[pkt.slot_index].ahb,
                                                     render_fence_fd, rel_ctx,
                                                     &HwcClient::OnBufferRelease);
            ASurfaceTransaction_setDamageRegion(tx, cursor_layer, nullptr, 0);
        } else {
            CloseFdSafe(&render_fence_fd);
        }
        if (pkt.visible != 0u) {
            ASurfaceTransaction_setPosition(tx, cursor_layer,
                                            static_cast<int32_t>(std::lroundf(pkt.x * sx)),
                                            static_cast<int32_t>(std::lroundf(pkt.y * sy)));
            ASurfaceTransaction_setScale(tx, cursor_layer, sx, sy);
            ASurfaceTransaction_setVisibility(tx, cursor_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        } else {
            ASurfaceTransaction_setVisibility(tx, cursor_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
        }
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);
    }

    void HandleSetNightLight(const ShwcSetNightLight& pkt) {
        const bool active = (pkt.active != 0u) && (pkt.temperature < 6500u);
        night_light_active_.store(active, std::memory_order_release);
        SendSysctrlNightLight(active, active ? pkt.temperature : 6500u,
                              active ? pkt.r : 1.0f, active ? pkt.g : 1.0f, active ? pkt.b : 1.0f);
    }

    void DropFrameRateVoteIfIdle() {
        const uint64_t now = MonotonicNowNs();
        const uint64_t last_act = last_activity_ns_.load(std::memory_order_acquire);
        if (now <= last_act || (now - last_act) < kFrameRateVoteDropNs) {
            return;
        }
        std::shared_ptr<SurfaceControlHolder> holder;
        {
            std::lock_guard<std::mutex> lk(surface_mutex_);
            const uint64_t recheck_act = last_activity_ns_.load(std::memory_order_acquire);
            const uint64_t recheck_now = MonotonicNowNs();
            if (recheck_now <= recheck_act ||
                (recheck_now - recheck_act) < kFrameRateVoteDropNs) {
                return;
            }
            if (sc_holder_ && sc_holder_->sc && sc_holder_->voted_fps > 0.0f) {
                sc_holder_->voted_fps = 0.0f;
                holder = sc_holder_;
            }
            fps_vote_dropped_.store(true, std::memory_order_release);
        }
        if (holder) {
            ApplySurfaceFrameRateVote(holder, 0.0f);
        }
        if (!adpf_power_efficient_.load(std::memory_order_acquire)) {
            SetAdpfIdle(true, false /* workload_reset */);
        }
    }

    void RegisterThreadTid(std::atomic<pid_t>& slot, pid_t tid) {
        slot.store(tid, std::memory_order_release);
        EnsureAdpfSession();
    }

    // ADPF disabled: SM8550 lacks APERF_HINT_GRAPHICS_PIPELINE (graphics_pipeline=0) and
    // VmTerminalApp cannot attach Linux chroot KWin/Chrome TIDs, so per-frame PowerHAL Binder
    // IPCs only burned CPU/Binder traffic without boosting the actual compositor threads.
    // Linux scheduling boost is instead handled dynamically via sysctrl_helper perf_burst.
    void EnsureAdpfSession() {}
    void UpdateAdpfTarget(int64_t /*period_ns*/) {}
    void UpdateAdpfSurface(const std::shared_ptr<SurfaceControlHolder>& /*holder*/) {}
    void SetAdpfIdle(bool idle, bool /*workload_reset*/) {
        adpf_power_efficient_.store(idle, std::memory_order_release);
    }
    void ReportAdpfFrame(uint64_t /*frame_done_ns*/) {}
    void CloseAdpfSession() {
        adpf_power_efficient_.store(true, std::memory_order_release);
    }

    void NotifyClipboardJava(const uint8_t* data, size_t len) {
        if (!jvm_ || !callback_ref_ || !on_clip_mid_) return;
        JniEnvScope scope(jvm_);
        JNIEnv* env = scope.env();
        if (!env) return;
        jsize jlen = static_cast<jsize>(len);
        jbyteArray arr = env->NewByteArray(jlen);
        if (!arr) return;
        if (jlen > 0 && data) {
            env->SetByteArrayRegion(arr, 0, jlen, reinterpret_cast<const jbyte*>(data));
        }
        env->CallVoidMethod(callback_ref_, on_clip_mid_, arr);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        env->DeleteLocalRef(arr);
    }

    void NotifyHotkeyJava(uint32_t hotkey_id) {
        if (!jvm_ || !callback_ref_ || !on_hotkey_mid_) return;
        JniEnvScope scope(jvm_);
        JNIEnv* env = scope.env();
        if (!env) return;
        env->CallVoidMethod(callback_ref_, on_hotkey_mid_, static_cast<jint>(hotkey_id));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }

    void NotifyDisplayConnectedJava() {
        if (!jvm_ || !callback_ref_ || !on_display_connected_mid_) return;
        JniEnvScope scope(jvm_);
        JNIEnv* env = scope.env();
        if (!env) return;
        env->CallVoidMethod(callback_ref_, on_display_connected_mid_);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }

    void NotifyInputGrabChangedJava(bool active) {
        if (!jvm_ || !callback_ref_ || !on_input_grab_changed_mid_) return;
        JniEnvScope scope(jvm_);
        JNIEnv* env = scope.env();
        if (!env) return;
        env->CallVoidMethod(callback_ref_, on_input_grab_changed_mid_,
                            active ? JNI_TRUE : JNI_FALSE);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
    }

    void SyncInputGrabNotification() {
        std::lock_guard<std::mutex> lk(input_grab_notify_mutex_);
        const bool active = IsInputGrabActive();
        if (active != last_notified_input_grab_.exchange(active, std::memory_order_acq_rel)) {
            NotifyInputGrabChangedJava(active);
        }
    }

    bool WaitBackoff(int* backoff_ms, int min_ms, int max_ms, bool healthy_session) {
        if (healthy_session) {
            *backoff_ms = min_ms;
        }
        const int wait_ms = *backoff_ms;
        if (!healthy_session) {
            *backoff_ms = std::min(*backoff_ms * 2, max_ms);
        }
        return WaitWithWake(quit_eventfd_, wait_ms);
    }

    void DisplayLoop() {
        ConfigureThreadPriority("HwcDisplay", -16);
        RegisterThreadTid(display_tid_, GetCurrentTid());

        constexpr int kMinBackoffMs = 150;
        constexpr int kMaxBackoffMs = 1500;
        constexpr uint64_t kHealthySessionNs = 2000000000ULL;
        int backoff_ms = kMinBackoffMs;
        uint32_t fail_streak = 0;
        StreamRxBuffer rx;

        while (running_.load(std::memory_order_acquire)) {
            DisplayConfig cfg{};
            uint64_t gen = 0;
            {
                std::lock_guard<std::mutex> lk(config_mutex_);
                cfg = desired_cfg_;
                gen = config_gen_.load(std::memory_order_acquire);
            }
            immediate_reconnect_.store(false, std::memory_order_release);

            if (!active_swapchain_ || active_swapchain_->width != cfg.width ||
                active_swapchain_->height != cfg.height ||
                active_swapchain_->refresh_mhz != cfg.refresh_mhz ||
                active_swapchain_->scale_x1000 != cfg.scale_x1000) {
                auto next_sc = AllocateSwapchain(cfg);
                if (!next_sc) {
                    if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                        break;
                    }
                    continue;
                }
                active_swapchain_ = std::move(next_sc);
            }
            std::shared_ptr<Swapchain> session_sc = active_swapchain_;
            if (vsync_shm_ && !cfg.allow_fps_vote && cfg.refresh_mhz > 0) {
                vsync_shm_->period_ns.store(GetDesiredPacePeriodNs(), std::memory_order_release);
            }

            int fd = ConnectUnixSocket(display_sock_path_);
            if (fd < 0) {
                if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }
            if (config_gen_.load(std::memory_order_acquire) != gen) {
                close(fd);
                backoff_ms = kMinBackoffMs;
                continue;
            }
            if (fail_streak == 0 || (fail_streak % 10) == 0) {
                ALOGI("Connected to display.sock (%ux%u @ %umHz scale=%u)", session_sc->width,
                      session_sc->height, session_sc->refresh_mhz, session_sc->scale_x1000);
            }

            if (!SendSwapchainInit(fd, *session_sc)) {
                if (fail_streak == 0 || (fail_streak % 10) == 0) {
                    ALOGW("Failed sending TYPE_SWAPCHAIN_INIT: %s", strerror(errno));
                }
                fail_streak++;
                close(fd);
                if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }
            if (!active_cursor_swapchain_) {
                active_cursor_swapchain_ = AllocateCursorSwapchain();
            }
            std::shared_ptr<CursorSwapchain> session_cursor_sc = active_cursor_swapchain_;
            if (session_cursor_sc && !SendCursorInit(fd, *session_cursor_sc)) {
                ALOGW("Failed sending TYPE_CURSOR_INIT: %s", strerror(errno));
                fail_streak++;
                close(fd);
                if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }

            const uint64_t connected_ns = MonotonicNowNs();
            uint64_t sid = current_session_id_.fetch_add(1, std::memory_order_acq_rel) + 1;
            {
                std::lock_guard<std::mutex> lk(display_fd_mutex_);
                display_fd_.store(fd, std::memory_order_release);
            }
            ext_pll_frame_counter_.store(0, std::memory_order_release);
            display_connected_.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(surface_mutex_);
                if (sc_holder_) {
                    // Preserve active_swapchain so old buffer stays visible until first new frame.
                    sc_holder_->voted_fps = -1.0f;
                }
                fps_vote_dropped_.store(true, std::memory_order_release);
            }
            WakeVsync();
            WakeLooper();
            NotifyDisplayConnectedJava();

            rx.Clear();
            bool proto_ok = true;
            while (running_.load(std::memory_order_acquire) &&
                   config_gen_.load(std::memory_order_acquire) == gen) {
                while (rx.AvailableBytes() >= sizeof(ShwcMsgHeader)) {
                    ShwcMsgHeader hdr{};
                    memcpy(&hdr, rx.Data(), sizeof(hdr));
                    if (hdr.magic != kShwcMagic || hdr.payload_len > kMaxPayloadBytes ||
                        hdr.fd_count > kMaxAncillaryFds) {
                        ALOGE("Bad display.sock header magic=0x%x type=%u fds=%u len=%u",
                              hdr.magic, hdr.type, hdr.fd_count, hdr.payload_len);
                        proto_ok = false;
                        break;
                    }
                    const size_t total = sizeof(ShwcMsgHeader) + hdr.payload_len;
                    if (rx.AvailableBytes() < total || rx.AvailableFds() < hdr.fd_count) {
                        break;
                    }
                    const uint8_t* payload = rx.Data() + sizeof(ShwcMsgHeader);
                    if (hdr.type == kTypePresentFrame &&
                        hdr.payload_len == sizeof(ShwcPresentFrame)) {
                        ShwcPresentFrame pkt{};
                        memcpy(&pkt, payload, sizeof(pkt));
                        int fence_fd = (hdr.fd_count > 0) ? rx.PopFd() : -1;
                        if (hdr.fd_count > 1) {
                            rx.DiscardFds(hdr.fd_count - 1);
                        }
                        rx.ConsumeBytes(total);
                        HandlePresentFrame(sid, gen, session_sc, pkt, fence_fd);
                    } else if (hdr.type == kTypePresentDirectBuf &&
                               hdr.payload_len == sizeof(ShwcPresentDirectBuf)) {
                        ShwcPresentDirectBuf pkt{};
                        memcpy(&pkt, payload, sizeof(pkt));
                        int fence_fd = (hdr.fd_count > 0) ? rx.PopFd() : -1;
                        if (hdr.fd_count > 1) {
                            rx.DiscardFds(hdr.fd_count - 1);
                        }
                        rx.ConsumeBytes(total);
                        HandlePresentDirectBuf(sid, gen, session_sc, pkt, fence_fd);
                    } else if (hdr.type == kTypeRegisterDirectBuf &&
                               hdr.payload_len == sizeof(ShwcRegisterDirectBuf)) {
                        ShwcRegisterDirectBuf reg{};
                        memcpy(&reg, payload, sizeof(reg));
                        int dmabuf_fd = (hdr.fd_count > 0) ? rx.PopFd() : -1;
                        if (hdr.fd_count > 1) {
                            rx.DiscardFds(hdr.fd_count - 1);
                        }
                        rx.ConsumeBytes(total);
                        HandleRegisterDirectBuf(session_sc, reg, dmabuf_fd);
                    } else if (hdr.type == kTypeUnregisterDirectBuf &&
                               hdr.payload_len == sizeof(ShwcUnregisterDirectBuf)) {
                        ShwcUnregisterDirectBuf unreg{};
                        memcpy(&unreg, payload, sizeof(unreg));
                        rx.DiscardFds(hdr.fd_count);
                        rx.ConsumeBytes(total);
                        HandleUnregisterDirectBuf(unreg.buf_id);
                    } else if (hdr.type == kTypePresentLayers &&
                               hdr.payload_len == sizeof(ShwcPresentLayers)) {
                        ShwcPresentLayers pkt{};
                        memcpy(&pkt, payload, sizeof(pkt));
                        rx.DiscardFds(hdr.fd_count);
                        rx.ConsumeBytes(total);
                        HandlePresentLayers(sid, gen, session_sc, pkt);
                    } else if (hdr.type == kTypeCursorUpdate &&
                               hdr.payload_len == sizeof(ShwcCursorUpdate)) {
                        ShwcCursorUpdate pkt{};
                        memcpy(&pkt, payload, sizeof(pkt));
                        int fence_fd = (hdr.fd_count > 0) ? rx.PopFd() : -1;
                        if (hdr.fd_count > 1) {
                            rx.DiscardFds(hdr.fd_count - 1);
                        }
                        rx.ConsumeBytes(total);
                        HandleCursorUpdate(sid, session_sc, session_cursor_sc, pkt, fence_fd);
                    } else if (hdr.type == kTypeSetNightLight &&
                               hdr.payload_len == sizeof(ShwcSetNightLight)) {
                        ShwcSetNightLight pkt{};
                        memcpy(&pkt, payload, sizeof(pkt));
                        rx.DiscardFds(hdr.fd_count);
                        rx.ConsumeBytes(total);
                        HandleSetNightLight(pkt);
                    } else if (hdr.type == kTypeClipboardNotify) {
                        rx.DiscardFds(hdr.fd_count);
                        std::vector<uint8_t> clip(payload, payload + hdr.payload_len);
                        rx.ConsumeBytes(total);
                        NotifyClipboardJava(clip.data(), clip.size());
                    } else {
                        rx.DiscardFds(hdr.fd_count);
                        rx.ConsumeBytes(total);
                    }
                }
                if (!proto_ok) {
                    break;
                }
                if (!rx.PollAndRecv(fd, quit_eventfd_)) {
                    break;
                }
            }
            rx.Clear();
            ClearDirectBuffers();
            ClearNightLightIfActive();
            {
                std::shared_ptr<SurfaceControlHolder> holder;
                ASurfaceControl* hide_cursor = nullptr;
                {
                    std::lock_guard<std::mutex> lk(surface_mutex_);
                    if (sc_holder_ && sc_holder_->cursor_sc && sc_holder_->cursor_visible) {
                        holder = sc_holder_;
                        hide_cursor = sc_holder_->cursor_sc;
                        sc_holder_->cursor_visible = false;
                    }
                }
                if (holder && hide_cursor) {
                    ASurfaceTransaction* tx = ASurfaceTransaction_create();
                    ASurfaceTransaction_setVisibility(tx, hide_cursor,
                                                      ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                    ASurfaceTransaction_apply(tx);
                    ASurfaceTransaction_delete(tx);
                }
            }

            display_connected_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(display_fd_mutex_);
                if (display_fd_.load(std::memory_order_acquire) == fd) {
                    display_fd_.store(-1, std::memory_order_release);
                }
            }
            shutdown(fd, SHUT_RDWR);
            {
                // Drain any in-flight SendDisplayPacket before closing fd.
                std::lock_guard<std::mutex> send_lk(display_send_mutex_);
            }
            close(fd);

            const bool reconfig_reconnect =
                    immediate_reconnect_.exchange(false, std::memory_order_acq_rel) ||
                    (config_gen_.load(std::memory_order_acquire) != gen);
            if (reconfig_reconnect && running_.load(std::memory_order_acquire)) {
                ALOGI("Reconnecting display.sock immediately for updated display config");
                fail_streak = 0;
                backoff_ms = kMinBackoffMs;
                continue;
            }

            const uint64_t elapsed_ns = MonotonicNowNs() - connected_ns;
            const bool healthy = elapsed_ns >= kHealthySessionNs;
            if (healthy) {
                fail_streak = 0;
            } else {
                fail_streak++;
            }
            if (healthy || fail_streak == 1 || (fail_streak % 10) == 0) {
                ALOGI("Disconnected from display.sock (session=%llums, streak=%u)",
                      static_cast<unsigned long long>(elapsed_ns / 1000000ULL), fail_streak);
            }
            if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, healthy)) {
                break;
            }
        }
    }

    bool SendMuxGrabState() {
        int fd = -1;
        {
            std::lock_guard<std::mutex> lk(input_fd_mutex_);
            fd = input_fd_;
        }
        if (fd < 0) {
            return false;
        }
        MuxControlMsg msg{};
        msg.grab_enable = grab_enabled_.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> send_lk(input_send_mutex_);
        std::lock_guard<std::mutex> fd_lk(input_fd_mutex_);
        if (input_fd_ < 0 || input_fd_ != fd) {
            return false;
        }
        return SendAllMsg(fd, &msg, sizeof(msg), nullptr, 0, nullptr, 0);
    }

    void InputMuxLoop() {
        ConfigureThreadPriority("HwcInputMux", -16);
        RegisterThreadTid(input_tid_, GetCurrentTid());

        constexpr int kMinBackoffMs = 200;
        constexpr int kMaxBackoffMs = 2000;
        constexpr uint64_t kHealthySessionNs = 2000000000ULL;
        int backoff_ms = kMinBackoffMs;
        uint32_t fail_streak = 0;

        while (running_.load(std::memory_order_acquire)) {
            int fd = ConnectUnixSocket(input_sock_path_);
            if (fd < 0) {
                if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }

            uint8_t role = 'A';
            MuxControlMsg init_ctrl{};
            init_ctrl.grab_enable = grab_enabled_.load(std::memory_order_acquire);
            if (!SendAllMsg(fd, &role, 1, &init_ctrl, sizeof(init_ctrl), nullptr, 0)) {
                fail_streak++;
                close(fd);
                if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }
            const uint64_t connected_ns = MonotonicNowNs();
            if (fail_streak == 0 || (fail_streak % 10) == 0) {
                ALOGI("Connected to input.sock as 'A' (grab=%u)", init_ctrl.grab_enable);
            }

            {
                std::lock_guard<std::mutex> lk(input_fd_mutex_);
                input_fd_ = fd;
            }
            input_connected_.store(true, std::memory_order_release);
            if (grab_enabled_.load(std::memory_order_acquire) != init_ctrl.grab_enable) {
                SendMuxGrabState();
            }
            SyncInputGrabNotification();

            while (running_.load(std::memory_order_acquire)) {
                MuxHotkeyEvent ev{};
                std::vector<int> unused_fds;
                if (!RecvExactWithFds(fd, quit_eventfd_, &ev, sizeof(ev), unused_fds)) {
                    CloseFds(unused_fds);
                    break;
                }
                CloseFds(unused_fds);
                if (ev.hotkey_id != 0) {
                    NotifyHotkeyJava(ev.hotkey_id);
                }
            }

            input_connected_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(input_fd_mutex_);
                if (input_fd_ == fd) {
                    input_fd_ = -1;
                }
            }
            SyncInputGrabNotification();
            close(fd);
            const uint64_t elapsed_ns = MonotonicNowNs() - connected_ns;
            const bool healthy = elapsed_ns >= kHealthySessionNs;
            if (healthy) {
                fail_streak = 0;
            } else {
                fail_streak++;
            }
            if (!WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, healthy)) {
                break;
            }
        }
    }

    static void OnRefreshRateChanged(int64_t vsync_period_ns, void* data) {
        auto* self = static_cast<HwcClient*>(data);
        if (self && self->vsync_shm_ && vsync_period_ns > 0 &&
            self->allow_fps_vote_.load(std::memory_order_acquire)) {
            const uint64_t hw_period = static_cast<uint64_t>(vsync_period_ns);
            const uint64_t prev_hw =
                    self->hw_vsync_period_ns_.exchange(hw_period, std::memory_order_acq_rel);
            const uint64_t eff_period =
                    std::max<uint64_t>(hw_period, self->GetDesiredPacePeriodNs());
            self->vsync_shm_->period_ns.store(eff_period, std::memory_order_release);
            if (prev_hw != hw_period) {
                self->WakeLooper();
            }
        }
    }

    static void OnChoreographerVsync(const AChoreographerFrameCallbackData* callback_data,
                                     void* data) {
        auto* self = static_cast<HwcClient*>(data);
        if (!self || !callback_data) return;
        const int64_t frame_time_ns =
                AChoreographerFrameCallbackData_getFrameTimeNanos(callback_data);
        self->HandleChoreographerTick(frame_time_ns);
    }

    void EmitVsyncTick(uint64_t frame_time_ns) {
        if (vsync_shm_) {
            vsync_shm_->frame_time_ns.store(frame_time_ns, std::memory_order_release);
            vsync_shm_->seq.fetch_add(1, std::memory_order_acq_rel);
        }
        last_vsync_ns_.store(frame_time_ns, std::memory_order_release);
        if (vsync_eventfd_ >= 0) {
            uint64_t one = 1;
            ssize_t ignored = write(vsync_eventfd_, &one, sizeof(one));
            (void)ignored;
        }
    }

    void HandleChoreographerTick(int64_t frame_time_ns) {
        if (!running_.load(std::memory_order_acquire) ||
            !allow_fps_vote_.load(std::memory_order_acquire)) {
            choreo_armed_.store(false, std::memory_order_release);
            return;
        }
        const uint64_t now = MonotonicNowNs();
        const uint64_t ts = (frame_time_ns > 0 && static_cast<uint64_t>(frame_time_ns) <= now)
                                    ? static_cast<uint64_t>(frame_time_ns)
                                    : now;
        const bool vis =
                (vsync_shm_ && vsync_shm_->display_visible.load(std::memory_order_acquire) != 0);
        if (vis) {
            UpdateAdaptiveInputState(now);
            const uint64_t target_period = GetDesiredPacePeriodNs();
            const bool throttled = IsAdaptiveThrottled();
            bool emit = true;
            if (throttled) {
                if (vsync_shm_) {
                    const uint64_t cur_p = vsync_shm_->period_ns.load(std::memory_order_acquire);
                    if (cur_p < target_period) {
                        vsync_shm_->period_ns.store(target_period, std::memory_order_release);
                    }
                }
                const uint64_t gate_min =
                        (target_period > 2500000ULL) ? (target_period - 2500000ULL)
                                                     : kAdaptiveLowGateMinNs;
                const uint64_t last_v = last_vsync_ns_.load(std::memory_order_acquire);
                if (last_v > 0 && ts > last_v && (ts - last_v) < gate_min) {
                    emit = false;
                }
            }
            if (emit) {
                EmitVsyncTick(ts);
            }
        }

        const uint64_t last_act = last_activity_ns_.load(std::memory_order_acquire);
        const uint64_t idle_ns = (now > last_act) ? (now - last_act) : 0ULL;
        if (vis && display_connected_.load(std::memory_order_acquire) &&
            idle_ns <= kVsyncIdlePauseNs) {
            if (ShouldUseDirectChoreographer()) {
                AChoreographer_postVsyncCallback(choreographer_, &HwcClient::OnChoreographerVsync,
                                                 this);
            } else {
                // Hardware Display 0 VSync is faster than target pacing (e.g. 144Hz while target
                // is 60Hz/30Hz): stop requesting AChoreographer callbacks immediately and hand off
                // to our software timerfd so neither HwcChoreo nor SF EventThread spins at 144Hz.
                choreo_armed_.store(false, std::memory_order_release);
                if (ext_vsync_timerfd_ >= 0 && !ext_timer_armed_.exchange(true)) {
                    const uint64_t paced_period = GetDesiredPacePeriodNs();
                    if (vsync_shm_) {
                        vsync_shm_->period_ns.store(paced_period, std::memory_order_release);
                    }
                    const uint64_t last_v = last_vsync_ns_.load(std::memory_order_acquire);
                    if (last_v > 0 && last_v + paced_period > now + 500000ULL &&
                        last_v + paced_period <= now + paced_period + 500000ULL) {
                        next_ext_vsync_ns_ = last_v + paced_period;
                    } else {
                        next_ext_vsync_ns_ = ComputeNextExtVsyncNs(now, paced_period, GetPeakPeriodNs());
                    }
                    ArmExtVsyncTimerAbs(next_ext_vsync_ns_);
                }
            }
        } else {
            choreo_armed_.store(false, std::memory_order_release);
        }
    }

    void DisarmExtVsyncTimer() {
        if (ext_vsync_timerfd_ >= 0) {
            struct itimerspec its {};
            timerfd_settime(ext_vsync_timerfd_, 0, &its, nullptr);
        }
        next_ext_vsync_ns_ = 0;
        ext_timer_armed_.store(false, std::memory_order_release);
    }

    void ArmExtVsyncTimerAbs(uint64_t target_ns) {
        if (ext_vsync_timerfd_ < 0 || target_ns == 0) {
            return;
        }
        struct itimerspec its {};
        its.it_value.tv_sec = static_cast<time_t>(target_ns / 1000000000ULL);
        its.it_value.tv_nsec = static_cast<long>(target_ns % 1000000000ULL);
        timerfd_settime(ext_vsync_timerfd_, TFD_TIMER_ABSTIME, &its, nullptr);
    }

    uint64_t ComputeNextExtVsyncNs(uint64_t now, uint64_t paced_period_ns, uint64_t hw_period_ns) {
        uint64_t next = next_ext_vsync_ns_;
        if (next == 0 || next + paced_period_ns * 2ULL < now) {
            next = now + paced_period_ns;
        } else {
            while (next <= now + 500000ULL) {
                next += paced_period_ns;
            }
        }
        // Gentle PLL phase-lock to SurfaceFlinger's real external-display physical VSync latch:
        // align modulo hw_period_ns so 60Hz/30Hz ticks stay locked 1:2 / 1:4 to 120Hz DP with
        // zero drift or pulldown judder, waking KWin ~45% of a physical frame period before latch.
        if (!allow_fps_vote_.load(std::memory_order_acquire)) {
            const uint64_t latch_ns = ext_latch_time_ns_.load(std::memory_order_acquire);
            const uint64_t lock_period =
                    (hw_period_ns >= 4000000ULL) ? hw_period_ns : paced_period_ns;
            if (latch_ns > 0 && now > latch_ns && (now - latch_ns) < 2000000000ULL) {
                const uint64_t lead_ns = (lock_period * 45ULL) / 100ULL;
                const uint64_t phase_origin =
                        (latch_ns > lead_ns) ? (latch_ns - lead_ns) : latch_ns;
                if (next > phase_origin) {
                    int64_t diff = static_cast<int64_t>((next - phase_origin) % lock_period);
                    if (diff > static_cast<int64_t>(lock_period / 2ULL)) {
                        diff -= static_cast<int64_t>(lock_period);
                    }
                    const int64_t adjust = std::clamp<int64_t>(-diff / 6, -250000LL, 250000LL);
                    next = static_cast<uint64_t>(static_cast<int64_t>(next) + adjust);
                    if (next <= now + 500000ULL) {
                        next += paced_period_ns;
                    }
                }
            }
        }
        return next;
    }

    static int OnExtVsyncTimerEvent(int fd, int events, void* data) {
        uint64_t expirations = 0;
        while (read(fd, &expirations, sizeof(expirations)) > 0) {
        }
        auto* self = static_cast<HwcClient*>(data);
        if (self && (events & ALOOPER_EVENT_INPUT)) {
            self->HandleExtVsyncTick();
        }
        return 1;
    }

    void HandleExtVsyncTick() {
        const bool vis =
                (vsync_shm_ && vsync_shm_->display_visible.load(std::memory_order_acquire) != 0);
        const uint64_t now = MonotonicNowNs();
        const uint64_t last_act = last_activity_ns_.load(std::memory_order_acquire);
        const uint64_t idle_ns = (now > last_act) ? (now - last_act) : 0ULL;
        if (!running_.load(std::memory_order_acquire) || !vis ||
            !display_connected_.load(std::memory_order_acquire) || idle_ns > kVsyncIdlePauseNs) {
            DisarmExtVsyncTimer();
            return;
        }
        UpdateAdaptiveInputState(now);
        if (ShouldUseDirectChoreographer()) {
            DisarmExtVsyncTimer();
            EmitVsyncTick(now);
            if (choreographer_ && !choreo_armed_.exchange(true)) {
                AChoreographer_postVsyncCallback(choreographer_, &HwcClient::OnChoreographerVsync,
                                                 this);
            }
            return;
        }
        const uint64_t hw_period = GetPeakPeriodNs();
        const uint64_t paced_period = GetDesiredPacePeriodNs();
        if (vsync_shm_) {
            vsync_shm_->period_ns.store(paced_period, std::memory_order_release);
        }
        EmitVsyncTick(now);
        next_ext_vsync_ns_ = ComputeNextExtVsyncNs(now, paced_period, hw_period);
        ArmExtVsyncTimerAbs(next_ext_vsync_ns_);
    }

    void ChoreographerLoop() {
        ConfigureThreadPriority("HwcChoreo", -16);
        RegisterThreadTid(choreo_tid_, GetCurrentTid());

        ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
        {
            std::lock_guard<std::mutex> lk(looper_mutex_);
            looper_ = looper;
        }
        if (looper && wake_sock_fd_ >= 0) {
            ALooper_addFd(looper, wake_sock_fd_, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT,
                          &HwcClient::OnWakeSocketEvent, this);
        }
        if (looper && ext_vsync_timerfd_ >= 0) {
            ALooper_addFd(looper, ext_vsync_timerfd_, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT,
                          &HwcClient::OnExtVsyncTimerEvent, this);
        }
        choreographer_ = AChoreographer_getInstance();
        if (choreographer_) {
            AChoreographer_registerRefreshRateCallback(choreographer_,
                                                       &HwcClient::OnRefreshRateChanged, this);
        }

        while (running_.load(std::memory_order_acquire)) {
            const bool vis = (vsync_shm_ &&
                              vsync_shm_->display_visible.load(std::memory_order_acquire) != 0);
            const uint64_t now = MonotonicNowNs();
            const uint64_t last_act = last_activity_ns_.load(std::memory_order_acquire);
            const uint64_t idle_ns = (now > last_act) ? (now - last_act) : 0ULL;
            const bool active =
                    vis && display_connected_.load(std::memory_order_acquire) &&
                    idle_ns <= kVsyncIdlePauseNs;
            if (active) {
                UpdateAdaptiveInputState(now);
                const bool use_direct_choreo = ShouldUseDirectChoreographer();
                if (use_direct_choreo) {
                    if (ext_timer_armed_.load(std::memory_order_acquire)) {
                        DisarmExtVsyncTimer();
                    }
                    if (choreographer_ && !choreo_armed_.exchange(true)) {
                        AChoreographer_postVsyncCallback(choreographer_,
                                                         &HwcClient::OnChoreographerVsync, this);
                    }
                } else if (!choreo_armed_.load(std::memory_order_acquire)) {
                    const uint64_t hw_period = GetPeakPeriodNs();
                    const uint64_t paced_period = GetDesiredPacePeriodNs();
                    if (!ext_timer_armed_.exchange(true)) {
                        ext_vsync_resched_.store(false, std::memory_order_release);
                        if (vsync_shm_) {
                            vsync_shm_->period_ns.store(paced_period, std::memory_order_release);
                        }
                        next_ext_vsync_ns_ = ComputeNextExtVsyncNs(now, paced_period, hw_period);
                        ArmExtVsyncTimerAbs(next_ext_vsync_ns_);
                    } else if (ext_vsync_resched_.exchange(false, std::memory_order_acq_rel)) {
                        // Input or video start sped up pacing -> pull timer deadline in so
                        // 60Hz/120Hz resumes within 1 frame without touching physical DP mode.
                        if (next_ext_vsync_ns_ > now + paced_period + 500000ULL) {
                            uint64_t snapped = now + paced_period;
                            if (!allow_fps_vote_.load(std::memory_order_acquire) &&
                                next_ext_vsync_ns_ > hw_period) {
                                snapped = std::min(snapped, next_ext_vsync_ns_ - hw_period);
                            }
                            if (snapped <= now + 500000ULL) {
                                snapped = now + 500000ULL;
                            }
                            next_ext_vsync_ns_ = snapped;
                            ArmExtVsyncTimerAbs(next_ext_vsync_ns_);
                        }
                    }
                }
            } else if (ext_timer_armed_.load(std::memory_order_acquire)) {
                DisarmExtVsyncTimer();
            }

            if (idle_ns >= kFrameRateVoteDropNs) {
                DropFrameRateVoteIfIdle();
            }

            int timeout_ms = -1;
            if (IsVsyncArmed()) {
                timeout_ms = 250;
            } else {
                bool need_idle_timer = !adpf_power_efficient_.load(std::memory_order_acquire);
                if (!need_idle_timer) {
                    std::lock_guard<std::mutex> lk(surface_mutex_);
                    need_idle_timer =
                            (sc_holder_ && sc_holder_->sc && sc_holder_->voted_fps > 0.0f);
                }
                if (need_idle_timer && idle_ns < kFrameRateVoteDropNs) {
                    uint64_t rem_ms = (kFrameRateVoteDropNs - idle_ns) / 1000000ULL + 10ULL;
                    timeout_ms = static_cast<int>(std::min<uint64_t>(rem_ms, 1000ULL));
                }
            }

            ALooper_pollOnce(timeout_ms, nullptr, nullptr, nullptr);
        }

        DisarmExtVsyncTimer();
        if (looper && ext_vsync_timerfd_ >= 0) {
            ALooper_removeFd(looper, ext_vsync_timerfd_);
        }
        if (looper && wake_sock_fd_ >= 0) {
            ALooper_removeFd(looper, wake_sock_fd_);
        }
        if (choreographer_) {
            AChoreographer_unregisterRefreshRateCallback(choreographer_,
                                                         &HwcClient::OnRefreshRateChanged, this);
            choreographer_ = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(looper_mutex_);
            looper_ = nullptr;
        }
    }

    JavaVM* jvm_ = nullptr;
    jobject callback_ref_ = nullptr;
    jmethodID on_clip_mid_ = nullptr;
    jmethodID on_hotkey_mid_ = nullptr;
    jmethodID on_display_connected_mid_ = nullptr;
    jmethodID on_input_grab_changed_mid_ = nullptr;
    std::string display_sock_path_;
    std::string input_sock_path_;
    std::string wake_sock_path_;
    std::string sysctrl_app_sock_path_;

    int quit_eventfd_ = -1;
    int vsync_shm_fd_ = -1;
    int vsync_eventfd_ = -1;
    int ext_vsync_timerfd_ = -1;
    int wake_sock_fd_ = -1;
    std::mutex perf_sock_mutex_;
    int perf_sock_fd_ = -1;
    std::atomic<uint64_t> last_perf_burst_ping_ns_{0};
    ShwcVsyncShm* vsync_shm_ = nullptr;
    uint64_t next_ext_vsync_ns_ = 0;

    std::mutex config_mutex_;
    DisplayConfig desired_cfg_{};
    std::atomic<uint64_t> config_gen_{0};
    std::atomic<bool> immediate_reconnect_{false};
    std::atomic<bool> allow_fps_vote_{true};
    std::atomic<uint32_t> target_refresh_mhz_{kDefaultRefreshMhz};
    std::atomic<uint64_t> hw_vsync_period_ns_{kDefaultPeriodNs};
    std::atomic<uint8_t> adaptive_tier_{0};
    std::atomic<bool> ext_vsync_resched_{false};
    std::atomic<uint64_t> last_input_ns_{0};
    std::atomic<uint64_t> last_present_ns_{0};
    std::atomic<uint64_t> low_rate_since_ns_{0};
    std::atomic<uint32_t> measured_present_fps_x10_{0};
    std::atomic<uint64_t> present_reset_gen_{0};
    uint64_t display_present_reset_gen_ = 0;
    uint64_t display_present_window_start_ns_ = 0;
    uint32_t display_present_window_frames_ = 0;
    std::atomic<uint64_t> next_direct_handle_id_{1};
    std::unordered_map<uint32_t, std::shared_ptr<DirectBufHolder>> direct_bufs_;
    std::unordered_map<DirectTemplateKey, AHardwareBuffer*, DirectTemplateKeyHash>
            direct_templates_;
    std::shared_ptr<BufferReleasePool> release_pool_;
    std::shared_ptr<Swapchain> active_swapchain_;
    std::shared_ptr<CursorSwapchain> active_cursor_swapchain_;
    std::atomic<bool> night_light_active_{false};

    std::atomic<bool> running_{false};
    std::atomic<bool> visible_{false};
    std::atomic<bool> display_connected_{false};
    std::atomic<bool> input_connected_{false};
    std::atomic<bool> choreo_armed_{false};
    std::atomic<bool> ext_timer_armed_{false};
    std::atomic<bool> fps_vote_dropped_{false};
    std::atomic<uint8_t> grab_enabled_{0};
    std::atomic<bool> last_notified_input_grab_{false};
    std::atomic<uint64_t> last_activity_ns_{0};
    std::atomic<uint64_t> last_vsync_ns_{0};
    std::atomic<uint64_t> ext_latch_time_ns_{0};
    std::atomic<uint64_t> ext_pll_frame_counter_{0};
    std::atomic<uint64_t> current_session_id_{0};

    std::atomic<pid_t> choreo_tid_{0};
    std::atomic<pid_t> display_tid_{0};
    std::atomic<pid_t> input_tid_{0};

    std::atomic<bool> adpf_power_efficient_{true};

    std::mutex input_grab_notify_mutex_;

    std::mutex surface_mutex_;
    std::shared_ptr<SurfaceControlHolder> sc_holder_;

    std::mutex display_fd_mutex_;
    std::mutex display_send_mutex_;
    std::atomic<int> display_fd_{-1};

    std::mutex input_fd_mutex_;
    std::mutex input_send_mutex_;
    int input_fd_ = -1;

    std::mutex looper_mutex_;
    ALooper* looper_ = nullptr;
    AChoreographer* choreographer_ = nullptr;

    std::thread choreo_thread_;
    std::thread display_thread_;
    std::thread input_thread_;
};

struct HwcJniHandle {
    std::shared_ptr<HwcClient> client;
};

std::shared_ptr<HwcClient> FromHandle(jlong handle) {
    if (handle == 0) return nullptr;
    return reinterpret_cast<HwcJniHandle*>(handle)->client;
}

std::string JStringToStd(JNIEnv* env, jstring str) {
    if (!str) return {};
    const char* chars = env->GetStringUTFChars(str, nullptr);
    if (!chars) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(str, chars);
    return out;
}

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeCreate(
        JNIEnv* env, jobject /* clazz */, jobject callback_obj, jstring display_sock_path,
        jstring input_sock_path, jint width, jint height, jint refresh_mhz, jint scale_x1000,
        jboolean allow_fps_vote) {
    JavaVM* jvm = nullptr;
    if (env->GetJavaVM(&jvm) != JNI_OK || !jvm || !callback_obj) {
        return 0;
    }
    jclass cls = env->GetObjectClass(callback_obj);
    jmethodID on_clip = env->GetMethodID(cls, "onNativeClipboardNotify", "([B)V");
    jmethodID on_hotkey = env->GetMethodID(cls, "onNativeHotkey", "(I)V");
    jmethodID on_disp_conn = env->GetMethodID(cls, "onNativeDisplayConnected", "()V");
    jmethodID on_grab_changed = env->GetMethodID(cls, "onNativeInputGrabChanged", "(Z)V");
    env->DeleteLocalRef(cls);
    if (!on_clip || !on_hotkey || !on_disp_conn || !on_grab_changed) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return 0;
    }
    jobject global_ref = env->NewGlobalRef(callback_obj);
    if (!global_ref) {
        return 0;
    }

    DisplayConfig init_cfg = NormalizeDisplayConfig(width, height, refresh_mhz, scale_x1000,
                                                    allow_fps_vote == JNI_TRUE);
    auto client = std::make_shared<HwcClient>(jvm, global_ref, on_clip, on_hotkey, on_disp_conn,
                                              on_grab_changed,
                                              JStringToStd(env, display_sock_path),
                                              JStringToStd(env, input_sock_path), init_cfg);
    if (!client->InitResources()) {
        return 0;
    }
    return reinterpret_cast<jlong>(new HwcJniHandle{std::move(client)});
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeConfigureDisplay(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jint width, jint height,
        jint refresh_mhz, jint scale_x1000, jboolean allow_fps_vote) {
    if (auto c = FromHandle(handle)) {
        c->ConfigureDisplay(width, height, refresh_mhz, scale_x1000, allow_fps_vote == JNI_TRUE);
    }
}

JNIEXPORT jboolean JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeIsInputGrabActive(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (auto c = FromHandle(handle)) {
        return c->IsInputGrabActive() ? JNI_TRUE : JNI_FALSE;
    }
    return JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeStart(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (auto c = FromHandle(handle)) {
        c->Start();
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeStop(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (auto c = FromHandle(handle)) {
        c->Stop();
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeDestroy(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (handle == 0) return;
    auto* holder = reinterpret_cast<HwcJniHandle*>(handle);
    if (holder->client) {
        holder->client->Stop();
    }
    delete holder;
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSetSurface(
        JNIEnv* env, jobject /* clazz */, jlong handle, jobject surface, jint width,
        jint height) {
    if (auto c = FromHandle(handle)) {
        c->SetSurface(env, surface, width, height);
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeUpdateSurfaceSize(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jint width, jint height) {
    if (auto c = FromHandle(handle)) {
        c->UpdateSurfaceSize(width, height);
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSetVisible(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jboolean visible) {
    if (auto c = FromHandle(handle)) {
        c->SetVisible(visible == JNI_TRUE);
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeWakeVsync(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (auto c = FromHandle(handle)) {
        c->WakeVsync();
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSetShortcutGrabEnabled(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jboolean enabled) {
    if (auto c = FromHandle(handle)) {
        c->SetShortcutGrabEnabled(enabled == JNI_TRUE);
    }
}

JNIEXPORT jboolean JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSendTouchEvent(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jint action, jint pointer_id,
        jfloat x_norm, jfloat y_norm, jlong time_ns) {
    if (auto c = FromHandle(handle)) {
        return c->SendTouchEvent(static_cast<uint32_t>(action), pointer_id, x_norm, y_norm,
                                 static_cast<uint64_t>(time_ns))
                       ? JNI_TRUE
                       : JNI_FALSE;
    }
    return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSendClipboardSet(
        JNIEnv* env, jobject /* clazz */, jlong handle, jbyteArray utf8_bytes) {
    auto c = FromHandle(handle);
    if (!c || !utf8_bytes) return JNI_FALSE;
    jsize len = env->GetArrayLength(utf8_bytes);
    if (len < 0) return JNI_FALSE;
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    if (len > 0) {
        env->GetByteArrayRegion(utf8_bytes, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    }
    return c->SendClipboardSet(buf.data(), buf.size()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSendImeCommit(
        JNIEnv* env, jobject /* clazz */, jlong handle, jbyteArray utf8_bytes) {
    auto c = FromHandle(handle);
    if (!c || !utf8_bytes) return JNI_FALSE;
    jsize len = env->GetArrayLength(utf8_bytes);
    if (len <= 0) return JNI_FALSE;
    std::vector<uint8_t> buf(static_cast<size_t>(len));
    env->GetByteArrayRegion(utf8_bytes, 0, len, reinterpret_cast<jbyte*>(buf.data()));
    return c->SendImeCommit(buf.data(), buf.size()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL
Java_com_android_virtualization_terminal_LocalLinuxHwcClient_nativeSendUnlockedKeyMouse(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle, jint kind, jint code_or_btn,
        jint state, jfloat x_norm, jfloat y_norm, jfloat axis_v, jfloat axis_h) {
    if (auto c = FromHandle(handle)) {
        return c->SendUnlockedKeyMouse(static_cast<uint32_t>(kind), code_or_btn, state, x_norm,
                                       y_norm, axis_v, axis_h)
                       ? JNI_TRUE
                       : JNI_FALSE;
    }
    return JNI_FALSE;
}

}  // extern "C"
