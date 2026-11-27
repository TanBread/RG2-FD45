# Verification protocol

## The one rule

**Verification is physical. Somebody has to put the headset on and look.**

The stack will report a successful modeset and a steady 90 fps with the panel
completely dark. Logs, `xrandr`, and reported framerates prove nothing about
what the eyes see. Any conclusion in this repository must say which it is:

- **VERIFIED-PHYSICAL** — a human looked through the lenses and confirmed it.
- **UNVERIFIED** — derived from logs/tools only. Treated as a hypothesis.

## Session test checklist

Run this after any change claimed to affect display or tracking. Record results
in `reports/` with date, commit/patch state, and outcome.

| # | Check | How |
|---|---|---|
| 1 | Panel lights in both eyes | Put headset on immediately after launch |
| 2 | Image is stable, not black frames | Look at a fixed virtual object for 30 s |
| 3 | Head motion tracks 1:1 (no drift/jitter) | Look left/right/up/down slowly, then quickly |
| 4 | Reported refresh matches perceived smoothness | Compare 60 vs 90 Hz if both available |
| 5 | Colors/banding look sane | Grey gradient visible; banding = driver color-depth bug |
| 6 | Audio through headset speakers | Play a tone |
| 7 | In-game: frame pacing holds for 10+ min | Actually play; note stutter windows |
| 8 | Clean teardown | Exit game; desktop intact; relaunch works without replug |

## Reliability protocol ("nine times out of ten")

Cold-start trials: full desktop session restart or at least full stack teardown
between trials. Ten trials. Count successes where a game is entered and held
for 5 minutes. Record every failure's symptom (black panel, no device, hang at
lease, etc.) — failures are data, and the failure *mode* matters more than the
rate.

## Anti-patterns (all four were real, costly mistakes elsewhere)

1. Trusting "90 fps reported" as proof the panel is on.
2. Trusting `xrandr`/`xrandr --listmonitors` about a direct-mode headset.
3. Concluding "the panel is dead" from a dark panel without checking the
   known-marginal USB2 contact first (reseat, try another port).
4. Changing two things between two trials and calling the result a fix.
