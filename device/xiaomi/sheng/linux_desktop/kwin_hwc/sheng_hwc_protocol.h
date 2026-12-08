#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sheng_hwc {

inline constexpr uint32_t kShwcMagic = 0x53485743u; // "SHWC"
inline constexpr uint32_t kInputMagic = 0x53494E50u; // "SINP"

inline constexpr const char *kDisplaySocketDir = "/run/sheng-hwc";
inline constexpr const char *kDisplaySocketPath = "/run/sheng-hwc/display.sock";
inline constexpr const char *kInputSocketPath = "/run/sheng-hwc/input.sock";

enum ShwcMsgType : uint16_t {
    SHWC_TYPE_SWAPCHAIN_INIT = 1,
    SHWC_TYPE_RELEASE_SLOT = 2,
    SHWC_TYPE_TOUCH_EVENT = 3,
    SHWC_TYPE_CLIPBOARD_SET = 4,
    SHWC_TYPE_IME_COMMIT = 5,
    SHWC_TYPE_UNLOCKED_KEY_MOUSE = 6,
    SHWC_TYPE_DIRECT_BUF_ACK = 7,
    SHWC_TYPE_RELEASE_DIRECT_BUF = 8,
    SHWC_TYPE_CURSOR_INIT = 9,
    SHWC_TYPE_CURSOR_RELEASE = 10,

    SHWC_TYPE_PRESENT_FRAME = 101,
    SHWC_TYPE_CLIPBOARD_NOTIFY = 102,
    SHWC_TYPE_REGISTER_DIRECT_BUF = 103,
    SHWC_TYPE_UNREGISTER_DIRECT_BUF = 104,
    SHWC_TYPE_PRESENT_DIRECT_BUF = 105,
    SHWC_TYPE_CURSOR_UPDATE = 106,
    SHWC_TYPE_PRESENT_LAYERS = 107,
    SHWC_TYPE_SET_NIGHT_LIGHT = 108,
};

enum ShwcTouchAction : uint32_t {
    SHWC_TOUCH_DOWN = 0,
    SHWC_TOUCH_MOVE = 1,
    SHWC_TOUCH_UP = 2,
    SHWC_TOUCH_CANCEL = 3,
    SHWC_TOUCH_FRAME = 4,
};

enum ShwcUnlockedKind : uint32_t {
    SHWC_UNLOCKED_KEY = 1,
    SHWC_UNLOCKED_ABS_MOTION = 2,
    SHWC_UNLOCKED_BTN = 3,
    SHWC_UNLOCKED_SCROLL = 4,
    SHWC_UNLOCKED_REL_MOTION = 5,
};

enum ShwcInputType : uint16_t {
    SHWC_INPUT_KEY = 1,
    SHWC_INPUT_REL_MOTION = 2,
    SHWC_INPUT_POINTER_BTN = 3,
    SHWC_INPUT_SCROLL = 4,
    SHWC_INPUT_TABLET_TOOL = 5,
    SHWC_INPUT_ABS_MOTION = 6,
};

enum ShwcTabletFlags : uint16_t {
    SHWC_TABLET_IN_PROXIMITY = 0x01,
    SHWC_TABLET_TIP_DOWN = 0x02,
    SHWC_TABLET_BTN1 = 0x04,
    SHWC_TABLET_BTN2 = 0x08,
};

inline constexpr uint32_t kMaxSwapchainSlots = 4;
inline constexpr uint32_t kMaxCursorSlots = 3;
inline constexpr uint32_t kMaxDirectPlanes = 4;
inline constexpr uint32_t kCursorBufferSize = 128;

inline constexpr uint32_t kPlaneFlagOpaque = 1u << 0;
inline constexpr uint32_t kPlaneFlagReuseBuf = 1u << 1;

struct ShwcMsgHeader {
    uint32_t magic;
    uint16_t type;
    uint16_t fd_count;
    uint32_t payload_len;
};
static_assert(sizeof(ShwcMsgHeader) == 12, "ShwcMsgHeader wire size must be 12");

struct ShwcSlotDesc {
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcSlotDesc) == 16, "ShwcSlotDesc wire size must be 16");

struct ShwcSwapchainInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    uint32_t refresh_mhz;
    uint32_t scale_x1000;
    ShwcSlotDesc slot_descs[kMaxSwapchainSlots];
};
static_assert(sizeof(ShwcSwapchainInit) == 88, "ShwcSwapchainInit wire size must be 88");
inline constexpr size_t kLegacySwapchainInitSize3 = 72;

