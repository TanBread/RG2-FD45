# RG2-FD45

**HP Reverb G2 on Fedora 45 — an open-source path back into VR.**

Microsoft removed Windows Mixed Reality from Windows 11 24H2, bricking the HP Reverb G2
(and every other WMR headset). This project exists to make the G2 work again, out of the
box, on Fedora Linux — fully open source, so anyone can run it, improve it, or fork it.

## Why this exists

- **The legacy path is dead.** Mixed Reality Portal only survives on Windows 10 / 11 23H2,
  and Microsoft's support ended November 2026. No fixes, ever.
- **Oasis works but is closed.** The Oasis SteamVR driver (mbucchia) is the most reliable
  way to run a G2 today, but it is not open source and cannot be — it is the benchmark we
  measure against, not a foundation we can build on.
- **The open-source pieces exist but are scattered.** Monado has a working WMR driver and
  the community has pushed it to real in-game sessions — but on one-person, one-machine,
  Debian/Ubuntu + desktop-NVIDIA rigs. Nobody has made it work on Fedora, on a hybrid
  laptop, packaged for everyone. That is this project.

## Target

> **Milestone 1: the G2 gets in-game, on Fedora 45, nine times out of ten.**
> Seated play first (flight/sim racing — headset tracking only). Controllers second.

Stack decisions:

| Decision | Choice | Why |
|---|---|---|
| OS | Fedora 45 first, other distros later | The machine in front of us; the gap in the ecosystem |
| Graphics API | **Vulkan only** (no DirectX) | DirectX was Windows-only baggage; Vulkan is tweakable at runtime |
| GPU | NVIDIA first (RTX 5070 Ti laptop), AMD second | What we own; AMD kept in mind from day one |
| Runtime | Monado (open-source OpenXR) | The only fully open WMR stack that exists |
| License | MIT | Maximally forkable |

## The one rule that matters

**Verification is physical. Somebody has to put the headset on and look.**

An OpenXR/Vulkan stack will cheerfully report a successful modeset and a happy 90 fps with
the panel completely black. Every conclusion in this project's docs must be backed by a
human looking through the lenses. Log-only conclusions are to be marked as unverified.

(This rule was learned the hard way by the `Wintch/reverb-g2` project, which produced four
confidently wrong conclusions from logs alone. We inherit their scars for free.)

## Milestones

| # | Milestone | Status |
|---|---|---|
| M0 | Hardware recon: G2 detection, NVIDIA driver/modeset state, GPU display-port wiring | 🔄 in progress |
| M1 | In-game, seated: Monado + WMR + Basalt SLAM, Vulkan direct mode, real game, 9/10 launches | ⬜ |
| M2 | Controllers: 6DoF wands, buttons, haptics in-game | ⬜ |
| M3 | For everyone: COPR package, one-command installer, AMD path, per-GPU docs | ⬜ |

See `docs/00-roadmap.md` for detail.

## Repository layout

```
docs/       procedure manual — the primary deliverable
patches/    vendored patch series (Monado, Basalt, xrizer) with attribution
scripts/    recon, bootstrap, build, smoke-test harnesses
reports/    generated machine/session reports (git-ignored)
```

## Related projects (standing on shoulders)

- [Monado](https://monado.freedesktop.org/) — open-source OpenXR runtime with the WMR driver (G2 explicitly supported)
- [Basalt](https://gitlab.freedesktop.org/monado/basalt) — visual-inertial SLAM used for 6DoF head tracking
- [xrizer](https://github.com/relthodes/xrizer) — OpenXR-on-SteamVR shim used to reach SteamVR titles
- [Wintch/reverb-g2](https://github.com/Wintch/reverb-g2) — Debian/NVIDIA procedure manual + Monado/NVIDIA patch series (90 Hz solved here)
- [AshishKumar4/Project-VR](https://github.com/AshishKumar4/Project-VR) + [monado-wmr](https://github.com/AshishKumar4/monado-wmr) — Ubuntu/NVIDIA, full SteamVR via `driver_monado`, 6DoF controller fusion
- Oasis (mbucchia) — closed-source Windows SteamVR driver; the reliability benchmark
- Ignition (Bnuuy Solutions) — runs Windows SteamVR drivers on Linux (Oasis-on-Linux path)

## License

MIT — see `LICENSE`. Fork it. Break it. Fix it. Send patches.
