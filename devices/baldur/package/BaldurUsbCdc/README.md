# BaldurUsbCdc

Polled DWC3 USB CDC-ACM early console for the Lenovo Legion Tab Y700 Gen 5
(`TB323FU` / `baldur`, SM8850P).  It gives a PC on the selected USB-C port a
`/dev/ttyACM*` or a Windows COM port for XNU console output, without depending on
IOKit, interrupts or allocation.

Built as `libBaldurUsbCdc.a` by `scripts/build-baldur-usb-cdc.py` at
`{tree}/build/baldur-usb-cdc/libBaldurUsbCdc.a`.

## Hardware (M3 contract section 1)

| Field | Value |
| --- | --- |
| DWC3 core | `0x0A600000`, `0xE000` bytes (core registers at +`0xC000`) |
| QSCRATCH | `0x0A6F8800` |
| GCC USB page | `0x00139000` |
| APPS SMMU | `0x15000000` (`0x200000`), USB SID `0x40` |
| Bootstrap | Bootloader leaves the controller clocked, device role |

USB identity: VID `0x1209`, PID `0x323F`, product `TB323FU XNU Debug`,
manufacturer `Baldur Lab`.

## Model

* `Dwc3.c` / `Dwc3.h` / `Dwc3Regs.h` — DWC3 device-mode core, MIT, derived
  from Asahi Linux m1n1 (see `LICENSE.m1n1`). It owns descriptors, the event
  ring, bulk-IN/OUT endpoints and the 16 KiB TX queue.
* `baldur_usb_cdc.c` — the SM8850P glue: GCC/clock sanity, DWC3 map,
  QSCRATCH VBUS override, the SMMUv2 bypass claim for stream 0x40 (first
  free SMR slot + a free context bank left in S1_TRANS_S2_BYPASS with
  VA64, since ABL hands the SID off unmatched), a 1 MiB console ring,
  and the polling engine.  A one-line GCC/SMMU/DWC3 ID diagnostic is
  printed on every init.
* A 1 ms kernel thread (`baldur_usb_cdc_thread_start`) services events once
  `kernel_bootstrap_thread` runs; before that, `baldur_usb_cdc_putc` pumps a
  small budget on every newline from the boot CPU and on the CNTFRQ-based
  spin. `baldur_usb_cdc_panic` keeps polling for up to eight seconds while
  draining buffered output, including when the PC is still opening the port.

## Continuous capture

Connect directly to the computer. The early driver inherits the USB 2.0
port selection from firmware. Verify the physical connector by enumeration.
The connector used for emergency download is a separate observation. Use
`baldur-usb-cdc=2 usb=0 dp=0` for a dedicated console. Open the ACM port
with DTR asserted. In verbose mode, look for `BALDUR CDC: init=ok`,
then a nonzero event count, `cfg=1` and `dtr=1`. Confirm actual bytes on
the PC. The loss counter covers the console ring only.

On the macOS target, adding `cdc-port=1` selects the side connector and
`cdc-port=0` selects the bottom connector. With an explicit port the
console buffers early text, then waits for board services to enable the
clocks and route the USB 2.0 mux before attaching DWC3. The existing
firmware route remains the default when the argument is absent.
The verbose header reports initialization errors or the latest event,
configuration and DTR state. Check both the header and the receiving PC.

Capture starts in XNU. Firmware failures before arm_init and operations
after the host driver takes ownership of the same controller are outside
this capture. Use a separate entry with `baldur-usb-cdc=0 usb=1` to test a mouse.

## Exported symbols

```c
void baldur_usb_cdc_init(void);          /* arm_init() */
void baldur_usb_cdc_putc(int c);         /* cnputc() */
void baldur_usb_cdc_write(const char *s, unsigned long len);
void baldur_usb_cdc_poll(void);
void baldur_usb_cdc_flush(void);
void baldur_usb_cdc_panic(void);
void baldur_usb_cdc_thread_start(void);
int  baldur_usb_cdc_ready(void);
const char *baldur_usb_cdc_error(void);
```

`baldur-usb-cdc=0` on the kernel command line disables the console.  The XNU
patch in `patches/xnu/core/` is guarded by `-DXNU_BALDUR_USB_CDC=1`.

SPDX-License-Identifier: BSD-2-Clause-Patent for the board glue (see
`LICENSE`); `Dwc3.*` are MIT (see `LICENSE.m1n1`).
