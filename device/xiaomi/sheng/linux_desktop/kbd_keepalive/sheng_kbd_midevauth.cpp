#include "sheng_kbd_midevauth.h"

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <android/hidl/base/1.0/IBase.h>
#include <android/hidl/manager/1.0/IServiceManager.h>
#include <hidl/HidlBinderSupport.h>
#include <hidl/HidlSupport.h>
#include <hidl/ServiceManagement.h>
#include <hidl/Status.h>
#include <hwbinder/IBinder.h>
#include <hwbinder/Parcel.h>
#include <utils/Errors.h>
#include <utils/StrongPointer.h>

namespace {

using ::android::sp;
using ::android::status_t;
using ::android::hardware::IBinder;
using ::android::hardware::Parcel;
using ::android::hardware::Status;
using ::android::hardware::hidl_vec;
using ::android::hidl::base::V1_0::IBase;
using ::android::hidl::manager::V1_0::IServiceManager;

constexpr const char *kMidevauthDescriptor =
    "vendor.xiaomi.hardware.midevauth@1.0::IMidevauthService";
constexpr const char *kMidevauthInstance = "default";

/*
 * Verified from stock /odm/lib64/vendor.xiaomi.hardware.midevauth@1.0.so
 * (BpHwMidevauthService::_hidl_devauth_* transaction codes):
 */
constexpr uint32_t kTxOfflineMasterKeyCheck = 6U;
constexpr uint32_t kTxOnlineDerivedKeyCheck = 7U;
constexpr uint32_t kTxChallengeGet = 8U;
constexpr uint32_t kTxTokenVerify = 11U;
constexpr uint32_t kTxTokenGet = 17U;

std::mutex g_binder_mu;
sp<IBinder> g_midevauth_binder;

void set_err(char *err_buf, size_t err_cap, const char *fmt, ...) {
    if (err_buf == nullptr || err_cap == 0U) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(err_buf, err_cap, fmt, ap);
    va_end(ap);
}

sp<IBinder> get_midevauth_binder_locked(bool force_refresh, char *err_buf, size_t err_cap) {
    if (force_refresh) {
        g_midevauth_binder.clear();
    }
    if (g_midevauth_binder != nullptr) {
        return g_midevauth_binder;
    }

    sp<IServiceManager> sm = ::android::hardware::defaultServiceManager();
    if (sm == nullptr) {
        set_err(err_buf, err_cap, "hwservicemanager unavailable");
        return nullptr;
    }

    auto ret = sm->get(kMidevauthDescriptor, kMidevauthInstance);
    if (!ret.isOk()) {
        set_err(err_buf, err_cap, "IServiceManager::get failed: %s",
                ret.description().c_str());
        return nullptr;
    }

    sp<IBase> base = static_cast<sp<IBase>>(ret);
    if (base == nullptr) {
        set_err(err_buf, err_cap, "%s/%s not registered",
                kMidevauthDescriptor, kMidevauthInstance);
        return nullptr;
    }

    sp<IBinder> binder = ::android::hardware::toBinder<IBase>(base);
    if (binder == nullptr) {
        set_err(err_buf, err_cap, "toBinder failed for %s", kMidevauthDescriptor);
        return nullptr;
    }

    g_midevauth_binder = binder;
    return g_midevauth_binder;
}

/*
 * NOTE: android::hardware::Parcel::writeBuffer() uses zero-copy scatter-gather
 * (BINDER_TYPE_PTR) and retains a pointer to the hidl_vec header until transact()
 * finishes. Therefore the hidl_vec<uint8_t> object MUST remain alive across transact().
 */
status_t write_hidl_vec(Parcel &data, const hidl_vec<uint8_t> &vec) {
    size_t parent = 0;
    status_t err = data.writeBuffer(&vec, sizeof(vec), &parent);
    if (err != ::android::OK) {
        return err;
    }
    size_t child = 0;
    return ::android::hardware::writeEmbeddedToParcel(vec, &data, parent, 0, &child);
}

hidl_vec<uint8_t> make_hidl_vec(const uint8_t *buf, size_t len) {
    hidl_vec<uint8_t> vec;
    vec.setToExternal(const_cast<uint8_t *>(buf), len);
    return vec;
}

status_t read_hidl_bytes(const Parcel &reply, std::vector<uint8_t> &out) {
    const hidl_vec<uint8_t> *vec = nullptr;
    size_t parent = 0;
    status_t err = reply.readBuffer(sizeof(*vec), &parent,
                                    reinterpret_cast<const void **>(&vec));
    if (err != ::android::OK || vec == nullptr) {
        return err != ::android::OK ? err : ::android::BAD_VALUE;
    }
    size_t child = 0;
    err = ::android::hardware::readEmbeddedFromParcel(*vec, reply, parent, 0, &child);
    if (err != ::android::OK) {
        return err;
    }
    if (vec->size() > 0 && vec->data() == nullptr) {
        return ::android::BAD_VALUE;
    }
    out.assign(vec->data(), vec->data() + vec->size());
    return ::android::OK;
}

template <typename PrepareFn, typename ParseFn>
int call_midevauth_tx(uint32_t tx_code,
                      const char *op_name,
                      PrepareFn prepare_fn,
                      ParseFn parse_fn,
                      char *err_buf,
                      size_t err_cap) {
    std::lock_guard<std::mutex> lock(g_binder_mu);

    for (int attempt = 0; attempt < 2; attempt++) {
        sp<IBinder> binder = get_midevauth_binder_locked(attempt > 0, err_buf, err_cap);
        if (binder == nullptr) {
            return -1;
        }

        Parcel data;
        Parcel reply;
        status_t err = data.writeInterfaceToken(kMidevauthDescriptor);
        if (err != ::android::OK) {
            set_err(err_buf, err_cap, "%s writeInterfaceToken err=%d", op_name, (int)err);
            return -2;
        }
        err = prepare_fn(data);
        if (err != ::android::OK) {
            set_err(err_buf, err_cap, "%s marshal err=%d", op_name, (int)err);
            return -3;
        }

        status_t parse_err = ::android::OK;
        Status hidl_status;
        bool callback_ran = false;

        status_t tx_err = binder->transact(
            tx_code, data, &reply, 0,
            [&](Parcel &cb_reply) {
                callback_ran = true;
                parse_err = ::android::hardware::readFromParcel(&hidl_status, cb_reply);
                if (parse_err != ::android::OK) {
                    return;
                }
                if (!hidl_status.isOk()) {
                    return;
                }
                parse_err = parse_fn(cb_reply);
            });

        if (tx_err == ::android::DEAD_OBJECT && attempt == 0) {
            g_midevauth_binder.clear();
            continue;
        }
        if (tx_err != ::android::OK) {
            g_midevauth_binder.clear();
            set_err(err_buf, err_cap, "%s transact(tx=%u) err=%d",
                    op_name, tx_code, (int)tx_err);
            return -4;
        }
        if (!callback_ran) {
            set_err(err_buf, err_cap, "%s transact produced no reply callback", op_name);
            return -5;
        }
        if (parse_err != ::android::OK) {
            set_err(err_buf, err_cap, "%s unmarshal err=%d", op_name, (int)parse_err);
            return -6;
        }
        if (!hidl_status.isOk()) {
            set_err(err_buf, err_cap, "%s HIDL status=%s",
                    op_name, hidl_status.description().c_str());
            return -7;
        }
        return 0;
    }

    return -8;
}

int hal_check_online_key(const uint8_t uid[16], const uint8_t meta[4],
                         int32_t *out_rc, char *err_buf, size_t err_cap) {
    int32_t rc = -1;
    hidl_vec<uint8_t> v_uid = make_hidl_vec(uid, 16U);
    hidl_vec<uint8_t> v_meta = make_hidl_vec(meta, 4U);
    int call_rc = call_midevauth_tx(
        kTxOnlineDerivedKeyCheck, "OnlineDerivedKey_check",
        [&](Parcel &data) -> status_t {
            status_t err = write_hidl_vec(data, v_uid);
            if (err != ::android::OK) return err;
            return write_hidl_vec(data, v_meta);
        },
        [&](const Parcel &reply) -> status_t {
            return reply.readInt32(&rc);
        },
        err_buf, err_cap);
    if (call_rc != 0) {
        return call_rc;
    }
    *out_rc = rc;
    return 0;
}

int hal_check_offline_key(const uint8_t meta[4],
                          int32_t *out_rc, char *err_buf, size_t err_cap) {
    int32_t rc = -1;
    hidl_vec<uint8_t> v_meta = make_hidl_vec(meta, 4U);
    int call_rc = call_midevauth_tx(
        kTxOfflineMasterKeyCheck, "OfflineMasterKey_check",
        [&](Parcel &data) -> status_t {
            return write_hidl_vec(data, v_meta);
        },
        [&](const Parcel &reply) -> status_t {
            return reply.readInt32(&rc);
        },
        err_buf, err_cap);
    if (call_rc != 0) {
        return call_rc;
    }
    *out_rc = rc;
    return 0;
}

}  // namespace

