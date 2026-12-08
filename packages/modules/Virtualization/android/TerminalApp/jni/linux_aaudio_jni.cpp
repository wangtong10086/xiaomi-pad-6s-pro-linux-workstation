#define LOG_TAG "LinuxAAudioJni"

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <android/sharedmem.h>
#include <jni.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr uint32_t kSaudMagic = 0x53415544u;  // 'SAUD'
constexpr uint32_t kSampleRate = 48000;
constexpr uint32_t kChannels = 2;
constexpr uint32_t kCapacityFrames = 8192;
constexpr size_t kHeaderBytes = 4096;
constexpr size_t kRingBytes = kCapacityFrames * kChannels * sizeof(float);  // 65536
constexpr size_t kTotalShmBytes = kHeaderBytes + kRingBytes;              // 69632
constexpr uint64_t kMaxStartLeadFrames = 1536;
constexpr uint64_t kTargetStartLeadFrames = 768;
constexpr uint64_t kMaxSteadyLeadFrames = 2560;
constexpr uint64_t kTrimSteadyLeadFrames = 1024;

struct ShwcAudioRingHeader {
    uint32_t magic;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    std::atomic<uint64_t> write_pos;
    std::atomic<uint64_t> read_pos;
    std::atomic<uint32_t> active;
};
static_assert(sizeof(ShwcAudioRingHeader) <= kHeaderBytes, "Header exceeds 4096 bytes");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "64-bit atomic must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "32-bit atomic must be lock-free");

