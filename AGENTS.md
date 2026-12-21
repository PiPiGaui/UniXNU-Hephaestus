# Baldur (TB323FU) notes

- Board: Lenovo Legion Tab Y700 Gen 5, `TB323FU` (PRC `TB323FU_PRC`), board codename `baldur`,
  SoC `SM8850P` (`canoe` / `kaanapali`), 16 GiB RAM, 512 GB UFS, 1904x3040 dual-DSI CSOT LCD.
  Firmware baseline: `TB323FU_CN_OPEN_USER_Q00020.0_A16_ZUXOS_2.0.12.088_ST_260610`. Bootloader locked / green / slot `_a`.
- This is a Format 2 device repository (`board.toml` schema_version = 2). One branch serves two profiles:
  default `ipados-27.0.1-24A446` (iPad17,3 / J820AP, chip_id 8142) and the `[os_overrides]`
  `macos-27.3-26C5035r` (Mac17,11 / K114cAP, chip_id 0x6050). Both use xnu-12377.121.6.
- CPU page size is 4 KiB for both profiles (`[arch] page_size = 4096`, `CONFIG_XNU_ARM64_16K_PAGES=n`).
  Run `scripts/package.sh --os 27` or `--os macos` WITHOUT `--page-size`; passing `--page-size 4k` makes
  the script look for a non-existent `*_4k_defconfig`.
- `soc/sm8850/` is a local transition layer (feed `kind = "soc"`, `local = "soc/sm8850"`). Its 2 xnu-12377
  patches are carried from UniXNU-wuji and must not be edited without also checking `soc/sm8850/README.md`.
- `patches/xnu/series` (iPadOS 27) was rebased in P1 on xnu-12377.121.6: the full 111-patch order
  (upstream 95 + profiles 3 + soc 2 + core 11) applies cleanly with `git apply` on a clean
  `ac9718fb` tree. `0009` carries the rebased `serial_console.c` hunk (no `console_mirror` in 12377);
  `0011` was dropped because xnu-12377 rewrote `zalloc.c`/kmem VA layout; `0004` and
  `native-smp-secondary` were dropped because upstream `arm64-aff2-mpidr-and-16cpus.patch` covers
  them. `0013..0015` are macOS-only and stay only in `patches/xnu/core/series` for the macOS override.
- The iPadOS 27 display archive (`scripts/build-baldur-gop-display.py` + `package/BaldurGopDisplay/`) is
  Format 2 native: it has no `upstream.lock.json` dependency (framework pin = gitlink
  `HEAD:drivers/GopFramebuffer`; fixture = pinned 26C5035r kernelcache SHA-256), and `GopDisplayProbe.cpp`
  provides `native_legacy_display_probe` / `native_legacy_display_late_probe` required by the upstream
  offline patches when `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`.
- Hardware traps (verified on device):
  - TLMM real base is `0x0F100000` (vendor DT says `0x0F000000`; reading it hangs and resets).
  - Do not read MDSS `0x09800000` before display clocks are on.
  - Framebuffer `0xFC800000` + `0x2B00000` must be mapped write-combine (`UNCACHED_UNBUFFERED_XN`).
  - UEFI must stay free of closed Qualcomm DXE (no unpatched ClockDxe / PmicDxeLa / HALIOMMUDxe / ArmSmmuDetach).
- Never commit proprietary firmware or dumps. The four `gen80200_{gmu.bin,sqe.fw,aqe.fw,zap.mbn}` inputs live
  in the Git-ignored `.cache/firmware/`; their SHA-256 values in `proprietary-files.txt` are still REQUIRED and
  must be filled from this device's own ZUXOS 2.0.12.088 extraction (never copy wuji's TB324ZC hashes).
- `unixnu.lock` pins xnu `ac9718fb...` and the Apple refer sources. Keep local overrides in the ignored `local.toml`.
- UEFI overlay sync: `UNIXNU_UEFI=<Mu-Silicium checkout> UNIXNU_DEVICE=<this repo> python3 scripts/sync-uefi-baldur.py`
  (also runs as `[firmware] preflight`). Pinned Mu-Silicium baseline: `Project-Silicium/Mu-Silicium@08e225dcf92bf954fae48ac6eda3d2d572191d12`.
- Offline checks: `python3 tools/ci_audit.py`; from UniXNU: `./unixnu status --json -D ../UniXNU-baldur`,
  `./unixnu defconfig baldur_ipados27_defconfig -D ../UniXNU-baldur`,
  `python3 scripts/porting-record.py check --device ../UniXNU-baldur`.

