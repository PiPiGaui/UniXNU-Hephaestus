# SM8850 / SM8850P (kaanapali) local SoC layer

Transition layer carried inside `UniXNU-baldur` until a reviewed
`UniXNU-sm8850-common` exists. Two upstream snapshots were merged:

- `dts/sm8850.dtsi`, `include/sm8850_hw.h` and `configs/sm8850.config`:
  from `minghangfeng-maker/y700g5-macos@e87afd94` (TB323FU / baldur,
  verified against the stock board DTS and the M0/M1/M2 bring-up).
- `patches/xnu-12377/`: from `K1ym/UniXNU-wuji@e1e7e096` (`ipados27` branch), 2 patches left
  after the P1 rebase on xnu-12377.121.6:
  - `0003-gunyah-virtual-timer-only.patch` — drops the physical-timer masking
    write that Gunyah traps under EL1.
  - `sheng-platform-power.patch` — supplies the `bsd_init.c` block that the
    official iPadOS 27 `zzz-boot-progress.patch` quotes as context. It compiles
    to nothing unless `XNU_SHENG_PMGR` is defined, so it is safe on baldur.

  Dropped in P1 because upstream `patches/xnu-12377/arm64-aff2-mpidr-and-16cpus.patch`
  now carries the same changes: `native-smp-secondary.patch` (start.s AFF2|AFF1|AFF0
  mask for BCM2837) and `0004-sm8850-mpidr-aff2-cpu-number.patch` (`ml_get_cpu_number`
  AFF2 mask). Both upstream files also set BCM2837 `MAX_CPUS` to 16.

## Known hazards (live findings on SM8850)

- **TLMM**: the vendor DT says `0x0f000000`; the real register block is at
  `0x0f100000`. Reading `0x0f000000` hangs and resets the SoC.
- **MDSS**: do not read the top block `0x09800000` before its display clocks
  are on.
- **Memory**: the XNU/ADT handoff accepts exactly one contiguous enabled DRAM
  range; keep the high bank enabled and the low bank `status = "disabled"`.
- **CTRR**: SM8850P has no Apple CTRR; keep `kernel-ctrr-to-be-enabled = 0`
  in the ADT or `ml_unsafe_kernel_text()` asserts.

Only shared SoC resources live here. RAM windows, carve-outs, panel and
peripherals belong to `dts/baldur.dts`.
