#!/usr/bin/env bash
# RG2-FD45 M0 recon — read-only survey of the machine and headset state.
# Run with the G2 plugged in (both DisplayPort and USB) for the fullest report.
# Usage: ./scripts/recon.sh [--save]   (--save writes reports/recon-<timestamp>.txt)
set -u

SAVE=0
[ "${1:-}" = "--save" ] && SAVE=1

hr()  { printf '%s\n' "------------------------------------------------------------"; }
sec() { hr; printf '## %s\n' "$1"; }
have(){ command -v "$1" >/dev/null 2>&1; }

{
sec "RG2-FD45 recon — $(date -Is)"
echo "Host: $(hostname)  User: $(id -un)  Groups: $(id -Gn)"

sec "OS / kernel"
grep -E '^(NAME|VERSION)=' /etc/os-release 2>/dev/null
uname -a
echo "cmdline: $(cat /proc/cmdline 2>/dev/null)"
if have mokutil; then echo "secure boot: $(mokutil --sb-state 2>/dev/null | head -1)"; fi

sec "Session"
echo "XDG_SESSION_TYPE=${XDG_SESSION_TYPE:-unknown}  XDG_CURRENT_DESKTOP=${XDG_CURRENT_DESKTOP:-unknown}"
echo "WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-none}  DISPLAY=${DISPLAY:-none}"

sec "GPUs (lspci)"
lspci 2>/dev/null | grep -Ei 'vga|3d|display' || echo "lspci unavailable"

sec "DRM devices"
ls -l /dev/dri/ 2>/dev/null || echo "no /dev/dri"
for c in /sys/class/drm/card[0-9]; do
  [ -e "$c/device/driver" ] && echo "$(basename "$c"): driver -> $(basename "$(readlink -f "$c/device/driver")")"
done
echo "--- connectors ---"
ls -d /sys/class/drm/card*-*/ 2>/dev/null | sed 's#.*/\(card[^/]*\)/#\1#' | sort

sec "NVIDIA driver"
if have nvidia-smi; then nvidia-smi --query-gpu=name,driver_version --format=csv,noheader 2>/dev/null; fi
[ -d /sys/module/nvidia ] && echo "nvidia module loaded: $(modinfo nvidia 2>/dev/null | awk '/^version:/{print $2}')"
echo "nvidia_drm modeset: $(cat /sys/module/nvidia_drm/parameters/modeset 2>/dev/null || echo 'nvidia_drm not loaded')"
echo "nvidia_drm fbdev:   $(cat /sys/module/nvidia_drm/parameters/fbdev 2>/dev/null || echo '-')"
echo "loaded display modules: $(lsmod | awk 'NR>1{print $1}' | grep -E '^(nvidia|nouveau|i915|xe)$' | tr '\n' ' ')"

sec "Headset USB (HP VID 03f0 — G2 PID 0580, Omnicept 0680)"
if have lsusb; then
  lsusb | grep -iE '03f0|mixed reality|hewlett' || echo "no HP/WMR USB device found — is the headset plugged in?"
  echo "--- full USB tree (topology matters for the G2) ---"
  lsusb -t 2>/dev/null
else
  echo "lsusb unavailable"
fi

sec "hidraw / udev"
ls -l /dev/hidraw* 2>/dev/null || echo "no hidraw devices"
grep -rslE 'wmr|monado|03f0|hidraw' /etc/udev/rules.d/ /usr/lib/udev/rules.d/ 2>/dev/null || echo "no wmr/monado udev rules found"

sec "XR / graphics tooling"
for t in monado-service monado-cli steam xrizer hello_xr vulkaninfo glxinfo; do
  have "$t" && echo "$t: $(command -v "$t")" || echo "$t: not installed"
done
if have vulkaninfo; then
  echo "--- vulkaninfo summary ---"
  vulkaninfo --summary 2>/dev/null | sed -n '1,40p'
fi

sec "Audio (headset speakers appear as a USB audio device)"
cat /proc/asound/cards 2>/dev/null || echo "no ALSA cards"

sec "Verdicts"
echo "UNVERIFIED (tooling only) — physical checks require the headset on, see docs/01-verification.md"
} | if [ "$SAVE" = 1 ]; then
      mkdir -p "$(dirname "$0")/../reports"
      OUT="$(dirname "$0")/../reports/recon-$(date +%Y%m%d-%H%M%S).txt"
      tee "$OUT"
      echo "[saved to $OUT]"
    else
      cat
    fi
