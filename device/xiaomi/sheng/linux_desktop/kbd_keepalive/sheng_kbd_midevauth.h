#ifndef SHENG_KBD_MIDEVAUTH_H
#define SHENG_KBD_MIDEVAUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Native HIDL client for stock vendor.xiaomi.hardware.midevauth@1.0::IMidevauthService/default.
 * All functions return 0 on success and negative errno/error code on failure,
 * writing a concise human-readable diagnostic into err_buf when provided.
 */

int sheng_midevauth_choose_key(const uint8_t uid[16],
                               const uint8_t meta1[4],
                               const uint8_t meta2[4],
                               uint8_t out_chosen_meta[4],
                               bool *out_is_online,
                               char *err_buf,
                               size_t err_cap);

int sheng_midevauth_get_challenge(uint8_t out_challenge[16],
                                  char *err_buf,
                                  size_t err_cap);

int sheng_midevauth_verify_and_sign(const uint8_t uid[16],
                                    const uint8_t chosen_meta[4],
                                    const uint8_t pad_challenge[16],
                                    const uint8_t kbd_token[16],
                                    const uint8_t kbd_challenge[16],
                                    bool has_kbd_challenge,
                                    uint8_t out_pad_token[16],
                                    char *err_buf,
                                    size_t err_cap);

void sheng_midevauth_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* SHENG_KBD_MIDEVAUTH_H */