# Device agent guide

This repository owns the board DTS, peripheral wiring, component selections,
firmware inputs, partition layout, and packaging.

## Read first

Read this README and the following UniXNU documentation before changing the port:

| Task | Required reading |
| --- | --- |
| Every port | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [component catalog](https://unixnu.com/reference/components), UniXNU `components.toml` |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [matching](https://unixnu.com/drivers/device-tree-matching), selected SoC README, AGENTS, soc.toml and DTSI |
| Component | Its site page, README, catalog build command, dependencies and source |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), selected OS profile |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [payload](https://unixnu.com/concepts/payload), [UEFI](https://unixnu.com/porting/uefi-firmware) |
| Verification | [Building](https://unixnu.com/building), [bring-up](https://unixnu.com/porting/bring-up) |
| Migration | [Migration](https://unixnu.com/porting/migration) |

## Work

Search the catalog and inspect existing component interfaces before adding code.
Match hardware scope, OS ABI, and board dependencies. Shared SoC resources and
operations belong in the selected SoC repository. Reusable drivers and libraries
belong in their component repositories. Use canonical component IDs and preserve
runtime identifiers recorded in the catalog.

Replace every `REQUIRED_` value, set the board name and firmware paths, and select
the complete dependency set. Verify memory ranges, CPU affinities, interrupts,
firmware hashes, and partition geometry from board evidence. Set `example = false`
after completing the inputs. Pin the SoC commit and inspect resolved profiles.

Build with the packaging script from the device repository; every value it needs
comes from board.toml ([package], [os_overrides], the sections the steps read):

```sh
scripts/package.sh --dry-run --os 27 --unixnu ../UniXNU        # print resolved paths and the release command
scripts/package.sh --check --os 27 --unixnu ../UniXNU --uefi ../uefi-baldur   # fetch, preflight, patches; stops before building
scripts/package.sh --os 27 --unixnu ../UniXNU --uefi ../uefi-baldur --init-data   # iPadOS 27 build
scripts/package.sh --os macos --unixnu ../UniXNU --uefi ../uefi-baldur            # macOS 27.3 override build
```

The platform seed (`UNIXNU_UNIQUE_CHIP_ID`) and the firmware checkout are not in
any repository. `.github/workflows/package.yml` runs the same script on a macOS
runner: run it in a fork, set the seed as the fork's secret, download the images,
then delete the run.

For a Mu-Silicium initrd payload, include `UniXNURamDiskDxe`, DiskIoDxe and
FAT support in the firmware DSC and FDF. Follow
[required firmware integration](https://unixnu.com/porting/uefi-firmware#required-integration)
before building the firmware and boot image.

Record commands, revisions, output paths, results, and unresolved inputs.
Report hardware boot, storage, display, input, and GPU results separately.
Finish both new ports and migrations with the same
[repository checklist](https://unixnu.com/porting/device-repository#completion).
Follow [publication](https://unixnu.com/porting/device-repository#publish), add
the `unixnu` GitHub topic, and update the device revision in UniXNU's
`devices.toml`. Keep this README concise.

## Porting record

Read the device's `porting.toml` and the
[record guide](https://unixnu.com/porting/records) before implementation.
For storage, also read the [UFS guide](https://unixnu.com/porting/ufs).
Update each affected area's findings or evidence with its code change.
The documentation site renders this same record. Follow its schema and
completion levels for both maintainer and agent work.

## Local builds and boot diagnosis

Copy `unixnu.example.toml` to `unixnu.local.toml` in the main checkout and fill
in device inputs using the [configuration reference](https://unixnu.com/reference/configuration#local-build-inputs).
Read [boot arguments](https://unixnu.com/xnu/boot-arguments#apply-arguments)
before changing the command line. Rebuild the payload and boot image after
argument changes. Use the [green-bar diagnosis](https://unixnu.com/guide/debugging#green-bar)
for stalls at loader handoff. Record the last confirmed stage and relevant logs.

## Hardware adaptation

Follow [Port a device](https://unixnu.com/porting/) in order. Read the
[driver adaptation checklist](https://unixnu.com/porting/drivers) before selecting
components. Follow each subsystem guide for board inputs, implementation paths,
archive integration and expected results. Include board-package services such as
brightness, buttons, Wi-Fi, DSP, battery and CPU frequency in the porting record.
