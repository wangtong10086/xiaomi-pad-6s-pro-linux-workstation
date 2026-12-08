# Device Tree for Xiaomi Pad 6S Pro 12.4 (`sheng`)

LineageOS 23.2 (Android 16) device tree for Xiaomi Pad 6S Pro 12.4 (`sheng`, Qualcomm SM8550-AB / Adreno 740).

## Key Components

- **Device & Hardware**: Builds atop `device/xiaomi/sm8550-common`, `vendor/xiaomi/sm8550-common`, `vendor/xiaomi/sheng`, `device/xiaomi/sheng-kernel`, and `hardware/xiaomi` (registered in `.repo/local_manifests/sheng.xml`).
- **Display & Performance**: 12.4" 3048x2032 144Hz Video-Mode DSI panel (`SettingsOverlaySheng` refresh rate picker, SurfaceFlinger duration/auto-latch tuning, 30Hz idle downclock).
- **Linux Desktop & Graphics**: Local Debian chroot desktop (`TerminalApp` + Wayland HWC SurfaceControl / AAudio MMAP JNI bridge, Mesa Turnip/KGSL WSI, `sheng-kbd-keepalive` for Nanosic 8030 keyboard).
- **Root & Integrity Preseed**: Host `scripts/patch_init_boot_magisk.sh` patches `init_boot.img` using `preseed/staged/Magisk.apk`; `init/preseed_magisk_modules.sh` stages Magisk, Zygisk Next, Vector, PIF, and TrickyStore templates (never ships `keybox.xml` or private keys in source).

## Spec Sheet

| Feature | Specification |
| :--- | :--- |
| SoC | Qualcomm SM8550-AB Snapdragon 8 Gen 2 (4 nm) |
| GPU | Adreno 740 |
| Memory / Storage | 8 / 12 / 16 GB RAM; 256 GB / 512 GB / 1 TB |
| Display | 12.4" IPS LCD, 3048x2032, up to 144 Hz |
| Battery | 10000 mAh |
| Cameras | Rear 50 MP + 2 MP depth; Front 32 MP |

## Documentation & Workspace

Full Pad architecture, build/flash workflow, Play Integrity / Magisk guide, and branch map live in the standalone Pad workspace:
- `${WORKSPACE_ROOT}/docs/` (`architecture.md`, `build-and-flash.md`, `integrity-and-root.md`, `branch-map.md`)
- `${WORKSPACE_ROOT}/AGENTS.md` and `${WORKSPACE_ROOT}/PROJECT_STATUS.md`
