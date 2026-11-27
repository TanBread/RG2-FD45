# Patches

Vendored patch series that make the G2 work, with attribution. Nothing here is
reinvented: the strategy is **integrate the proven community work, rebase it to
Fedora 45's kernel/driver stack, and push fixes back upstream.**

**Provenance and pin table: see `SOURCES.md`.** All series are copied verbatim from
`Wintch/reverb-g2` @ `5d6ee13f84d9` (MIT, brunduk) and are applied by
`scripts/bootstrap.sh sources` against their pinned upstream bases.

## Series state

| Series | Purpose | State |
|---|---|---|
| `monado/` (76 patches) | WMR driver bring-up, camera teardown fix, controller input | ✅ applied by bootstrap |
| `basalt/` (21) | 6DoF SLAM head tracking | ✅ applied by bootstrap |
| `xrizer/` (17) | SteamVR titles without vrmonitor | ✅ applied by bootstrap |
| `hello_xr-player/` (25) | 360/VR180 player + display test patterns (first-light vehicle) | ✅ applied by bootstrap |
| `nvidia/` (4) | 90 Hz modeset fixes (lease hook, DP link config, EDID 6→8 bpc) | ⛔ **deferred** — written against 595.x; this machine runs modified 620.x. Physically verify what 620.x already does before rebasing anything. Never replaces the user's driver. |
| `monado/unapplied/` | Controller 6DoF optical tracking (M2) | ⛔ not read by anything |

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
