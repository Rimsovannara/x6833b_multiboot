# X6833B MultiBoot Manager

**Native `1080×2460` Graphical Dual-Boot / Multi-Boot Menu for Infinix Note 30 (`X6833B` / Helio G99 `MT6789`)**

Boot **2 or more full Android ROMs** (AOSP 15/16/17, HyperOS 3/4, OxygenOS 15, GSIs) on a single `X6833B` at **native UFS 2.2 speed** — with **zero `lk` bootloader patching**, **zero stock `vendor` modification**, and **100% isolated encrypted `/data`** per ROM!

---

## Live-Verified Dual Boot

| Slot | ROM | Storage | Status |
| :--- | :--- | :--- | :--- |
| **ROM 1 (Primary)** | AxionOS 2.9 (Android 16) | Stock `super` + encrypted `userdata` (`128 GiB`) | Verified |
| **ROM 2 (Secondary)** | HyperOS 4 Global `OS4.0.1.0.XFOMIXM` (Android 17) | `/multiboot/roms/hyperos4_global/` + isolated encrypted `f2fs` `userdata_gsi` | Verified (`0` crashes, 120 Hz, RIL, Wi-Fi, Audio, Camera, Fingerprint, GMS) |

---

## Key Features

- **Touchscreen + Hardware Button Controls (`v1.1`):** Tap any ROM card to select (pauses countdown) and double-tap or tap **TAP TO BOOT SELECTED** — or use Volume Up/Down + Power!
- **PC-Free Secondary ROM Flasher (`v1.1`):** Copy any `X6833B` ROM ZIP into `/sdcard/MultiBoot_Install/` and flash `X6833B-MultiBoot-v1.1-ROM-Installer.zip` inside OrangeFox — zero ADB commands needed!
- **100% Slot A & Slot B Compatible:** Universal installer auto-detects `boot_a` or `boot_b` and preserves `slotselect` on `vendor` / `vendor_dlkm` / `odm_dlkm`.
- **Rooted & Unrooted Compatible:** Automatically chains cleanly with **KernelSU / KernelSU-Next** (`/init -> /init.real -> /init.android`) or **Stock non-rooted** `boot.img` (`/init -> /init.android`).
- **Native Hardware Speed (`FIEMAP` + `dm-linear`):** Maps secondary ROM images directly to physical UFS sectors — no slow loop-device overhead.
- **Full Encryption & Isolation:** Each secondary ROM gets its own `metadata.img` and `userdata.img` (`f2fs` + `inlinecrypt` via Android's native `TransformFstabForDsu`), keeping Primary ROM `/data` completely untouched.
- **Safe Fail-Through & One-Shot Boot:** If a secondary ROM fails to prepare, it automatically falls back to Primary ROM. `next_boot.cfg` is one-shot so a broken test ROM never bootloops.
- **Zero `lk` Patching:** Never touches MediaTek Preloader or `lk` — impossible to hard-brick via the boot manager.

---

## Boot Menu Controls

| Input | Action |
| :--- | :--- |
| **Tap ROM Card** or **Vol+ / Vol-** | Select ROM (pauses 7s auto-boot timer) |
| **Tap `TAP TO BOOT SELECTED`**, **Double-Tap Card**, or **Power** | Boot highlighted entry immediately |
| *(No input for 7s)* | Auto-boots **Primary ROM** (or `default.cfg` if set) |

---

## Quick Start

### 1. Download
Get the latest files from [**GitHub Releases**](https://github.com/Rimsovannara/x6833b_multiboot/releases/latest):
- **`X6833B-MultiBoot-v1.1-Installer.zip`** — Flash in OrangeFox / TWRP Recovery to install/upgrade the boot menu
- **`X6833B-MultiBoot-v1.1-ROM-Installer.zip`** — PC-free flasher to install any ROM ZIP in `/sdcard/MultiBoot_Install/` as ROM 2/3
- **`X6833B-MultiBoot-v1.1-Uninstaller.zip`** — Cleanly removes MultiBoot anytime

### 2. Install MultiBoot Menu
1. Boot into **OrangeFox Recovery** (or TWRP).
2. Flash **`X6833B-MultiBoot-v1.0-Installer.zip`**.
   - Auto-detects `boot_a` or `boot_b`.
   - Auto-backs up your original boot image to `/sdcard/X6833B_MultiBoot_Backup/`.
3. Reboot — you will immediately see the **X6833B MultiBoot** screen!

### 3. Create `/multiboot` Storage Partition *(One-Time, Wipes `userdata`)*
> **Warning:** Back up your files first! Splitting `userdata` into `userdata` + `multiboot` requires formatting `userdata`.
> **Do NOT use `sgdisk`** on MediaTek UFS (`sdc`) — `X6833B` uses a 4096-byte MediaTek GPT (`boot_para` at LBA 8). Use our byte-exact tool [`scripts/gpt_multiboot.py`](scripts/gpt_multiboot.py):

1. In OrangeFox Recovery (with `adb` connected on PC), dump primary GPT (`32 KiB` from `/dev/block/sdc`) and compute the split with `scripts/gpt_multiboot.py` (e.g., `128 GiB` Primary `userdata` + `100 GiB` `multiboot` on the 256 GB `X6833B`).
2. Format `userdata` in OrangeFox and format `/dev/block/by-name/multiboot` as `ext4`:
   ```sh
   mke2fs -t ext4 -F -b 4096 -L multiboot /dev/block/by-name/multiboot
   ```

### 4. Add Secondary ROMs (ROM 2, ROM 3, ...) — Zero PC Needed!
1. Put any `X6833B` ROM ZIP (HyperOS 4, OxygenOS 15, HyperOS 3, or AOSP 15–17) into **`/sdcard/MultiBoot_Install/`**.
2. Boot into **OrangeFox Recovery** and flash **`X6833B-MultiBoot-v1.1-ROM-Installer.zip`**.
   - Automatically extracts `system.img`, `product.img`, `system_ext.img`, creates isolated `metadata.img` + `16–32 GiB` `userdata.img`, and registers the ROM in the MultiBoot menu!
3. Reboot → **Tap your new ROM** in the X6833B MultiBoot screen!

*(Power users can also run `sh /sdcard/X6833B_MultiBoot_Backup/mb_install.sh <id> "<Name>" "<Subtitle>" <rom.zip> <userdata_gb>` over ADB.)*

### 5. Uninstall Anytime
Boot into OrangeFox Recovery and flash **`X6833B-MultiBoot-v1.0-Uninstaller.zip`**. Your original KernelSU or Stock `boot` image is restored cleanly in 5 seconds.

---

## Repository Layout

- `src/x6833b_bootmgr.c` — Static ARM64 C DRM/KMS + `FIEMAP` + `dm-linear` PID 1 Boot Manager
- `src/font8x8.h` — Built-in 8×8 bitmap font
- `installer/install/` — Universal Slot A/B + KernelSU/Stock Recovery Installer ZIP
- `installer/uninstall/` — Universal Recovery Uninstaller ZIP
- `scripts/gpt_multiboot.py` — Exact 4096-byte MediaTek UFS GPT splitter (`userdata` + `multiboot`)
- `scripts/mb_install.sh` — Recovery secondary ROM installer helper
- `.github/workflows/build.yml` — Automated static ARM64 build + ZIP packaging + GitHub Release workflow
