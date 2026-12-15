# X6833B MultiBoot Manager

**by RimSovannra** · **v1.3** · **Slot A & B** · **Touch + Keys** · **Zero `lk` Patch**

[![Download Installer](https://img.shields.io/badge/Download-MultiBoot%20v1.3-2ea44f?style=for-the-badge&logo=github)](https://github.com/Rimsovannara/x6833b_multiboot/releases/latest)
[![ROM Installer](https://img.shields.io/badge/Zero--PC-ROM%20Flasher-1f6feb?style=for-the-badge)](https://github.com/Rimsovannara/x6833b_multiboot/releases/download/v1.3/X6833B-MultiBoot-v1.3-ROM-Installer.zip)

Native `1080×2460` graphical **Dual / Triple / Multi-Boot** menu for **Infinix Note 30 (`X6833B` / Helio G99 `MT6789`)**. Runs every ROM at **native UFS 2.2 speed** (`FIEMAP` + `dm-linear`) with **100% isolated encrypted `/data`** — zero `lk` patching, zero stock `vendor` patching, works on **KernelSU / Stock non-rooted** and **both Slot A & Slot B**.

---

## 1-Tap Downloads (`v1.3`)

| File | Purpose |
| :--- | :--- |
| [**MultiBoot `v1.3` Installer**](https://github.com/Rimsovannara/x6833b_multiboot/releases/download/v1.3/X6833B-MultiBoot-v1.3-Installer.zip) | Flash in OrangeFox / TWRP to install or update boot menu |
| [**Zero-PC ROM Installer**](https://github.com/Rimsovannara/x6833b_multiboot/releases/download/v1.3/X6833B-MultiBoot-v1.3-ROM-Installer.zip) | Flash any ROM ZIP in `/sdcard/MultiBoot_Install/` as ROM 2/3 |
| [**MultiBoot Uninstaller**](https://github.com/Rimsovannara/x6833b_multiboot/releases/download/v1.3/X6833B-MultiBoot-v1.3-Uninstaller.zip) | Cleanly removes MultiBoot & restores original `boot` |

---

## Live-Verified Triple-Boot on `X6833B`

| Slot & ROM | Status |
| :--- | :--- |
| **ROM 1 (Slot A):** Stock XOS 14 `250217V908`<br>`128 GiB` stock `super` + `userdata` (`2025-02-05`) | Verified (`124 GiB` free, 120 Hz) |
| **ROM 2:** HyperOS 4 Global (A17)<br>`32 GiB` isolated `f2fs` + `inlinecrypt` | Verified (`0` crashes, 120 Hz, GMS, RIL, Wi-Fi, Audio, Cam, FP) |
| **ROM 3:** Evolution X 12.4 (A17)<br>`24 GiB` isolated `f2fs` + `inlinecrypt` | Verified (28s boot, `23 GiB` free, RIL, Wi-Fi, Audio, Cam, FP) |
| **Recovery / Fastboot / `fastbootd`**<br>Menu + `<1ms` bootconfig bypass | Verified (1-try direct boot on Slot A & Slot B) |

---

## Quick Setup Guide

### 1. Install MultiBoot Menu
1. Boot into **OrangeFox** or **TWRP**.
2. Flash **`X6833B-MultiBoot-v1.3-Installer.zip`** (auto-detects `boot_a`/`boot_b` and KernelSU/Stock; saves backup to `/sdcard/X6833B_MultiBoot_Backup/`).
3. Reboot — you'll see the **X6833B MULTIBOOT** screen!

### 2. Create `/multiboot` Partition *(One-Time)*
> Back up your files first — splitting `userdata` formats `userdata`. **Never use `sgdisk`** on MediaTek UFS (`sdc`); use [`scripts/gpt_multiboot.py`](scripts/gpt_multiboot.py) to split `userdata` + `multiboot`, then format `/dev/block/by-name/multiboot` as `ext4`.

### 3. Add ROM 2 / ROM 3 *(Zero PC!)*
1. Copy any `X6833B` ROM ZIP into **`/sdcard/MultiBoot_Install/`**.
2. Boot **OrangeFox Recovery** → flash **`X6833B-MultiBoot-v1.3-ROM-Installer.zip`**.
3. Reboot → pick your new ROM in the MultiBoot menu!

> Switching ROMs **never wipes or resets** your other ROMs — every ROM keeps its own apps, accounts, and encrypted `/data` permanently.

---

## Controls

| Action | Control |
| :--- | :--- |
| **Select ROM** *(pauses 7s timer)* | **Vol+ / Vol-** or **Tap Card** |
| **Boot Now** | **Power**, **Double-Tap**, or **TAP TO BOOT SELECTED** |

---

<details>
<summary>Technical Architecture & Repo Files</summary>

- **Chain:** `/init` (KernelSU) → `/init.real` (`x6833b_bootmgr`) → `/init.android` (`first_stage_init`), or `/init` → `/init.android` on Stock non-rooted `boot.img`.
- **Storage:** Collects `FS_IOC_FIEMAP` extents, cleanly unmounts `/mnt/mb`, maps `system_gsi` / `product_gsi` / `system_ext_gsi` / `mb_metadata` / `userdata_gsi` via Linux `dm-linear`, and uses AOSP native `TransformFstabForDsu` for isolated encrypted `/data`.
- **Safety:** `<1ms` `/proc/bootconfig` bypass for Recovery, `fastbootd`, and offline charger; 32B `misc`-only BCB (never touches `0x800 BCAB` or `para`); one-shot `next_boot.cfg`; fail-safe fallthrough to Primary ROM.

- `src/x6833b_bootmgr.c` — Static ARM64 DRM/KMS + `FIEMAP` + `dm-linear` Boot Manager
- `installer/install/` · `installer/rom_flasher/` · `installer/uninstall/` — Recovery ZIPs
- `scripts/gpt_multiboot.py` — Exact 4096B MediaTek GPT splitter
- `scripts/mb_install.sh` — ADB secondary ROM installer helper

</details>
