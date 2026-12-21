# SM8850 SoC layer agent guide

Read [SoC support](https://unixnu.com/porting/soc-support) and
[device tree](https://unixnu.com/porting/device-tree) before editing. Every
hardware value needs a source: the stock TB323FU vendor DTB, the M0 readback
or a recorded live measurement. Board-specific values (RAM, reserved memory,
panel, touch, keys) belong in `dts/baldur.dts`, not here. Keep peripherals
`status = "disabled"` until a selected component consumes them.

Two hazards documented in the README are mandatory:
- never read TLMM at `0x0f000000` (real block `0x0f100000`);
- never read MDSS top `0x09800000` before display clocks are on.

This directory is a local transition layer. When a reviewed
`UniXNU-sm8850-common` becomes available, replace it with a pinned `git`
entry in `feeds.toml` (40-character commit) and re-check the patch series.
