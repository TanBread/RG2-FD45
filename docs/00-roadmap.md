# RG2-FD45 Roadmap

## M0 — Hardware recon & bring-up (in progress)

Goal: know exactly what we're dealing with before compiling anything.

- [x] Machine survey script (`scripts/recon.sh`)
- [x] NVIDIA driver version + `nvidia_drm.modeset` state (620.73.04, modeset=Y — see
      `docs/02-hardware.md` M0 findings; note the version gap vs. the pinned 595.x)
- [~] Determine which GPU drives the physical DP/USB-C port the G2 uses
      (**answered by user report**: the full-throughput Thunderbolt USB-C port is
      wired to the NVIDIA dGPU → `card0-DP-3`; physical connector check still pending)
- [ ] G2 detected on USB (HP VID `03f0`, G2 PID `0580`; Omnicept `0680`) — ✅ USB side
      fully enumerates (QHMD + audio + **USB3 camera/IMU pod**). ❌ DP side completely
      dark (no HPD anywhere, HP logo never lights) — bisected to the headset's DP path
      (cable/DP conductors suspected), see `docs/03-findings.md` F-005. **Blocked on:
      replacement G2 cable or cross-machine cable test.**. **Note: the G2 ran on this laptop in the WMR
      era — the hardware chain is known good.**
- [x] udev rules for hidraw / USB access (Fedora-adapted, `system/udev/`, installed
      by `bootstrap.sh system`)
- [x] Fedora bootstrap script: deps/sources/build validated (2026-11-27, package
      names resolved via dnf dry-run; `glslc` is its own package on fc45)
- [ ] First-light test: Monado detects the panel (even if no tracking yet)

## M1 — In-game, seated. THE milestone.

Definition of done: a real game runs on the G2 on Fedora 45 and a human confirms
it through the lenses — and a cold launch works 9 times out of 10.

- [x] Vendor + validate the Monado/Basalt/xrizer/hello_xr patch series (2026-11-27:
      `bootstrap.sh sources` verified on a fresh Fedora 45 clone — 137/139 patches
      apply; the 2 skips are the documented F-001 pair, opt-in knobs, M2 material)
- [x] Build the stack (2026-11-27: Basalt + Monado + hello_xr + xrizer, zero errors,
      bounded to the 16 GiB memory budget — see F-006)
- [x] Pipeline smoke test (2026-11-27: `scripts/smoke-test.sh` green — hello_xr →
      OpenXR loader → monado-service → Vulkan on the RTX 5070 Ti renders the equirect
      test image for a timed session and exits clean. Tooling-level evidence only;
      two workarounds documented in-script: IPC stdin-epoll gotcha, XCB target for
      the Wayland queue-presentation bug)
- [ ] First light in the headset — **blocked on the replacement G2 cable** (F-005:
      DP path dead; cable condemned cross-machine). When it arrives: `jack-in.sh 3dof`
      and physical verification per docs/01-verification.md
- [ ] Basalt SLAM 6DoF head tracking (with `WMR_SLAM=0` 3DoF fallback)
- [ ] Vulkan direct mode at 90 Hz on the RTX 5070 Ti
- [ ] SteamVR titles via xrizer (or OpenXR-native titles directly)
- [ ] Launch-reliability harness: scripted cold-start, N-of-10 results recorded
- [ ] Physical verification checklist executed (see `docs/01-verification.md`)

Known hazards, inherited from the community work:
- USB topology: the G2's panel and audio share a marginal USB2 contact; port/hub
  choice matters. Document which physical port works on this laptop.
- Display ISO-bandwidth contention on hybrid graphics can produce
  `VK_ERROR_UNKNOWN` or silent black panels at 90 Hz.
- "It says 90 fps" is not evidence. See the one rule.

## M2 — Controllers

- [ ] Controller pairing (host Bluetooth bonding works on Linux; pairing *new*
      controllers to the headset radio still needs Oasis on Windows — document this)
- [ ] Buttons/triggers/sticks input profile in Monado
- [ ] 6DoF controller position: port the community optical + ESKF fusion work
      (AshishKumar4's monado-wmr / Wintch's unapplied series) and rebase it
- [ ] Haptics over the headset tunnel (known broken upstream — track it)

## M3 — For everyone

- [ ] COPR repo + RPM packaging (Monado stack, udev rules, presets)
- [ ] One-command installer / bootstrap
- [ ] AMD GPU path (Mesa/Vulkan direct-mode story differs; keep NVIDIA specifics
      isolated in scripts and docs)
- [ ] Per-GPU, per-port documentation; hybrid-graphics troubleshooting guide
- [ ] Upstream what we can: patch series rebased toward Monado main

## Open questions

1. **GPU port wiring** (M0): does the G2's DP connection land on the NVIDIA or
   Intel GPU? Everything about the render path depends on this.
2. **AMD support depth**: real hardware test needed before M3 promises anything.
3. **Fedora kernel vs. pinned NVIDIA driver**: the proven patches pin NVIDIA
   595.71.05 on kernel 6.12; this machine runs kernel 7.3 — expect rebase work
   and possibly a new upstream driver bug hunt.
4. **License of vendored series**: Monado is BSL-1.0; vendored patches keep their
   upstream licenses, documented per-series in `patches/`.
