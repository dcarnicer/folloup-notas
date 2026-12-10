# Agent Notes

Read `docs/app-architecture.md` before changing the firmware architecture,
component boundaries, AXP2101 integration, board wiring, partition layout, or
ESP-IDF configuration.

Keep `main/app_shell.cpp` as an orchestration layer. Before adding logic there,
ask whether the behavior belongs in a service/component or a focused runtime
helper instead. `app_shell` may own startup ordering, event wiring, simple
product-level routing, and policy composition, but it should not grow hardware
driver logic, protocol logic, display drawing, power/sleep mechanics, long-lived
feature loops, or business logic that a service/component should own.

Do not automatically run builds in this repo. If the user explicitly instructs
you to run a build, use the existing `build/` folder and do not create a new
build folder.

## Upstreams (notas-voz)

Start any request about upstream news, new commits or syncing by running the
fixed checker; do not answer from memory or with an ad-hoc `git log`:

```bash
python3 scripts/check_upstreams.py   # --no-fetch, --json, --all
```

It is read-only and checks the sources and reviewed baselines in
`scripts/upstreams.json`:

- `original`: the original author's current FolloUp (`alxv2016/alxvlabs-folloup`),
  a rewrite for Seeed's reTerminal Sticky on ESP-IDF 6.1 and LVGL 9. Its code does
  not cherry-pick onto this tree: port ideas and fixes by hand and credit the
  commit.
- `original-sticky`, `original-waveshare`: the first FolloUp and the Waveshare port
  this fork comes from.
- `base`, `chroninkle`, `renjith`, `ingmiguel`: forks on this same board.

When porting, keep the original author (`git cherry-pick -x`, or `--author` when
adapting by hand), add the credit to the README, and after the review move that
source's `baseline` forward and say what was done in `reviewed`. Never flash an
upstream change without testing it on the board.

## Releases (notas-voz)

Follow `docs/release-checklist.md` step by step, smoke tests on the board
included. Pushing, tagging and publishing a release need the maintainer's
go-ahead every time.
