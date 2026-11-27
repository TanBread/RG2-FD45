#!/usr/bin/env bash
# smoke-test.sh — RG2-FD45 pipeline smoke test.
#
# Runs the full chain  hello_xr -> OpenXR loader -> monado-service -> Vulkan  and
# reports. With no headset display present, Monado falls back to the Simulated HMD
# and a windowed compositor target — which is exactly what makes this test useful
# before any hardware is attached.
#
# Usage: ./scripts/smoke-test.sh          (default 10 s timed run)
#        HELLO_XR_DURATION_S=30 ./scripts/smoke-test.sh
#
# Verification note: this is TOOLING-level evidence only (docs/01-verification.md).
# It proves the software chain runs; it proves nothing about what a panel shows.
set -u

VR_BASE="${VR_BASE:-$HOME/vr}"
SVC="$VR_BASE/monado/build/src/xrt/targets/service/monado-service"
HX="$VR_BASE/OpenXR-SDK-Source/build/src/tests/hello_xr/hello_xr"
RT="$VR_BASE/monado/build/openxr_monado-dev.json"
IPC="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/monado_comp_ipc"
LOG="${TMPDIR:-/tmp}/rg2-smoke-monado.log"
PHOTO="${HELLO_XR_PHOTO360:-$VR_BASE/media/test360.jpg}"

[ -x "$SVC" ] || { echo "monado-service not built: $SVC (run scripts/bootstrap.sh build)"; exit 1; }
[ -x "$HX" ]   || { echo "hello_xr not built: $HX (run scripts/bootstrap.sh build)"; exit 1; }

# The 360 player needs a photo; its default path is hardcoded to the original
# author's lab layout. Generate a first-run equirect test image (grid + gradient +
# color bars) — also useful as panel-verification material at first light.
if [ ! -f "$PHOTO" ]; then
	mkdir -p "$(dirname "$PHOTO")"
	python3 - "$PHOTO" <<'PYEOF'
import sys
from PIL import Image, ImageDraw
w, h = 2048, 1024
img = Image.new("RGB", (w, h))
d = ImageDraw.Draw(img)
for y in range(h):
    s = int(255 * y / h)
    d.line([(0, y), (w, y)], fill=(s // 3, s // 2, s))
for x in range(0, w, 128):
    d.line([(x, 0), (x, h)], fill=(255, 255, 255))
for y in range(0, h, 128):
    d.line([(0, y), (w, y)], fill=(255, 255, 255))
for i, c in enumerate([(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 255, 255), (0, 0, 0)]):
    d.rectangle([i * w // 5, 0, (i + 1) * w // 5, 120], fill=c)
img.save(sys.argv[1], "JPEG", quality=90)
print("generated test image:", sys.argv[1])
PYEOF
fi

# monado-service registers stdin with epoll: a pipe or tty works, /dev/null does
# not (it aborts with "epoll_ctl(stdin) failed"). Feed it a long-lived pipe.
# A stale socket file left by a dead service fakes readiness and gives
# "Connection refused" — clear it first (only when no service is running).
if ! pgrep -x monado-service >/dev/null 2>&1; then
	rm -f "$IPC"
fi
# XRT_COMPOSITOR_FORCE_XCB: Monado's plain Wayland window target picks a GPU queue
# family that cannot present to Wayland surfaces on NVIDIA ("Queue family (index: 2)
# does not support presentation ops for wayland surfaces" -> VK_ERROR_INITIALIZATION_
# FAILED). Force the X11/XCB target (via XWayland), which presents on the graphics
# queue. The headset direct-mode path is unaffected by this workaround.
XRT_COMPOSITOR_FORCE_XCB=1 "$SVC" < <(sleep 300) > "$LOG" 2>&1 &
SVC_PID=$!
trap 'kill "$SVC_PID" 2>/dev/null; wait "$SVC_PID" 2>/dev/null' EXIT

# Wait until the IPC socket actually ANSWERS a connection, not merely exists.
echo "waiting for monado-service IPC ..."
ok=0
for _ in $(seq 1 60); do
	if [ -S "$IPC" ] && python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1])" "$IPC" 2>/dev/null; then
		ok=1
		break
	fi
	kill -0 "$SVC_PID" 2>/dev/null || break
	sleep 0.5
done
if [ "$ok" != 1 ]; then
	echo "monado-service never opened $IPC — log tail:"
	tail -15 "$LOG"
	exit 1
fi
echo "socket up: $IPC"

echo "=== hello_xr (${HELLO_XR_DURATION_S:-10}s timed run, Vulkan) ==="
HELLO_XR_DURATION_S="${HELLO_XR_DURATION_S:-10}" XR_RUNTIME_JSON="$RT" \
	HELLO_XR_PHOTO360="$PHOTO" timeout 120 "$HX" --graphics vulkan
HX_EXIT=$?
echo "=== hello_xr exit: $HX_EXIT ==="

echo "=== monado-service log highlights ==="
grep -iE 'window|title|ERROR|WARN|target factory|compositor init|system' "$LOG" | head -25
echo "(full service log: $LOG)"

[ "$HX_EXIT" = 0 ] && echo "RESULT: pipeline OK (tooling-level; physical verification still required)"
