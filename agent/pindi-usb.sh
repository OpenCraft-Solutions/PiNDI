#!/bin/bash
# PiNDI: the USB drive for recordings (pindi-usb@<partition>.service, started by the udev rule
# 90-pindi-usb.rules when a USB drive with a file system is plugged in, also at boot).
#
#   pindi-usb mount <sda1>     check the file system, mount it at /media/pindi, start pindi-recorder
#   pindi-usb umount <sda1>    stop pindi-recorder, unmount (the drive was pulled, or "Eject" in the web UI)
#
# One drive at a time: another one plugged in while one is in use is left alone. Drives of the system's
# own disk (a Pi booting from USB) are never touched. The file system is checked and repaired before it is
# mounted: recordings end with the power being cut, which leaves FAT and exFAT marked dirty, and lost
# clusters would pile up otherwise.
set -u
MNT=/media/pindi
STATE=/run/pindi-usb # root's: what the web interface shows about the drive
ACTION=${1:-}
NAME=${2:-}
DEV=/dev/$NAME
log() { echo "$*"; }

case "$NAME" in
    ""|*/*|.*) echo "usage: pindi-usb mount|umount <sdXN>" >&2; exit 2 ;;
esac

if [ "$ACTION" = umount ]; then
    if [ "$(findmnt -n -o SOURCE --mountpoint "$MNT" 2>/dev/null)" = "$DEV" ]; then
        systemctl stop pindi-recorder.service
        sync
        umount "$MNT" 2>/dev/null || umount -l "$MNT"
        log "$DEV unmounted from $MNT"
        rm -f "$STATE/drive"
    fi
    exit 0
fi
[ "$ACTION" = mount ] || { echo "usage: pindi-usb mount|umount <sdXN>" >&2; exit 2; }

[ -b "$DEV" ] || { log "$DEV is gone"; exit 0; }
# Not a partition of the disk the system runs from (USB boot), and not mounted already.
disk_of() { local p; p=$(lsblk -n -o PKNAME "$1" 2>/dev/null | head -n 1); echo "${p:-$(basename "$1")}"; }
for sys in / /boot/firmware /boot; do
    src=$(findmnt -n -o SOURCE --mountpoint "$sys" 2>/dev/null) || continue
    case "$src" in /dev/*) ;; *) continue ;; esac
    if [ "$(disk_of "$src")" = "$(disk_of "$DEV")" ]; then
        log "$DEV is on the system's own disk: not used for recordings"
        exit 0
    fi
done
if findmnt -n -S "$DEV" >/dev/null 2>&1; then
    log "$DEV is already mounted: not used for recordings"
    exit 0
fi
if mountpoint -q "$MNT"; then
    log "$DEV not used: $(findmnt -n -o SOURCE --mountpoint "$MNT") is already the recordings drive"
    exit 0
fi

FS_TYPE=$(blkid -o value -s TYPE "$DEV" 2>/dev/null || true)
FS_LABEL=$(blkid -o value -s LABEL "$DEV" 2>/dev/null | tr -d '\n\r' || true)
UID_M=$(id -u pindi-media 2>/dev/null || echo 0)
GID_M=$(id -g pindi-media 2>/dev/null || echo 0)
# Check and repair first (automatic repairs only; never asks).
check() {
    local t=$1; shift
    if command -v "$1" >/dev/null 2>&1; then
        out=$(timeout 600 "$@" "$DEV" 2>&1); rc=$?
        # Exit codes: 0 clean, 1 (fsck.vfat, e2fsck) errors corrected - anything else is logged.
        case "$rc" in
            0) log "$t file system on $DEV checked: clean" ;;
            1) log "$t file system on $DEV checked: repaired"; echo "$out" | tail -n 8 ;;
            *) log "$t file system check on $DEV: exit code $rc"; echo "$out" | tail -n 8 ;;
        esac
    else
        log "$t file system on $DEV: not checked ($1 is not installed)"
    fi
}
case "$FS_TYPE" in
    vfat)
        check FAT fsck.vfat -a -w
        OPTS="uid=$UID_M,gid=$GID_M,umask=0022,flush,noatime,errors=remount-ro,utf8,shortname=mixed"
        TYPE=vfat ;;
    exfat)
        check exFAT fsck.exfat -p
        OPTS="uid=$UID_M,gid=$GID_M,umask=0022,noatime,errors=remount-ro"
        TYPE=exfat ;;
    ntfs)
        OPTS="uid=$UID_M,gid=$GID_M,umask=0022,noatime"
        TYPE=ntfs3 ;;
    ext2|ext3|ext4)
        check "$FS_TYPE" e2fsck -p
        OPTS="noatime"
        TYPE=$FS_TYPE ;;
    *)
        log "$DEV has a file system PiNDI can't record to (${FS_TYPE:-none}): use exFAT, FAT32, NTFS or ext4"
        exit 0 ;;
esac

install -d -m 755 "$MNT" "$STATE"
if ! mount -t "$TYPE" -o "$OPTS" "$DEV" "$MNT"; then
    log "cannot mount $DEV ($FS_TYPE)"
    exit 1
fi
# The recordings folder belongs to the recorder (on FAT, exFAT and NTFS everything does, from the options).
install -d -m 755 "$MNT/PiNDI" 2>/dev/null || mkdir -p "$MNT/PiNDI"
case "$TYPE" in ext*) chown pindi-media:pindi-media "$MNT/PiNDI" ;; esac

disk=$(disk_of "$DEV")
sysattr() { cat "/sys/block/$disk/device/$1" 2>/dev/null | tr -s ' \n' ' ' | sed 's/^ //;s/ $//'; }
model=$(echo "$(sysattr vendor) $(sysattr model)" | sed 's/^ //;s/ $//')
size=$(df -B1 --output=size "$MNT" | tail -n 1 | tr -d ' ')
{
    echo "device=$DEV"
    echo "type=$FS_TYPE"
    echo "label=$FS_LABEL"
    echo "model=$model"
    echo "size=$size"
} > "$STATE/drive.tmp" && mv -f "$STATE/drive.tmp" "$STATE/drive"
log "$DEV ($FS_TYPE${FS_LABEL:+, \"$FS_LABEL\"}${model:+, $model}) mounted at $MNT for recordings"
systemctl start --no-block pindi-recorder.service
exit 0
