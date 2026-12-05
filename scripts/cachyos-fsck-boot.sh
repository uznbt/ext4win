#!/usr/bin/env bash
# cachyos-fsck-boot.sh - atur GRUB CachyOS agar e2fsck read-only berjalan
# sebelum root di-mount saat reboot.
#
# Pemakaian:
#   sudo bash cachyos-fsck-boot.sh enable
#   sudo bash cachyos-fsck-boot.sh status
#   sudo bash cachyos-fsck-boot.sh disable
#
# Script ini hanya mengubah GRUB_CMDLINE_LINUX_DEFAULT di /etc/default/grub
# dan meregenerasi /boot/grub/grub.cfg. Partisi ext4 tidak disentuh.

set -euo pipefail
export LC_ALL=C

GRUB_FILE="${GRUB_FILE:-/etc/default/grub}"
GRUB_CFG="${GRUB_CFG:-/boot/grub/grub.cfg}"
MKINITCPIO_CONF="${MKINITCPIO_CONF:-/etc/mkinitcpio.conf}"
STATE_FILE="${STATE_FILE:-${GRUB_FILE}.ext4win.state}"

PARAMS_SYSTEMD=(fsck.mode=force fsck.repair=no systemd.show_status=yes plymouth.enable=0)
PARAMS_BUSYBOX=(fsck.mode=skip break=premount systemd.show_status=yes plymouth.enable=0)
MANAGED_KEYS='fsck\.mode|fsck\.repair|systemd\.show_status|plymouth\.enable|break'

TMP_DIR=""

cleanup() {
    if [ -n "$TMP_DIR" ]; then
        rm -rf "$TMP_DIR"
    fi
}
trap cleanup EXIT

die() { printf 'ERROR: %s\n' "$*" >&2; exit 1; }
info() { printf '%s\n' "$*"; }
warn() { printf 'PERINGATAN: %s\n' "$*" >&2; }

usage() {
    cat <<'EOF'
Pemakaian:
  sudo bash cachyos-fsck-boot.sh enable    # aktifkan pemeriksaan saat reboot
  sudo bash cachyos-fsck-boot.sh status    # lihat konfigurasi saat ini
  sudo bash cachyos-fsck-boot.sh disable   # kembalikan konfigurasi semula

Script ini hanya mengubah GRUB. Partisi ext4 tidak disentuh.
EOF
}

require_root() {
    [ "$(id -u)" -eq 0 ] || die "jalankan dengan sudo/root."
}

require_tools() {
    command -v grub-mkconfig >/dev/null 2>&1 || die "grub-mkconfig tidak ditemukan."
    [ -f "$GRUB_FILE" ] || die "$GRUB_FILE tidak ditemukan."
}

detect_mode() {
    [ -f "$MKINITCPIO_CONF" ] || die "$MKINITCPIO_CONF tidak ditemukan."
    local hooks
    hooks="$(grep -E '^HOOKS=' "$MKINITCPIO_CONF" | tail -n1 || true)"
    [ -n "$hooks" ] || die "baris HOOKS= tidak ditemukan di $MKINITCPIO_CONF."
    if [[ "$hooks" == *systemd* ]]; then
        printf 'systemd'
    else
        printf 'busybox'
    fi
}