struct ShwcReleaseSlot {
    uint32_t slot_index;
};
static_assert(sizeof(ShwcReleaseSlot) == 4, "ShwcReleaseSlot wire size must be 4");

struct ShwcTouchEvent {
    uint32_t action;
    int32_t pointer_id;
    float x_norm;
    float y_norm;
    uint64_t time_ns;
};
static_assert(sizeof(ShwcTouchEvent) == 24, "ShwcTouchEvent wire size must be 24");

struct ShwcUnlockedKeyMouse {
    uint32_t kind;
    int32_t code_or_btn;
    int32_t state;
    float x_norm;
    float y_norm;
    float axis_v;
    float axis_h;
};
static_assert(sizeof(ShwcUnlockedKeyMouse) == 28, "ShwcUnlockedKeyMouse wire size must be 28");

struct ShwcPresentFrame {
    uint32_t slot_index;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentFrame) == 20, "ShwcPresentFrame wire size must be 20");

struct ShwcRegisterDirectBuf {
    uint32_t buf_id;
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t stride_bytes;
    uint32_t offset_bytes;
    uint64_t drm_modifier;
};
static_assert(sizeof(ShwcRegisterDirectBuf) == 32, "ShwcRegisterDirectBuf wire size must be 32");

struct ShwcUnregisterDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcUnregisterDirectBuf) == 4, "ShwcUnregisterDirectBuf wire size must be 4");

struct ShwcPresentDirectBuf {
    uint32_t buf_id;
    int32_t dmg_x;
    int32_t dmg_y;
    int32_t dmg_w;
    int32_t dmg_h;
};
static_assert(sizeof(ShwcPresentDirectBuf) == 20, "ShwcPresentDirectBuf wire size must be 20");

struct ShwcDirectBufAck {
    uint32_t buf_id;
    uint32_t status;
};
static_assert(sizeof(ShwcDirectBufAck) == 8, "ShwcDirectBufAck wire size must be 8");

struct ShwcReleaseDirectBuf {
    uint32_t buf_id;
};
static_assert(sizeof(ShwcReleaseDirectBuf) == 4, "ShwcReleaseDirectBuf wire size must be 4");

struct ShwcCursorInit {
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;
    uint32_t slot_count;
    ShwcSlotDesc slot_descs[kMaxCursorSlots];
};
static_assert(sizeof(ShwcCursorInit) == 64, "ShwcCursorInit wire size must be 64");

struct ShwcCursorUpdate {
    uint32_t visible;
    int32_t x;
    int32_t y;
    uint32_t slot_index;
    uint32_t has_new_buffer;
};
static_assert(sizeof(ShwcCursorUpdate) == 20, "ShwcCursorUpdate wire size must be 20");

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
static_assert(sizeof(ShwcLayerDesc) == 64, "ShwcLayerDesc wire size must be 64");

struct ShwcPresentLayers {
    uint32_t layer_count;
    uint32_t flags;
    ShwcLayerDesc layers[kMaxDirectPlanes];
};
static_assert(sizeof(ShwcPresentLayers) == 8 + 64 * kMaxDirectPlanes, "ShwcPresentLayers wire size mismatch");

struct ShwcSetNightLight {
    uint32_t active;
    uint32_t temperature;
    float r;
    float g;
    float b;
};
static_assert(sizeof(ShwcSetNightLight) == 20, "ShwcSetNightLight wire size must be 20");

struct ShwcVsyncShm {
    std::atomic<uint64_t> frame_time_ns;
    std::atomic<uint64_t> period_ns;
    std::atomic<uint64_t> seq;
    std::atomic<uint32_t> display_visible;
};
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free");
static_assert(sizeof(std::atomic<uint64_t>) == 8, "atomic<uint64_t> layout mismatch");
static_assert(sizeof(std::atomic<uint32_t>) == 4, "atomic<uint32_t> layout mismatch");
static_assert(offsetof(ShwcVsyncShm, display_visible) == 24, "ShwcVsyncShm layout mismatch");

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
static_assert(sizeof(ShwcInputPacket) == 48, "ShwcInputPacket wire size must be 48");
static_assert(offsetof(ShwcInputPacket, time_usec) == 40, "ShwcInputPacket alignment mismatch");

} // namespace sheng_hwc
