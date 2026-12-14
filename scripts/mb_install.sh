#!/sbin/sh
# Install any X6833B ROM ZIP (HyperOS 4, OxygenOS 15, HyperOS 3, or AOSP 15-17)
# into /multiboot/roms/<slot_id>/ from OrangeFox/TWRP recovery!
#
# Usage (in recovery adb shell):
#   sh /tmp/mb_install.sh <slot_id> "<Display Name>" "<Subtitle>" <rom.zip> [userdata_gb]
set -eu

SLOT_ID="${1:-}"
ROM_NAME="${2:-}"
ROM_SUB="${3:-Secondary ROM}"
ROM_ZIP="${4:-}"
DATA_GB="${5:-24}"

if [ -z "$SLOT_ID" ] || [ -z "$ROM_NAME" ] || [ -z "$ROM_ZIP" ]; then
    echo "Usage: $0 <slot_id> \"<Display Name>\" \"<Subtitle>\" <rom.zip> [userdata_gb]"
    exit 1
fi
[ -f "$ROM_ZIP" ] || { echo "ERROR: ROM ZIP not found: $ROM_ZIP"; exit 1; }

MB_DEV="/dev/block/by-name/multiboot"
[ -e "$MB_DEV" ] || { echo "ERROR: $MB_DEV not found! Run GPT multiboot setup first."; exit 1; }

mkdir -p /mnt/mb
mount | grep -q " /mnt/mb " || mount -t ext4 "$MB_DEV" /mnt/mb

ROM_DIR="/mnt/mb/roms/${SLOT_ID}"
rm -rf "$ROM_DIR"
mkdir -p "$ROM_DIR"

echo "=== Extracting ROM images from $ROM_ZIP -> $ROM_DIR ==="
for part in system product system_ext; do
    if unzip -l "$ROM_ZIP" "images/${part}.img.gz" >/dev/null 2>&1; then
        echo "  Extracting images/${part}.img.gz -> ${part}.img ..."
        unzip -p "$ROM_ZIP" "images/${part}.img.gz" | gzip -dc > "${ROM_DIR}/${part}.img"
        ls -lh "${ROM_DIR}/${part}.img"
    fi
done

[ -f "${ROM_DIR}/system.img" ] || { echo "ERROR: system.img not extracted from $ROM_ZIP!"; exit 1; }

echo "=== Creating isolated 32 MiB metadata.img (ext4) ==="
dd if=/dev/zero of="${ROM_DIR}/metadata.img" bs=1M count=32 2>/dev/null
mke2fs -t ext4 -F -E nodiscard -b 4096 "${ROM_DIR}/metadata.img" >/dev/null

echo "=== Creating isolated ${DATA_GB} GiB contiguous userdata.img (f2fs+FBEv2 ready) ==="
# Preallocate contiguous blocks (NOT sparse!) so FS_IOC_FIEMAP maps every sector cleanly via dm-linear.
# Leave zeroed so Android vold automatically formats f2fs + inlinecrypt + metadata encryption on first boot!
dd if=/dev/zero of="${ROM_DIR}/userdata.img" bs=16M count=$((DATA_GB * 64)) 2>/dev/null

cat > "${ROM_DIR}/rom.cfg" <<EOF
NAME=${ROM_NAME}
SUBTITLE=${ROM_SUB}
EOF

sync
echo "=== Installed ${ROM_NAME} into ${ROM_DIR} ==="
ls -lh "${ROM_DIR}"
