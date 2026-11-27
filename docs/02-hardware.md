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

## The hybrid-graphics problem (M0's central question)

On this laptop the G2 must be rendered by the NVIDIA dGPU (Monado direct mode +
DRM lease). The open question: **which GPU is the physical DP/USB-C port wired
to?**

- Wired to NVIDIA → direct route, closest to the proven desktop rigs.
- Wired to Intel iGPU → frames must traverse the iGPU; direct mode may be
  impossible or fragile; may need PRIME offload + lease plumbing, or a
  different port (USB-C dock / DP wired to dGPU).

Determination methods (M0):
1. Plug the G2 in and compare `/sys/class/drm/card*-*/` connector appearance
   across `card0` (likely Intel) vs `card1` (likely NVIDIA).
2. `xrandr --listproviders` / `xrandr --verbose` with the headset attached.
3. NVIDIA lease debug logs during a Monado direct-mode attempt.

Both proven community rigs (Wintch/reverb-g2, AshishKumar4/Project-VR) are
desktop NVIDIA cards. **Nobody has published a G2 + hybrid-laptop + Fedora
bring-up.** Whatever we learn here is a first-class contribution to document.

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
