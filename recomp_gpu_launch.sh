#!/usr/bin/env bash
set -euo pipefail
HAS_NV=0
HAS_DGPU=0
for card in /sys/class/drm/card[0-9]*; do
    [[ -f "$card/device/vendor" ]] || continue
    VENDOR=$(cat "$card/device/vendor" 2>/dev/null || true)
    BOOT=$(cat "$card/device/boot_vga" 2>/dev/null || echo "0")
    if [[ "$VENDOR" == "0x10de" ]]; then
        HAS_NV=1
    elif [[ "$BOOT" == "0" && ( "$VENDOR" == "0x1002" || "$VENDOR" == "0x8086" ) ]]; then
        HAS_DGPU=1
    fi
done
if [[ "$HAS_NV" -eq 1 ]]; then
    export __NV_PRIME_RENDER_OFFLOAD=1
    export __GLX_VENDOR_LIBRARY_NAME=nvidia
    export __VK_LAYER_NV_optimus=NVIDIA_only
elif [[ "$HAS_DGPU" -eq 1 ]]; then
    export DRI_PRIME=1
fi
exec "$@"