extern "C" {

int sheng_midevauth_choose_key(const uint8_t uid[16],
                               const uint8_t meta1[4],
                               const uint8_t meta2[4],
                               uint8_t out_chosen_meta[4],
                               bool *out_is_online,
                               char *err_buf,
                               size_t err_cap) {
    uint8_t online_meta[4] = {0};
    uint8_t offline_meta[4] = {0};
    bool has_online = false;
    bool has_offline = false;

    if ((meta1[0] & 0x40U) == 0x40U) {
        std::memcpy(online_meta, meta1, 4U);
        has_online = true;
    } else {
        std::memcpy(offline_meta, meta1, 4U);
        has_offline = true;
    }

    if ((meta2[0] & 0x40U) == 0x40U) {
        std::memcpy(online_meta, meta2, 4U);
        has_online = true;
    } else {
        std::memcpy(offline_meta, meta2, 4U);
        has_offline = true;
    }

    int32_t online_rc = -1;
    if (has_online) {
        char tmp_err[128] = {0};
        if (hal_check_online_key(uid, online_meta, &online_rc, tmp_err, sizeof(tmp_err)) == 0 &&
            online_rc == 0) {
            std::memcpy(out_chosen_meta, online_meta, 4U);
            if (out_is_online != nullptr) {
                *out_is_online = true;
            }
            return 0;
        }
    }

    if (has_offline) {
        int32_t offline_rc = -1;
        int call_rc = hal_check_offline_key(offline_meta, &offline_rc, err_buf, err_cap);
        if (call_rc != 0) {
            return call_rc;
        }
        if (offline_rc == 0) {
            std::memcpy(out_chosen_meta, offline_meta, 4U);
            if (out_is_online != nullptr) {
                *out_is_online = false;
            }
            return 0;
        }
        set_err(err_buf, err_cap, "online_rc=%d offline_rc=%d",
                (int)online_rc, (int)offline_rc);
        return -10;
    }

    set_err(err_buf, err_cap, "no usable keyMeta (has_online=%d online_rc=%d)",
            has_online ? 1 : 0, (int)online_rc);
    return -11;
}

int sheng_midevauth_get_challenge(uint8_t out_challenge[16],
                                  char *err_buf,
                                  size_t err_cap) {
    std::vector<uint8_t> chal;
    int call_rc = call_midevauth_tx(
        kTxChallengeGet, "challenge_get",
        [&](Parcel &data) -> status_t {
            return data.writeUint32(16U);
        },
        [&](const Parcel &reply) -> status_t {
            return read_hidl_bytes(reply, chal);
        },
        err_buf, err_cap);
    if (call_rc != 0) {
        return call_rc;
    }
    if (chal.size() != 16U) {
        set_err(err_buf, err_cap, "challenge_get returned %zu bytes (expected 16)",
                chal.size());
        return -12;
    }
    std::memcpy(out_challenge, chal.data(), 16U);
    return 0;
}

int sheng_midevauth_verify_and_sign(const uint8_t uid[16],
                                    const uint8_t chosen_meta[4],
                                    const uint8_t pad_challenge[16],
                                    const uint8_t kbd_token[16],
                                    const uint8_t kbd_challenge[16],
                                    bool has_kbd_challenge,
                                    uint8_t out_pad_token[16],
                                    char *err_buf,
                                    size_t err_cap) {
    int32_t verify_rc = -1;
    hidl_vec<uint8_t> v_uid = make_hidl_vec(uid, 16U);
    hidl_vec<uint8_t> v_meta = make_hidl_vec(chosen_meta, 4U);
    hidl_vec<uint8_t> v_pad_chal = make_hidl_vec(pad_challenge, 16U);
    hidl_vec<uint8_t> v_kbd_tok = make_hidl_vec(kbd_token, 16U);
    hidl_vec<uint8_t> v_kbd_chal = make_hidl_vec(kbd_challenge, 16U);
    int call_rc = call_midevauth_tx(
        kTxTokenVerify, "token_verify",
        [&](Parcel &data) -> status_t {
            status_t err = data.writeInt32(1);
            if (err != ::android::OK) return err;
            err = write_hidl_vec(data, v_uid);
            if (err != ::android::OK) return err;
            err = write_hidl_vec(data, v_meta);
            if (err != ::android::OK) return err;
            err = write_hidl_vec(data, v_pad_chal);
            if (err != ::android::OK) return err;
            return write_hidl_vec(data, v_kbd_tok);
        },
        [&](const Parcel &reply) -> status_t {
            return reply.readInt32(&verify_rc);
        },
        err_buf, err_cap);
    if (call_rc != 0) {
        return call_rc;
    }
    if (verify_rc != 0) {
        set_err(err_buf, err_cap, "token_verify rejected (rc=%d)", (int)verify_rc);
        return -13;
    }

    if (!has_kbd_challenge) {
        std::memset(out_pad_token, 0, 16U);
        return 0;
    }

    std::vector<uint8_t> pad_tok;
    call_rc = call_midevauth_tx(
        kTxTokenGet, "token_get",
        [&](Parcel &data) -> status_t {
            status_t err = data.writeInt32(1);
            if (err != ::android::OK) return err;
            err = write_hidl_vec(data, v_uid);
            if (err != ::android::OK) return err;
            err = write_hidl_vec(data, v_meta);
            if (err != ::android::OK) return err;
            return write_hidl_vec(data, v_kbd_chal);
        },
        [&](const Parcel &reply) -> status_t {
            return read_hidl_bytes(reply, pad_tok);
        },
        err_buf, err_cap);
    if (call_rc != 0) {
        return call_rc;
    }
    if (pad_tok.size() != 16U) {
        set_err(err_buf, err_cap, "token_get returned %zu bytes (expected 16)",
                pad_tok.size());
        return -14;
    }
    std::memcpy(out_pad_token, pad_tok.data(), 16U);
    return 0;
}

void sheng_midevauth_reset(void) {
    std::lock_guard<std::mutex> lock(g_binder_mu);
    g_midevauth_binder.clear();
}

}  // extern "C"
