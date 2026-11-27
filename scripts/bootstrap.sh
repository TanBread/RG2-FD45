#!/usr/bin/env bash
# bootstrap.sh — RG2-FD45: take a fresh Fedora 45 install to a built G2 VR stack.
#
#   ./scripts/bootstrap.sh            everything (deps + sources + build + system)
#   ./scripts/bootstrap.sh deps       dnf packages only
#   ./scripts/bootstrap.sh sources    clone upstream at pinned SHAs, apply patch series
#   ./scripts/bootstrap.sh build      compile basalt / monado / hello_xr / xrizer
#   ./scripts/bootstrap.sh system     udev rules + wireplumber conf (needs sudo)
#
# Fedora 45 port of Wintch/reverb-g2 scripts/bootstrap-lab.sh (MIT, brunduk).
# Deliberate differences:
#   * dnf instead of apt; Fedora package names.
#   * NO NVIDIA driver step. This project never installs or replaces a GPU driver.
#     The proven 90 Hz NVIDIA patches (patches/nvidia/) are deferred — see
#     patches/SOURCES.md. The machine's driver (620.x) may already contain the fixes.
#   * udev rules use TAG+="uaccess" (Fedora/logind) instead of Debian's plugdev group.
#   * udev/wireplumber live in the 'system' step, separate from build deps.
#
# Run as your normal user; the script escalates with sudo only where needed.
# The source trees live in $VR_BASE (default: ~/vr). Building as root leaves
# root-owned trees you cannot rebuild or delete — don't.

set -u

REPO_DIR="$(cd "$(dirname "$0")/.." && pwd)"
BASE="${VR_BASE:-$HOME/vr}"
SUDO="sudo"
[ "$(id -u)" = "0" ] && { echo "Run as your normal user, not root (builds must not be root-owned)." >&2; exit 1; }

hr() { printf '%s\n' "### $1"; }

# --- Step: dependencies --------------------------------------------------------------------
do_deps() {
	hr "dnf build/runtime dependencies"
	$SUDO dnf install -y \
		git curl ca-certificates gcc gcc-c++ make cmake ninja-build meson pkgconf-pkg-config glslang \
		vulkan-loader-devel vulkan-tools vulkan-validation-layers \
		eigen3-devel libusb1-devel systemd-devel hidapi-devel \
		libglvnd-devel libX11-devel libxcb-devel libXrandr-devel libXxf86vm-devel \
		wayland-devel wayland-protocols-devel libdrm-devel \
		ffmpeg-free-devel opencv-devel boost-devel tbb-devel fmt-devel SDL2-devel python3-pillow \
		bzip2-devel lz4-devel openssl-devel libepoxy-devel yaml-cpp-devel sqlite-devel \
		clang-devel glslc xrandr pciutils usbutils time || return 1
	# Fedora name notes (from the Debian originals):
	#   libudev-dev -> systemd-devel   libgl/glX/glVnd -> libglvnd-devel
	#   glslang-tools -> glslang       glslc -> glslc (its own package here; shaderc is
	#     source-only on fc45)         libclang-dev -> clang-devel
	#   libav{codec,format,util} + libswscale -> ffmpeg-free-devel (RPM Fusion's
	#     ffmpeg-devel also satisfies this if you have RPM Fusion)
	#
	# libdrm-devel is NOT optional even though nothing fails without it. Monado's logic is
	#   XRT_HAVE_WAYLAND DEPENDS WAYLAND_FOUND WAYLAND_SCANNER_FOUND WAYLAND_PROTOCOLS_FOUND LIBDRM_FOUND
	# so without libdrm-devel the WHOLE of Wayland drops out — and with it XRT_HAVE_WAYLAND_DIRECT,
	# which is the DRM lease backend. cmake says nothing: it just leaves the options OFF and
	# builds anyway. The symptom shows up much later, at runtime:
	#   "Could not find target factory with identifier 'direct_wayland'"
	# so the failure is silent at build time and only visible at runtime.
	#
	# SDL2-devel: Monado's debug GUI / compositor mirror (XRT_FEATURE_DEBUG_GUI) silently
	# needs SDL2, not GLFW as its symbol names suggest — cmake leaves the feature off with
	# no error if it's missing. Cost the original project a rebuild cycle to find.
}

# --- Step: source trees --------------------------------------------------------------------
# We clone upstream and apply our patches rather than vendoring whole trees: the bundle
# stays in the kilobytes and it is obvious exactly what we changed. The SHAs are the exact
# bases the patches were generated and tested against (patches/SOURCES.md).
clone_at() {   # url dir sha
	local url="$1" dir="$2" sha="$3"
	if [ -d "$dir/.git" ]; then
		echo "    $dir already exists, leaving the clone alone"
		return 0
	fi
	git clone "$url" "$dir" || return 1
	git -C "$dir" checkout -B rg2-fd45 "$sha" || return 1
	# git am needs a committer identity inside the fresh clone (the patches' *authors*
	# are preserved from the .patch files; the committer is whoever applies them).
	git -C "$dir" config user.name  "${GIT_COMMITTER_NAME:-$(git -C "$REPO_DIR" config user.name 2>/dev/null || echo 'RG2-FD45 bootstrap')}"
	git -C "$dir" config user.email "${GIT_COMMITTER_EMAIL:-$(git -C "$REPO_DIR" config user.email 2>/dev/null || echo 'bootstrap@rg2-fd45.invalid')}"
}