int ConnectUnixSocket(const std::string& path) {
    if (path.empty() || path.size() >= sizeof(sockaddr_un::sun_path)) {
        errno = EINVAL;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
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

bool SendShmFd(int sock_fd, int shm_fd) {
    uint8_t byte = 0;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    char cmsg_buf[CMSG_SPACE(sizeof(int))] = {};
    struct msghdr msg {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);

    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &shm_fd, sizeof(int));

    ssize_t n = -1;
    do {
        n = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == 1;
}

class AAudioBridgeClient {
public:
    explicit AAudioBridgeClient(std::string sock_path) : sock_path_(std::move(sock_path)) {}

    ~AAudioBridgeClient() {
        Stop();
        CloseStream();
        if (shm_base_ != nullptr && shm_base_ != MAP_FAILED) {
            munmap(shm_base_, kTotalShmBytes);
            shm_base_ = nullptr;
            hdr_ = nullptr;
            ring_ = nullptr;
        }
        if (shm_fd_ >= 0) {
            close(shm_fd_);
            shm_fd_ = -1;
        }
        if (quit_eventfd_ >= 0) {
            close(quit_eventfd_);
            quit_eventfd_ = -1;
        }
        if (reopen_eventfd_ >= 0) {
            close(reopen_eventfd_);
            reopen_eventfd_ = -1;
        }
    }

    bool Init() {
        quit_eventfd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        reopen_eventfd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (quit_eventfd_ < 0 || reopen_eventfd_ < 0) {
            ALOGE("eventfd failed: %s", strerror(errno));
            return false;
        }

        shm_fd_ = ASharedMemory_create("sheng_aaudio_ring", kTotalShmBytes);
        if (shm_fd_ < 0) {
            ALOGE("ASharedMemory_create(sheng_aaudio_ring) failed");
            return false;
        }
        void* mapped = mmap(nullptr, kTotalShmBytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                            shm_fd_, 0);
        if (mapped == MAP_FAILED) {
            ALOGE("mmap(sheng_aaudio_ring) failed: %s", strerror(errno));
            return false;
        }
        memset(mapped, 0, kTotalShmBytes);
        shm_base_ = static_cast<uint8_t*>(mapped);
        hdr_ = new (shm_base_) ShwcAudioRingHeader();
        hdr_->magic = kSaudMagic;
        hdr_->sample_rate = kSampleRate;
        hdr_->channels = kChannels;
        hdr_->capacity_frames = kCapacityFrames;
        hdr_->write_pos.store(0, std::memory_order_relaxed);
        hdr_->read_pos.store(0, std::memory_order_relaxed);
        hdr_->active.store(0, std::memory_order_release);
        ring_ = reinterpret_cast<float*>(shm_base_ + kHeaderBytes);
        return true;
    }

    void Start() {
        if (running_.exchange(true)) {
            return;
        }
        uint64_t val = 0;
        while (read(quit_eventfd_, &val, sizeof(val)) > 0) {
        }
        while (read(reopen_eventfd_, &val, sizeof(val)) > 0) {
        }
        worker_ = std::thread(&AAudioBridgeClient::RunLoop, this);
    }

    void Stop() {
        if (!running_.exchange(false)) {
            return;
        }
        playback_enabled_.store(false, std::memory_order_release);
        uint64_t one = 1;
        if (quit_eventfd_ >= 0) {
            ssize_t ignored = write(quit_eventfd_, &one, sizeof(one));
            (void)ignored;
        }
        {
            std::lock_guard<std::mutex> lk(sock_mutex_);
            if (sock_fd_ >= 0) {
                shutdown(sock_fd_, SHUT_RDWR);
            }
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        CloseStream();
    }

private:
    static aaudio_data_callback_result_t DataCallback(AAudioStream* /* stream */, void* user_data,
                                                      void* audio_data, int32_t num_frames) {
        auto* self = static_cast<AAudioBridgeClient*>(user_data);
        return self->OnData(static_cast<float*>(audio_data), num_frames);
    }

    static void ErrorCallback(AAudioStream* /* stream */, void* user_data,
                              aaudio_result_t error) {
        auto* self = static_cast<AAudioBridgeClient*>(user_data);
        ALOGW("AAudio error callback: %s (%d)", AAudio_convertResultToText(error), error);
        self->reopen_needed_.store(true, std::memory_order_release);
        if (self->reopen_eventfd_ >= 0) {
            uint64_t one = 1;
            ssize_t ignored = write(self->reopen_eventfd_, &one, sizeof(one));
            (void)ignored;
        }
    }

    aaudio_data_callback_result_t OnData(float* out, int32_t num_frames) {
        if (num_frames <= 0) {
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }
        const size_t total_samples = static_cast<size_t>(num_frames) * kChannels;
        if (!playback_enabled_.load(std::memory_order_acquire) || !hdr_ || !ring_) {
            memset(out, 0, total_samples * sizeof(float));
            return AAUDIO_CALLBACK_RESULT_CONTINUE;
        }

        uint64_t w = hdr_->write_pos.load(std::memory_order_acquire);
        uint64_t r = hdr_->read_pos.load(std::memory_order_relaxed);

        // Guard against corrupt, overflowing, or drifted ring backlog without locking.
        if (r > w) {
            r = w;
        } else if (w - r > kMaxSteadyLeadFrames) {
            r = w - kTrimSteadyLeadFrames;
        }

        uint64_t avail = w - r;
        uint32_t to_copy = static_cast<uint32_t>(
                std::min<uint64_t>(avail, static_cast<uint64_t>(num_frames)));

        if (to_copy > 0) {
            uint32_t idx = static_cast<uint32_t>(r % kCapacityFrames);
            uint32_t first_frames = std::min<uint32_t>(to_copy, kCapacityFrames - idx);
            memcpy(out, ring_ + static_cast<size_t>(idx) * kChannels,
                   static_cast<size_t>(first_frames) * kChannels * sizeof(float));
            uint32_t second_frames = to_copy - first_frames;
            if (second_frames > 0) {
                memcpy(out + static_cast<size_t>(first_frames) * kChannels, ring_,
                       static_cast<size_t>(second_frames) * kChannels * sizeof(float));
            }
            hdr_->read_pos.store(r + to_copy, std::memory_order_release);
        }

        if (to_copy < static_cast<uint32_t>(num_frames)) {
            size_t tail_frames = static_cast<size_t>(num_frames) - to_copy;
            memset(out + static_cast<size_t>(to_copy) * kChannels, 0,
                   tail_frames * kChannels * sizeof(float));
        }

        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    bool OpenStreamLocked() {
        if (stream_) {
            return true;
        }

        auto try_open = [&](aaudio_sharing_mode_t sharing_mode) -> AAudioStream* {
            AAudioStreamBuilder* builder = nullptr;
            aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
            if (rc != AAUDIO_OK || !builder) {
                ALOGE("AAudio_createStreamBuilder failed: %s", AAudio_convertResultToText(rc));
                return nullptr;
            }
            AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
            AAudioStreamBuilder_setSampleRate(builder, static_cast<int32_t>(kSampleRate));
            AAudioStreamBuilder_setChannelCount(builder, static_cast<int32_t>(kChannels));
            AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
            AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
            AAudioStreamBuilder_setSharingMode(builder, sharing_mode);
            AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
            AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
            AAudioStreamBuilder_setDataCallback(builder, &AAudioBridgeClient::DataCallback, this);
            AAudioStreamBuilder_setErrorCallback(builder, &AAudioBridgeClient::ErrorCallback, this);

            AAudioStream* s = nullptr;
            rc = AAudioStreamBuilder_openStream(builder, &s);
            AAudioStreamBuilder_delete(builder);
            if (rc != AAUDIO_OK || !s) {
                ALOGW("AAudioStreamBuilder_openStream(sharing=%d) failed: %s", sharing_mode,
                      AAudio_convertResultToText(rc));
                return nullptr;
            }
            return s;
        };

        // Prefer EXCLUSIVE (MMAP direct low-latency on SM8550); fallback seamlessly to SHARED.
        AAudioStream* s = try_open(AAUDIO_SHARING_MODE_EXCLUSIVE);
        if (!s) {
            s = try_open(AAUDIO_SHARING_MODE_SHARED);
        }
        if (!s) {
            return false;
        }

        const int32_t burst = AAudioStream_getFramesPerBurst(s);
        const int32_t cap = AAudioStream_getBufferCapacityInFrames(s);
        int32_t actual_buf = AAudioStream_getBufferSizeInFrames(s);
        if (burst > 0 && cap >= burst * 2) {
            const int32_t desired_buf = std::min(burst * 2, cap);
            const aaudio_result_t set_rc = AAudioStream_setBufferSizeInFrames(s, desired_buf);
            if (set_rc > 0) {
                actual_buf = set_rc;
            }
        }

        stream_ = s;
        ALOGI("Opened AAudio LOW_LATENCY stream: rate=%d ch=%d burst=%d buf=%d cap=%d sharing=%d "
              "mmap=%d",
              AAudioStream_getSampleRate(s), AAudioStream_getChannelCount(s), burst, actual_buf,
              cap, AAudioStream_getSharingMode(s), AAudioStream_isMMapUsed(s) ? 1 : 0);
        return true;
    }

    void CloseStream() {
        std::lock_guard<std::mutex> lk(stream_mutex_);
        if (stream_) {
            AAudioStream_requestStop(stream_);
            AAudioStream_close(stream_);
            stream_ = nullptr;
        }
        stream_started_ = false;
    }

    void HandlePlayCommand() {
        if (hdr_) {
            uint64_t w = hdr_->write_pos.load(std::memory_order_acquire);
            uint64_t r = hdr_->read_pos.load(std::memory_order_acquire);
            if (r > w || (w - r) > kMaxStartLeadFrames) {
                uint64_t new_r = (w > kTargetStartLeadFrames) ? (w - kTargetStartLeadFrames) : 0;
                hdr_->read_pos.store(new_r, std::memory_order_release);
            }
        }
        playback_enabled_.store(true, std::memory_order_release);

        std::lock_guard<std::mutex> lk(stream_mutex_);
        if (!stream_ && !OpenStreamLocked()) {
            return;
        }
        if (!stream_started_) {
            aaudio_result_t rc = AAudioStream_requestStart(stream_);
            if (rc == AAUDIO_OK) {
                stream_started_ = true;
            } else {
                ALOGW("AAudioStream_requestStart failed: %s", AAudio_convertResultToText(rc));
            }
        }
    }

    void HandlePauseCommand() {
        playback_enabled_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lk(stream_mutex_);
        if (!stream_) {
            stream_started_ = false;
            return;
        }
        if (AAudioStream_getSharingMode(stream_) == AAUDIO_SHARING_MODE_EXCLUSIVE) {
            // Release exclusive MMAP endpoint cleanly after 2s silence so other Android
            // apps never contend with a paused Linux desktop audio stream.
            AAudioStream_requestStop(stream_);
            AAudioStream_close(stream_);
            stream_ = nullptr;
            stream_started_ = false;
            return;
        }
        if (stream_started_) {
            aaudio_result_t rc = AAudioStream_requestPause(stream_);
            if (rc != AAUDIO_OK) {
                ALOGW("AAudioStream_requestPause rc=%s", AAudio_convertResultToText(rc));
            }
            stream_started_ = false;
        }
    }

    void HandleReopenIfNeeded() {
        if (!reopen_needed_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        CloseStream();
        if (playback_enabled_.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(stream_mutex_);
            if (OpenStreamLocked()) {
                if (AAudioStream_requestStart(stream_) == AAUDIO_OK) {
                    stream_started_ = true;
                }
            }
        }
    }

    static uint64_t MonotonicNowMs() {
        struct timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000ULL +
               static_cast<uint64_t>(ts.tv_nsec) / 1000000ULL;
    }

    bool WaitQuitTimeout(int timeout_ms) {
        struct pollfd pfd = {.fd = quit_eventfd_, .events = POLLIN, .revents = 0};
        int r = poll(&pfd, 1, timeout_ms);
        return r > 0 && (pfd.revents & POLLIN);
    }

    bool WaitBackoff(int* backoff_ms, int min_ms, int max_ms, bool healthy_session) {
        if (healthy_session) {
            *backoff_ms = min_ms;
        }
        const int wait_ms = *backoff_ms;
        if (!healthy_session) {
            *backoff_ms = std::min(*backoff_ms * 2, max_ms);
        }
        return WaitQuitTimeout(wait_ms);
    }

    void RunLoop() {
        pthread_setname_np(pthread_self(), "LinuxAAudio");
        setpriority(PRIO_PROCESS, 0, -8);

        constexpr int kMinBackoffMs = 200;
        constexpr int kMaxBackoffMs = 2000;
        constexpr uint64_t kHealthySessionMs = 2000;
        int backoff_ms = kMinBackoffMs;
        uint32_t fail_streak = 0;

        while (running_.load(std::memory_order_acquire)) {
            int fd = ConnectUnixSocket(sock_path_);
            if (fd < 0) {
                if (WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }

            if (!SendShmFd(fd, shm_fd_)) {
                if (fail_streak == 0 || (fail_streak % 10) == 0) {
                    ALOGW("Failed sending audio shm fd: %s", strerror(errno));
                }
                fail_streak++;
                close(fd);
                if (WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, false)) {
                    break;
                }
                continue;
            }
            const uint64_t connected_ms = MonotonicNowMs();
            if (fail_streak == 0 || (fail_streak % 10) == 0) {
                ALOGI("Connected to audio.sock and sent 69632B sheng_aaudio_ring");
            }

            {
                std::lock_guard<std::mutex> lk(sock_mutex_);
                sock_fd_ = fd;
            }

            if (hdr_ && hdr_->active.load(std::memory_order_acquire) != 0) {
                HandlePlayCommand();
            }

            while (running_.load(std::memory_order_acquire)) {
                HandleReopenIfNeeded();

                struct pollfd pfds[3] = {
                        {.fd = fd, .events = POLLIN, .revents = 0},
                        {.fd = reopen_eventfd_, .events = POLLIN, .revents = 0},
                        {.fd = quit_eventfd_, .events = POLLIN, .revents = 0},
                };
                int pr = poll(pfds, 3, -1);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pfds[2].revents & POLLIN) {
                    break;
                }
                if (pfds[1].revents & POLLIN) {
                    uint64_t val = 0;
                    while (read(reopen_eventfd_, &val, sizeof(val)) > 0) {
                    }
                    HandleReopenIfNeeded();
                }
                if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
                    uint8_t cmd = 0;
                    ssize_t n = recv(fd, &cmd, 1, 0);
                    if (n <= 0) {
                        if (n < 0 && errno == EINTR) continue;
                        break;
                    }
                    if (cmd == 'P') {
                        HandlePlayCommand();
                    } else if (cmd == 'S') {
                        HandlePauseCommand();
                    }
                }
            }

            HandlePauseCommand();
            {
                std::lock_guard<std::mutex> lk(sock_mutex_);
                if (sock_fd_ == fd) {
                    sock_fd_ = -1;
                }
            }
            close(fd);
            const uint64_t elapsed_ms = MonotonicNowMs() - connected_ms;
            const bool healthy = elapsed_ms >= kHealthySessionMs;
            if (healthy) {
                fail_streak = 0;
            } else {
                fail_streak++;
            }
            if (healthy || fail_streak == 1 || (fail_streak % 10) == 0) {
                ALOGI("Disconnected from audio.sock (session=%llums, streak=%u, retry=%dms)",
                      static_cast<unsigned long long>(elapsed_ms), fail_streak, backoff_ms);
            }
            if (WaitBackoff(&backoff_ms, kMinBackoffMs, kMaxBackoffMs, healthy)) {
                break;
            }
        }
    }

    std::string sock_path_;
    int quit_eventfd_ = -1;
    int reopen_eventfd_ = -1;
    int shm_fd_ = -1;
    uint8_t* shm_base_ = nullptr;
    ShwcAudioRingHeader* hdr_ = nullptr;
    float* ring_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<bool> playback_enabled_{false};
    std::atomic<bool> reopen_needed_{false};

    std::mutex sock_mutex_;
    int sock_fd_ = -1;

    std::mutex stream_mutex_;
    AAudioStream* stream_ = nullptr;
    bool stream_started_ = false;

    std::thread worker_;
};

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
Java_com_android_virtualization_terminal_LocalLinuxAAudioClient_nativeCreate(
        JNIEnv* env, jobject /* clazz */, jstring audio_sock_path) {
    auto client = std::make_unique<AAudioBridgeClient>(JStringToStd(env, audio_sock_path));
    if (!client->Init()) {
        return 0;
    }
    return reinterpret_cast<jlong>(client.release());
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxAAudioClient_nativeStart(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (handle != 0) {
        reinterpret_cast<AAudioBridgeClient*>(handle)->Start();
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxAAudioClient_nativeStop(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (handle != 0) {
        reinterpret_cast<AAudioBridgeClient*>(handle)->Stop();
    }
}

JNIEXPORT void JNICALL
Java_com_android_virtualization_terminal_LocalLinuxAAudioClient_nativeDestroy(
        JNIEnv* /* env */, jobject /* clazz */, jlong handle) {
    if (handle != 0) {
        delete reinterpret_cast<AAudioBridgeClient*>(handle);
    }
}

}  // extern "C"