get_current_value() {
    local line value
    line="$(grep -E '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE" | tail -n1 || true)"
    [ -n "$line" ] || return 0
    value="${line#*=}"
    if [[ "$value" == \"*\" && "$value" == *\" ]]; then
        value="${value:1:${#value}-2}"
    elif [[ "$value" == \'*\' && "$value" == *\' ]]; then
        value="${value:1:${#value}-2}"
    fi
    printf '%s' "$value"
}

strip_managed() {
    printf '%s\n' "$1" \
        | sed -E "s/(^|[[:space:]])(${MANAGED_KEYS})=[^[:space:]]*/\1/g" \
        | sed -E 's/[[:space:]]+/ /g; s/^ //; s/ $//'
}

append_params() {
    local base="$1"
    shift
    printf '%s %s\n' "$base" "$*" \
        | sed -E 's/[[:space:]]+/ /g; s/^ //; s/ $//'
}

set_default_value() {
    local value="$1" tmp newline
    tmp="$(mktemp)"
    newline="GRUB_CMDLINE_LINUX_DEFAULT=\"${value}\""
    GRUB_NEW_LINE="$newline" awk '
        BEGIN { newline = ENVIRON["GRUB_NEW_LINE"]; done = 0 }
        /^GRUB_CMDLINE_LINUX_DEFAULT=/ && !done { print newline; done = 1; next }
        { print }
    ' "$GRUB_FILE" > "$tmp"
    if ! grep -qE '^GRUB_CMDLINE_LINUX_DEFAULT=' "$GRUB_FILE"; then
        printf '\n%s\n' "$newline" >> "$tmp"
    fi
    cat "$tmp" > "$GRUB_FILE"
    rm -f "$tmp"
}

apply_grub() {
    local value="$1"
    cp -a "$GRUB_FILE" "$TMP_DIR/grub"
    if [ -f "$GRUB_CFG" ]; then
        cp -a "$GRUB_CFG" "$TMP_DIR/grub.cfg"
    fi

    if ! set_default_value "$value"; then
        cp -a "$TMP_DIR/grub" "$GRUB_FILE"
        die "gagal menulis $GRUB_FILE; konfigurasi dikembalikan."
    fi

    if ! grub-mkconfig -o "$GRUB_CFG"; then
        cp -a "$TMP_DIR/grub" "$GRUB_FILE"
        if [ -f "$TMP_DIR/grub.cfg" ]; then
            cp -a "$TMP_DIR/grub.cfg" "$GRUB_CFG"
        fi
        die "grub-mkconfig gagal; konfigurasi dikembalikan."
    fi
}

root_uuid() {
    local uuid src
    uuid="$(findmnt -n -o UUID / 2>/dev/null || true)"
    if [ -z "$uuid" ]; then
        src="$(findmnt -n -o SOURCE / 2>/dev/null || true)"
        if [ -n "$src" ]; then
            uuid="$(blkid -s UUID -o value "$src" 2>/dev/null || true)"
        fi
    fi
    printf '%s' "$uuid"
}

show_status() {
    local mode current uuid
    mode="$(detect_mode)"
    current="$(get_current_value)"
    uuid="$(root_uuid)"

    info "Mode initramfs : $mode"
    info "File GRUB      : $GRUB_FILE"
    info "File grub.cfg  : $GRUB_CFG"
    info "Nilai sekarang :"
    info "  GRUB_CMDLINE_LINUX_DEFAULT=\"$current\""

    if [ -f "$STATE_FILE" ]; then
        info "State backup   : $STATE_FILE (ada)"
        info "  nilai asli   : $(cat "$STATE_FILE")"
    else
        info "State backup   : belum ada (enable belum dijalankan)"
    fi

    if [ -f "$GRUB_CFG" ]; then
        info "Baris fsck di grub.cfg:"
        grep -nE 'fsck\.mode|fsck\.repair|break=premount' "$GRUB_CFG" || info "  (tidak ada)"
    fi

    if [ "$mode" = "busybox" ]; then
        if [ -n "$uuid" ]; then
            info "Perintah e2fsck di initramfs:"
            info "  e2fsck -fn /dev/disk/by-uuid/$uuid"
        else
            info "UUID root tidak terdeteksi; jalankan 'lsblk -f' di initramfs."
        fi
    fi
}

cmd_enable() {
    local mode current new uuid
    mode="$(detect_mode)"
    current="$(get_current_value)"
    TMP_DIR="$(mktemp -d)"

    if [ ! -f "$STATE_FILE" ]; then
        printf '%s\n' "$current" > "$STATE_FILE"
        chmod 600 "$STATE_FILE"
        info "Backup nilai asli disimpan di $STATE_FILE"
    else
        info "State backup sudah ada; nilai asli tidak ditimpa."
    fi

    new="$(strip_managed "$current")"
    if [ "$mode" = "systemd" ]; then
        new="$(append_params "$new" "${PARAMS_SYSTEMD[@]}")"
    else
        new="$(append_params "$new" "${PARAMS_BUSYBOX[@]}")"
    fi

    info "Mode initramfs : $mode"
    info "GRUB baru      : GRUB_CMDLINE_LINUX_DEFAULT=\"$new\""
    apply_grub "$new"
    info "grub.cfg berhasil diregenerasi."

    if ! grep -qE 'fsck\.mode|break=premount' "$GRUB_CFG"; then
        warn "parameter fsck tidak terlihat di $GRUB_CFG; periksa manual."
    fi

    if [ "$mode" = "systemd" ]; then
        info ""
        info "Saat reboot, systemd-fsck akan menjalankan e2fsck -f -n"
        info "sebelum root di-mount. fsck.repair=no = read-only."
        info "Kalau ada error, boot bisa berhenti di emergency; jangan -fy."
    else
        uuid="$(root_uuid)"
        info ""
        info "Saat reboot, initramfs akan berhenti di shell SEBELUM root di-mount."
        info "Jalankan:"
        if [ -n "$uuid" ]; then
            info "  e2fsck -fn /dev/disk/by-uuid/$uuid"
        else
            info "  lsblk -f"
            info "  e2fsck -fn /dev/disk/by-uuid/<UUID>"
        fi
        info "lalu 'exit' untuk melanjutkan boot."
        info "Ini read-only; tidak ada auto-repair."
    fi

    info ""
    info "Kalau output kurang terlihat, hapus 'quiet splash loglevel=3'"
    info "dari GRUB_CMDLINE_LINUX_DEFAULT untuk boot verifikasi ini."
    info "Setelah selesai: sudo bash $0 disable"
}

cmd_disable() {
    local current new
    TMP_DIR="$(mktemp -d)"

    if [ -f "$STATE_FILE" ]; then
        new="$(cat "$STATE_FILE")"
        info "Mengembalikan nilai GRUB sebelum enable."
        info "Perubahan manual pada GRUB_CMDLINE_LINUX_DEFAULT setelah enable"
        info "akan ikut dikembalikan; edit manual jika ada perubahan lain."
    else
        current="$(get_current_value)"
        new="$(strip_managed "$current")"
        warn "State backup tidak ada; hanya parameter fsck yang dihapus."
    fi

    apply_grub "$new"
    rm -f "$STATE_FILE"
    info "GRUB dikembalikan dan grub.cfg diregenerasi."
}

main() {
    [ $# -ge 1 ] || { usage; exit 2; }

    case "$1" in
        enable|disable|status) ;;
        -h|--help|help) usage; exit 0 ;;
        *) usage; die "aksi tidak dikenal: $1" ;;
    esac

    require_root
    require_tools

    case "$1" in
        enable) cmd_enable ;;
        disable) cmd_disable ;;
        status) show_status ;;
    esac
}

main "$@"