# apply_series <dir> <series> <base-sha>: apply patches/<series>/applies-on-base.txt in
# order, each with `git am` and then `git am -3`, the way the list was generated. `# SKIP`
# lines are patches that do not apply on the pinned base and are left out. Safe to re-run:
# a tree already tagged bootstrap-<series> is left alone; otherwise the tree is reset hard
# to <base-sha> first, so a previous partial failure cannot poison the retry.
apply_series() {
	local dir="$1" series="$2" base="${3:-}"
	local list="$REPO_DIR/patches/$series/applies-on-base.txt" line n=0 skipped
	[ -f "$list" ] || { echo "    missing $list" >&2; return 1; }
	if git -C "$dir" rev-parse -q --verify "refs/tags/bootstrap-$series" >/dev/null; then
		echo "    $dir already carries the $series patches (tag bootstrap-$series), skipping"
		return 0
	fi
	[ -d "$dir/.git/rebase-apply" ] && git -C "$dir" am --abort
	# An earlier failed run may have left commits on the branch; start from base again.
	if [ -n "$base" ]; then
		git -C "$dir" checkout -q -B rg2-fd45 "$base" || return 1
	fi
	# git am needs a committer identity in the tree (idempotent re-runs skip clone_at).
	git -C "$dir" config user.name  "${GIT_COMMITTER_NAME:-$(git -C "$REPO_DIR" config user.name 2>/dev/null || echo 'RG2-FD45 bootstrap')}"
	git -C "$dir" config user.email "${GIT_COMMITTER_EMAIL:-$(git -C "$REPO_DIR" config user.email 2>/dev/null || echo 'bootstrap@rg2-fd45.invalid')}"
	while IFS= read -r line; do
		case "$line" in '#'*|'') continue ;; esac
		if ! git -C "$dir" am -q "$REPO_DIR/patches/$series/$line" >/dev/null 2>&1; then
			git -C "$dir" am --abort 2>/dev/null
			git -C "$dir" am -q -3 "$REPO_DIR/patches/$series/$line" || {
				git -C "$dir" am --abort 2>/dev/null
				echo "    $line is listed as applying but did not: regenerate $list" >&2
				return 1
			}
		fi
		n=$((n + 1))
	done < "$list"
	skipped=$(grep -c '^# SKIP ' "$list" || true)
	git -C "$dir" tag "bootstrap-$series"
	echo "    applied $n $series patches"
	if [ "$skipped" -gt 0 ]; then
		echo "    !! $skipped $series patches do NOT apply on this base and were left out (# SKIP in"
		echo "       $list). See patches/monado/README.md (How the series is applied; unapplied/)."
	fi
}

do_sources() {
	mkdir -p "$BASE"
	cd "$BASE" || exit 1

	hr "Monado"
	clone_at https://gitlab.freedesktop.org/monado/monado.git monado \
		735e29e4e7552b254528dbb20e0e96ec8f32368c || return 1
	apply_series monado monado 735e29e4e7552b254528dbb20e0e96ec8f32368c || return 1

	hr "Basalt (SLAM)"
	clone_at https://gitlab.freedesktop.org/mateosss/basalt.git basalt \
		df6e970c8da7636eb401a09e3317fbeaaf829b9a || return 1
	git -C basalt submodule update --init --recursive || return 1
	apply_series basalt basalt df6e970c8da7636eb401a09e3317fbeaaf829b9a || return 1

	hr "OpenXR-SDK-Source (hello_xr + 360/VR180 player)"
	clone_at https://github.com/KhronosGroup/OpenXR-SDK-Source.git OpenXR-SDK-Source \
		c610211f38f4e1e4ac811ced6135e144eedc7cf2 || return 1
	apply_series OpenXR-SDK-Source hello_xr-player c610211f38f4e1e4ac811ced6135e144eedc7cf2 || return 1

	hr "xrizer (OpenVR on OpenXR, for SteamVR titles)"
	clone_at https://github.com/Supreeeme/xrizer.git xrizer \
		6c3e45f4c18b014a7aba87282ee0677306315052 || return 1
	apply_series xrizer xrizer 6c3e45f4c18b014a7aba87282ee0677306315052 || return 1
}

