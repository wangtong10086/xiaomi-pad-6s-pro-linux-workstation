# Preseed Staging Directory (Templates Only)

For security, privacy, and licensing hygiene, this public repository **excludes**:
- Personal databases and signing material (`magisk.db`, `lspd/config/modules_config.db`, `custom.pif.prop`, `keybox.xml`)
- Third-party prebuilt binaries (`.apk`, `.so`, `.dex`, ELF executables, and bundled webroot assets)

Only open-source shell scripts and non-personal configuration templates are retained under `staged/`.

If you want `init/preseed_magisk_modules.sh` and `scripts/patch_init_boot_magisk.sh` to preseed local builds, download the official upstream releases yourself and place them under `preseed/staged/` locally (these paths are git-ignored):
- `preseed/staged/Magisk.apk` (official Magisk release)
- `preseed/staged/modules/*/` (official upstream module binaries if desired)
- Never commit `magisk.db`, `keybox.xml`, or any personal credentials into git; provision private attestation material directly to `/data/adb/tricky_store/keybox.xml` on your own device (`chmod 0600`).
