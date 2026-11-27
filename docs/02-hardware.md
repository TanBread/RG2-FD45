# Hardware notes

## Reference machine (this project's first target)

| | |
|---|---|
| OS | Fedora Linux 45 (KDE Plasma) |
| Kernel | 7.3.4-300.fc45.x86_64 |
| CPU | Intel Arrow Lake-S (with iGPU) |
| dGPU | NVIDIA GB205M — GeForce RTX 5070 Ti Laptop |
| Graphics topology | **Hybrid (Optimus-class): Intel iGPU + NVIDIA dGPU** |
| Headset | HP Reverb G2 (rev TBD), DisplayPort + USB |

## The hybrid-graphics problem (M0's central question) — ANSWERED, pending physical confirm

On this laptop the G2 must be rendered by the NVIDIA dGPU (Monado direct mode + DRM
lease). **User report (2026-11-27): the laptop has two USB-C ports plus HDMI; one USB-C
port is full Thunderbolt-class (DP 1.4/1.5 full throughput) and is wired to the NVIDIA
dGPU, not the Intel iGPU.** That matches the connector map: NVIDIA `card0` owns DP-3,
which is the prime candidate for where the G2 lands.

Consequence: the worst-case (lease plumbing through the iGPU) is off the table. The
path is effectively identical to the proven desktop rigs. Remaining physical check:
plug the G2 into the Thunderbolt port and confirm the connector that activates in
`/sys/class/drm/` is `card0-DP-3`, then attempt a Monado direct-mode lease.

**Hardware chain is proven:** the G2 ran on this exact laptop during the WMR era
(Windows, before Microsoft removed WMR). The headset, cable, and adapters are known
good — every failure from here is software.

⚠️ **Test-environment caveat:** the NVIDIA driver on this machine has a history.
The kernel modules were locally built (`@commandline` kmods, possibly carrying the
user's out-of-tree dma-buf modifications), and KDE began rejecting display
configurations ("Couldn't apply display configuration: The driver rejected the
output configuration" — secondary monitor dies after boot). Decision taken
2026-11-27: full stock reinstall via `~/Documents/Default Project/reinstall-nvidia.sh`
(maintenance script, outside this repo) — stack removed and rebuilt from the
negativo17 `fedora-nvidia` repo, akmods builds for kernels 7.3.3/7.3.4/7.3.6.
Forensics: the script records the module `srcversion` before/after — a difference
proves the old build was modified. **Kernel 7.3.6 had no NVIDIA kmod at all**,
a footgun for the next boot regardless of everything else.

**Driver-source footgun on this machine:** both the negativo17 `fedora-nvidia`
repo and `rpmfusion-nonfree-nvidia-driver` are enabled. Two NVIDIA sources can
drift apart after updates; once stable, disable one (prefer keeping negativo17,
which is the currently installed source and tracks new drivers fastest).

## HP Reverb G2 USB topology quirks (inherited knowledge)

- The headset enumerates as HP VID `03f0`; G2 PID `0580` (Omnicept: `0680`).
- Panel and headset audio share a **marginal USB2 contact** — a flaky boot is
  often just a connector. Reseat before debugging software (see
  `docs/01-verification.md` anti-pattern 3).
- USB port choice matters on laptops; powered hubs/ports vary. Record which
  physical port works here.
- Controllers can bond to a host Bluetooth adapter on Linux; pairing brand-new
  controllers to the headset's own radio still requires Oasis on Windows.

## M0 recon findings (2026-11-26, `scripts/recon.sh`)

Status: **UNVERIFIED** (tooling only — headset was not connected).

**Machine identity:** Acer Predator Helios 16 (PHN16-71) class laptop, Arrow Lake,
hybrid graphics, Wayland/KDE session. Secure Boot disabled (no MOK friction for
akmods). Host Bluetooth is Intel AX211 (relevant for M2 controller bonding).

**NVIDIA:** driver `620.73.04`, `nvidia_drm.modeset=Y`, `fbdev=Y` — the lease/direct-
mode prerequisites are in place. ⚠️ The community patches pin `595.71.05` and target
kernel 6.12; this is `620.x` on kernel 7.3. Every vendored series needs a rebase or
re-verification here. In particular Wintch's NVIDIA EDID bit-depth fix (their `0004`,
the 90 Hz enabler) may already be fixed upstream in 620.x — must be *tested*, not
assumed, per `docs/01-verification.md`.

**DRM connector map (the hybrid-graphics answer, partially):**

```
card0 = nvidia : DP-3, HDMI-A-1
card1 = i915   : DP-1, DP-2, eDP-1 (laptop panel)
```

- The G2 is DisplayPort-only → **HDMI-A-1 is out**.
- Prime candidate: **card0-DP-3** (NVIDIA) if the USB-C/Mini-DP port routes there.
- Risk case: DP-1/DP-2 on the Intel iGPU — direct mode may then need lease plumbing
  through i915, which no G2 rig has ever published.
- Confirmation method: plug the G2 in, see which connector goes from `disconnected`
  to `connected` in `/sys/class/drm/`, then attempt a Monado direct-mode lease.

**Vulkan:** instance 1.4.350, exposes `VK_EXT_acquire_drm_display`,
`VK_EXT_direct_mode_display`, `VK_KHR_display` — the direct-mode/lease primitives the
Monado compositor needs. Gamescope WSI layer present (useful for Steam titles).

**Tooling state:** Steam installed (with `60-steam-vr.rules` udev); Monado, xrizer,
hello_xr **not installed** (M1 work). No WMR/Monado udev rules yet.

**USB:** headset not connected. Devices seen and *not* the headset (do not be fooled):
- `0408:4059 Quanta ACER FHD User Facing` — laptop webcam exposing 4 UVC interfaces;
  superficially resembles the G2's 4-camera pod but is not it (G2 = VID `03f0`).
- `1235:801c Focusrite Scarlett Solo` — USB audio interface.
- `2109:0100 VIA Labs USB-C dongle` (Billboard class) — a dock/hub is in the chain.

**Reference clones** (in `vendor/`, git-ignored):
- `Wintch/reverb-g2` @ `5d6ee13f84d9`
- `AshishKumar4/monado-wmr` @ `431ee47b8956`

## Out-of-bounds hardware

- NVIDIA patch files present in the parent working directory
  (`0001-nvidia-drm-*.patch`) are **unrelated GPU driver modifications and are
  not part of this project.** Do not touch, vendor, or build them here.