# --- Step: build ---------------------------------------------------------------------------
do_build() {
	cd "$BASE" || { echo "$BASE does not exist, run '$0 sources' first" >&2; exit 1; }

	# Without this a failing cmake gets swallowed by a pipe and the script exits 0 with
	# half the tree unbuilt (it happened upstream: hello_xr silently skipped). Each step
	# aborts explicitly.
	local step
	step() { local what="$1"; shift; "$@" || { echo "FAILED: $what" >&2; return 1; }; }

	# Bounded parallelism: unbounded ninja on a 24-core CPU launched ~26 cc1plus at
	# 1-1.6 GiB each -> 30+ GiB RAM, swap pegged at 100%, system freeze (2026-11-27).
	# Memory budget: keep the build under ~16 GiB (user constraint) -> ~10 jobs at
	# ~1.5 GiB worst case each. Override with NINJA_JOBS=<n>.
	local jobs="${NINJA_JOBS:-10}"

	hr "Basalt"
	step "cmake basalt" cmake -S basalt -B basalt/build -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DBASALT_INSTANTIATIONS_DOUBLE=OFF || return 1
	step "ninja basalt" ninja -j "$jobs" -C basalt/build || return 1

	hr "Monado"
	step "cmake monado" cmake -S monado -B monado/build -GNinja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
		-DXRT_HAVE_BASALT=ON -DXRT_FEATURE_SERVICE=ON -DXRT_FEATURE_DEBUG_GUI=ON || return 1
	step "ninja monado" ninja -j "$jobs" -C monado/build || return 1
	echo "    XRT_FEATURE_DEBUG_GUI=ON: run monado-service with XRT_DEBUG_GUI=1 for a live"
	echo "    compositor mirror + timing panels (needs SDL2-devel). Layout persists in"
	echo "    ~/.config/monado/imgui.ini after the first run."

	hr "hello_xr (360/VR180 player)"
	step "cmake hello_xr" cmake -S OpenXR-SDK-Source -B OpenXR-SDK-Source/build -GNinja \
		-DBUILD_TESTS=ON -DBUILD_API_LAYERS=OFF -DBUILD_CONFORMANCE_TESTS=OFF || return 1
	step "ninja hello_xr" ninja -j "$jobs" -C OpenXR-SDK-Source/build hello_xr || return 1

	hr "xrizer"
	# shellcheck disable=SC1091
	[ -f "$HOME/.cargo/env" ] && . "$HOME/.cargo/env"
	if ! command -v cargo >/dev/null; then
		echo "    cargo not found — installing rustup (user-local, no root)"
		curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain stable || return 1
		# shellcheck disable=SC1091
		[ -f "$HOME/.cargo/env" ] && . "$HOME/.cargo/env"
	fi
	command -v cargo >/dev/null || { echo "FAILED: still no cargo after rustup install" >&2; return 1; }
	# xbuild (xrizer's own alias) lays out the runtime directory; extra args go to cargo.
	# static-openxr: nothing on this system registers libopenxr_loader.so with ldconfig,
	# so the dynamic loader lookup fails (upstream note docs/06, T063).
	(cd xrizer && step "cargo xbuild xrizer" cargo xbuild --release -j "$jobs" --features static-openxr) || return 1
	echo "    point openvrpaths.vrpath's runtime at $BASE/xrizer/target/release"

	hr "Launcher scripts"
	cp "$REPO_DIR/scripts/launch/jack-in.sh" "$REPO_DIR/scripts/launch/play360.sh" "$BASE/"
	chmod +x "$BASE"/*.sh
	echo
	echo "    jack-in.sh finds the trees on its own (VR_BASE) and snapshots the monitor"
	echo "    layout before touching any CRTC, so there are no hardcoded video outputs."
	echo "    If your headset is not on DP-0, pass HMD_OUTPUT=DP-x."
}

# --- Step: system (udev + wireplumber) -----------------------------------------------------
do_system() {
	hr "udev rules (Fedora: TAG+=uaccess, no plugdev)"
	$SUDO cp "$REPO_DIR"/system/udev/7*.rules /etc/udev/rules.d/ || return 1
	$SUDO udevadm control --reload-rules || return 1
	# Rule 71 matches ACTION=="add": without a trigger, devices already plugged in keep
	# their old permissions and autosuspend until the next replug or reboot.
	$SUDO udevadm trigger --subsystem-match=usb --subsystem-match=hidraw --action=add || return 1

	hr "WirePlumber rule: silence the headset audio reconnect popup"
	mkdir -p "$HOME/.config/wireplumber/wireplumber.conf.d"
	cp "$REPO_DIR/system/wireplumber/51-disable-reverb-headset-audio.conf" \
		"$HOME/.config/wireplumber/wireplumber.conf.d/" || return 1
	echo "    (run 'systemctl --user restart wireplumber' in your desktop session to apply)"
}

case "${1:-all}" in
	deps)    do_deps ;;
	sources) do_sources ;;
	build)   do_build ;;
	system)  do_system ;;
	all)
		do_deps    || exit 1
		do_sources || exit 1
		do_build   || exit 1
		do_system  || exit 1
		echo
		echo "=== Stack built. Next: plug in the headset and run scripts/recon.sh --save ==="
		echo "THEN first light: VR_BASE=$BASE $BASE/jack-in.sh 3dof   (and LOOK at the panel)"
		;;
	*) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
