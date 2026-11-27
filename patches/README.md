# Patches

Vendored patch series that make the G2 work, with attribution. Nothing here is
reinvented: the strategy is **integrate the proven community work, rebase it to
Fedora 45's kernel/driver stack, and push fixes back upstream.**

## Planned series

| Series | Upstream source | Purpose | State |
|---|---|---|---|
| Monado | Wintch/reverb-g2 `patches/monado/` (76 patches, pinned base `735e29e4e`) | WMR driver bring-up, camera teardown fix, controller input | not yet vendored |
| Monado (alt) | AshishKumar4/monado-wmr `g2-linux-integration` | SteamVR `driver_monado`, 90 Hz frame-interval fix, Wayland lease wait | not yet vendored |
| Basalt | Wintch/reverb-g2 `patches/basalt/` (21) | 6DoF SLAM head tracking | not yet vendored |
| xrizer | Wintch/reverb-g2 `patches/xrizer/` (17) | SteamVR titles without vrmonitor | not yet vendored |
| NVIDIA | Wintch/reverb-g2 `patches/nvidia/0004` (EDID bit-depth bug) | 90 Hz panel modeset fix | may not apply: machine runs kernel 7.3 / newer driver — rebase or re-verify upstream |
| Controller 6DoF | AshishKumar4 ESKF + Wintch `unapplied/` | M2 controller position tracking | keep in `unapplied/` until rebased (M2) |

## Rules

1. **Attribution**: every series keeps its upstream license headers and a
   `SOURCES.md` noting origin repo, commit, and license (Monado: BSL-1.0).
2. **Pinned bases**: build against the pinned upstream SHAs the series were
   written for. Upstream bumps require a full-series rebase — never silently.
3. **Applied vs. unapplied**: patches not part of the build live in
   `unapplied/` and nothing reads them (avoids the "works on my branch"
   confusion that bit the community work).
4. **Upstream-able fixes** get written as clean commits destined for Monado
   main, tracked in `docs/00-roadmap.md` M3.
