# sc6531e-linux Engineering Devlog

Chronological bring-up log of **sc6531e-linux** — a mainline Linux 6.12 port running standalone on the Spreadtrum SC6531E (ARM926EJ-S, 4 MiB PSRAM, 128×160 SPI1 LCD, hardware keypad matrix), currently tested on **itel it2163**.

Author: **AmorphousNeon**

---

## 1. Platform Reconnaissance & Initial Bring-Up

- **Target hardware:** Spreadtrum SC6531E (`ARM926EJ-S`, ARMv5TE + Thumb-1, 208 MHz), 4 MiB PSRAM, 128×160 RGB565 panel (`SPI1 @ 0x69000000` / parallel LCM fallback), Spreadtrum USB UDC (`1782:4d00`), internal SRAM (`0x40000000..0x40008FFF`).
- **Loader constraint:** Launched as a self-contained flat binary from `fpmenu` (`/fpbin/sc6531e-linux.bin`) with a hard ceiling of **`2,031,616` bytes** (`(2 << 20) - 0x10000`).
- **Read-only reference boundary:** Kept upstream `fpdoom` / `sakurafpdoom` trees strictly untouched and packaged everything (boot stub + uncompressed Linux `Image` + DTB + `root.romfs`) into one `.bin`.

---

## 2. Blind Debugging with Backlight Morse / Blink Checkpoints

Before LCD refresh or USB gadget enumeration worked, the only reliable output channel was the ADI white-LED backlight register (`ADI_WHTLED_CTRL = 0x8200153c`).

- Built a staged blink/morse protocol right inside `boot/start.S` and `boot/main.c` (`Stage-0` OFF→ON→OFF, pre-copy flash, post-copy flash, signature-mismatch rapid blink, and a 32-bit MSB-first pulse dump).
- **Breakthrough #1 — Wrong PSRAM base (`0x14000000` vs `0x04000000`):**
  - Pulse-dumping `MEM4(0x14000000)` before touching CP15/MMU returned `0xE59FF04C` (`ldr pc, [pc, #0x4C]` — the NOR flash reset vector!).
  - An `adr r8, _start` probe confirmed with 2 flashes that runtime `_start` was **`0x04000000`** (`MEM_REMAP == 0`), **not** `0x14000000`.
  - Rebased the entire build (`boot/boot.ld`, `boot/start.S`, `boot/main.c`, `kernel/sc6531e-it2163.dts`, and kernel `PHYS_OFFSET`) from `0x14000000` to **`0x04000000`**.
- Once real `lcdcon` + USB came up, all debug blink/morse code was stripped for a clean instant boot straight to the LCD console.

---

## 3. Bootloader (`boot/main.c`), LCD Console & `root.romfs`

- **Uncompressed direct `Image` boot:** Bypassed `zImage`/`AUTO_ZRELADDR` and copied the uncompressed Linux `Image` directly to `0x04008000` (with overlap-safe copy ordering: `root.romfs` → `0x0436e000`, `DTB` → `0x04366000`, `Image` → `0x04008000`).
- **ARM926EJ-S handoff state (`boot/start.S`):** SVC mode (`0xd3`, IRQ/FIQ disabled), D-cache invalidated without cleaning on entry (so stale `fpmenu` lines never clobber the DMA'd `Image`), full clean+invalidate + TLB invalidate + MMU/caches off before branching to `0x04008000` with `r0 = 0`, `r1 = 0xffffffff`, `r2 = 0x04366000`.
- **Shared framebuffer:** Inherited the live `128×160` RGB565 framebuffer at `0x043f6000` (`40 KiB`) driven by LCDC (`0x20d00000`) + SPI1 (`0x69000000`), rendering a `31×26` character grid with a crisp `3×5` bitmap font.
- **Kernel boot fixes:**
  - `tty_port_open` NULL dereference Oops (`ldr r3, [r3, #0x0c]`): fixed by setting `sc_tty_port.ops = &sc_tty_port_ops;`.
  - `physmap-flash` `-EINVAL` size truncation (`BIT(fls64(0x88000)-1)` truncated `mtd->size` to `0x80000`): patched `physmap-core.c:521-524` to use `resource_size(res)` when `info->gpios` is `NULL`.
  - `VFS: Cannot open root device "mtd:root" ... error -40` (`-ELOOP`): fixed `tools/mkromfs.py` `emit_dir()` so `.` and `..` no longer emitted self-loop `ROMFH_HRD` entries. Added automated integrity verification (`bad_csum=0`, `bad_loops=0`, `non_final_hrd=0`).

---

## 4. USB Bulk Console (`sc6531e-usb.c`) & Zero-Zadig WCID

- Cold-boot brought up SC6531E UDC (`AHB_USB_PWR = 0x20501080`, `GR_USB_CTRL = 0x8b000220`, `ADI_LDO_USB = 0x8200147c`, UDC `0x90000000`, `IRQ 37` on `INTC1 bit 5`).
- Fixed `desktop -d` ANSI output glitches by enlarging `USB_TX_RING_SIZE` from `2048` → `16384`, returning exact enqueued byte counts from `sc_tty_write()`, reporting real free ring space in `sc_tty_write_room()`, and calling `tty_port_tty_wakeup(&sc_tty_port)` unlocked on TX completion.
- Added **Microsoft OS 1.0 (WCID)** descriptors (`bcdDevice = 0x0203`, string index `0xEE` `"MSFT100"`, vendor request `wIndex == 0x0004` returning `"WINUSB"` for interface 0) so Windows 10/11 auto-binds WinUSB to `1782:4d00` with zero Zadig setup.

---

## 5. Pruning Bloat & Post-Boot Backlight Dimming

- Removed dead board-specific desktop apps (`APP_PINS`, `APP_WEB`, `APP_STORE`, `APP_NEWS`) and hardware-only CLI applets (`pinout`, `scope`, `oled`, `store`, `pkg`, `news`, `weblyne`), trimming `Plot` to `Memory` (`/proc/meminfo`) and `Command` (`sh -c`).
- Added writable **`/proc/backlight`** and read-only **`/proc/usb_ready`**. Boot keeps backlight bright (`80%`) so early crash logs stay legible; `init` writes `25\n` to `/proc/backlight` once userspace comes up.

---

## 6. Cross-Platform Rust GUI Terminal (`tools/usb_term_rs/`)

- Replaced the TUI prototype with a pure-Rust native GUI (`eframe`/`egui` + `vte` + `nusb` + `serialport`) — no Tauri/WebKitGTK/Electron.
- Pitch-black monochrome UI, zero side margins, dynamic `cols × rows` viewport fitting (`200×66` cap matching `desktop`), synchronized output (`\033[?2026h`/`l`), full SGR mouse reporting, and F1–F12 VT sequences.
- Fixed UI `Not Responding` freeze on Disconnect / window close by eliminating blocking `.join()` calls and switching to a single-threaded `poll_once` + `cancel_all()` worker loop.
- Fixed dead keyboard input regression caused by `q_out.next_complete()` panicking when `q_out.pending() == 0` (guarded both queues with `pending() > 0`).
- Added explicit `nusb::transfer::TransferError::Fault` handling on both bulk IN and OUT endpoints to cancel URBs, drop the interface cleanly, and sleep `600 ms` before auto-reconnecting.

---

## 7. Auto-`neofetch` Collision & Pivot to Standalone Pocket Terminal

- An initial polish feature triggered `sc6531e_lcdcon_show_neofetch()` from USB enumeration via a workqueue (`usb_enum_work`).
- Holding the spinlock across a full SPI1 LCD flush starved USB interrupts and caused `-EPROTO` ("hardware fault or protocol violation") on first `Enter`.
- **Pivot:** Removed auto-`neofetch` completely and upgraded [sc6531e-lcdcon.c](kernel/drivers/sc6531e-lcdcon.c) into a real interactive **`/dev/ttyLCD0`** (`230:0`, `31×26`, 500 ms blinking cursor, top-right `[abc]`/`[ABC]`/`[123]` badge) using a process-context workqueue (`lcd_flush_work`) + `lcd_hw_mutex` so SPI1 transfers run with **IRQs enabled** (inline flush only during early boot / `oops_in_progress`).
- Updated PID 1 `init` to spawn two independent `/bin/sh` shells: one on `/dev/ttySC0` (USB) and one on `/dev/ttyLCD0` (phone LCD).

---

## 8. `TRAPGAMI` → `DRPS` → `COLBGAMI` Keymap Extraction

- Implemented `kpd_extract_from_flash()` in [main.c](boot/main.c) to locate the phone's firmware keymap directly in NOR flash (`0x00000000..0x00200000`), falling back to `TRAPGAMI` (`0x50415254, 0x494d4147`) → `DRPS` (`0x53505244`) → `COLBGAMI` (`0x424c4f43, 0x494d4147`) decoded by the **SC6531E hardware LZMA engine** (`0x20e00000`) into temp PSRAM (`0x041f0000..0x04350000`).
- Stored the decoded 64-byte matrix table (`row * 8 + col` → raw SC6531E keycode) plus `row_mask`/`col_mask` in internal SRAM at **`0x40007f00`** with magic **`KPD1` (`0x4b504431`)**, safely `4,260 B` below `SRAM_STACK = 0x40008ff0`.

---

## 9. Frozen `fpmenu` & The GCC `-Os` NULL-Deref `udf #0` Trap

- **Symptom 1 (`0eb1f629`):** Froze on `fpmenu` before the red boot banner appeared.
  - **Cause:** `lcd_flush()` wasn't called before `kpd_extract_from_flash()`, the scan read 4 MiB uncached instead of stopping at `0x00200000` / `DRPS`+`CAPN`, and LZMA polled a `20,000,000`-iteration counter.
  - **Fix:** Flushed the red banner immediately, matched `syscomm.c` scan bounds (`DRPS_LIM = 0x11000`, `DRPS`+`CAPN` early break), added a `500 ms` `timer_ms()` deadline for LZMA, and added flushed sub-step logs (`KPD 1:HDR`..`KPD 5:DONE`).
- **Symptom 2 (`6c927977`):** Printed `KPD SCAN...` and stalled forever.
  - **Cause (found in `arm-none-eabi-objdump`):** GCC `-Os` saw `const uint32_t *fw = (const uint32_t *)0x00000000u;` as a **NULL pointer dereference (undefined behavior)**, deleted the **entire** `kpd_extract_from_flash()` + `kpd_lzma_decode()` body, and emitted `ldr r3, [r3]; udf #0` right after `hdr[0] = 0`!
  - **Fix:** Added `-fno-delete-null-pointer-checks` to `build.sh` and replaced direct `0x00000000` dereferences with inline-asm `kpd_rd32(uint32_t addr)`. Disassembly confirmed `NO_UDF_FOUND`, and hardware printed `KPD 1:HDR` → `KPD 5:DONE` (`KPD LZMA OK`).

---

## 10. Blank `/dev/ttyLCD0` Shell & Cursor Stuck at `(30, 25)`

- **Symptom (`39ada14f`):** Both `/bin/sh -i` processes were alive and `echo "HELLO LCD" > /dev/ttyLCD0` printed starting at `(30, 25)`, yet no prompt appeared on boot.
- **Cause:** `init` launched `{ "/bin/sh", "-i", NULL }`. In `user/sh.c:1291`, consuming `"-i"` executes `v++, c--`, shifting `v[0]` to `"-i"`. Because `v[0][0] == '-'`, `sh` set `interactive = 2` and invoked `resize_main()`, which sent `\0337\033[999;999H\033[6n\0338`. `sc6531e-lcdcon.c` ignored `DECSC`/`DECRC` and `CSI 6n`, stranding the cursor at `(30, 25)`.
- **Fix:**
  - Launched `/dev/ttyLCD0` with `{ "/bin/sh", NULL }` (`interactive = 1`, skips `resize_main()` and 80-col `motd`) while keeping `/dev/ttySC0` untouched.
  - Implemented `DECSC` (`\0337`), `DECRC` (`\0338`), `CSI s`/`CSI u`, and `CSI 6n` DSR replies (`\x1b[<row>;<col>R` pushed to `sc_lcd_tty_port` outside `lcd_buf_lock`).
  - Set initial `winsize` (`ws_row = 26, ws_col = 31`) via `tty_do_resize()` in `sc_lcd_tty_open()` so `width(1)` returns `31` instead of `80`.

---

## 11. Dead Keypad (`ticks=0`) & Missing `TIM2` Clock Gate

- **Symptom (`b152d68b`):** `root@sc6531e:~#` appeared cleanly on `/dev/ttyLCD0`, and adding read-only **`/proc/kpd`** proved hardware key detection worked perfectly:
  - Idle: `raw=0x00000000 st=0x77777711`
  - Holding `#`: `raw=0x00000011 st=0x77777714` (`1*8 + 4 = 12` → `12:23` = `'#'`)
  - `magic=0x4b504431 rows=0x1f cols=0x1f ready=1`
  - **Yet `ticks=0`!**
- **Cause:** `kpd_timer` was properly armed in `sc6531e_lcdtty_init`, but **`TIM2`** (the clockevent driving `jiffies` and all `timer_list` callbacks) was never clock-enabled or reset in [timer-sc6531e.c](kernel/drivers/timer-sc6531e.c). Only USB stayed alive because it also had hardware `IRQ 37`.
- **Fix:** Mapped `0x8b001000` (`0x1100` B) via `ioremap()`, wrote `APB_TIM02_EB = 0x00410000` to `0x8b0010a8`, pulsed `APB_TIM02_RST = 0x00002000` via `0x8b001068`/`0x8b002068` (`50 us` assert/deassert), and moved `request_irq()` ahead of `clockevents_config_and_register()`. Also added `cur_ticks` and `jiffies` to `/proc/kpd`.

---

## 12. First Full Standalone Pocket Linux Boot

- **`5a9e5d4a`** booted cleanly into a standalone `31×26` Linux 6.12 shell on `/dev/ttyLCD0` with a blinking green cursor, live `#` mode cycling (`[abc]` → `[ABC]` → `[123]`), working SMS multi-tap input, and `neofetch` executed directly from the physical keypad — alongside an independent USB shell on `/dev/ttySC0`.
- Rebranded the repository to **`sc6531e-linux`** (output binary **`build/sc6531e-linux.bin`**).
- Added **`CREDITS.md`** (Linux kernel, PicoLinux by Andrei-Alexandru Staicu, `fpdoom` by Ilya Kurdyukov, Monocypher, and AmorphousNeon) and **`BUILDING.md`** (full build steps + porting checklist for other SC6531E/SC6531DA devices).

---

## 13. `shutdown` / `poweroff` / `reboot` (`sc6531e-usb.c` + `user/system.c`)

- Wired SC6531E watchdog reset (`ADI_ANA_EN0/1` `0x1408`/`0x1410 |= BIT(2)`, `ADI_WDG_LOCK` `0x1060 = 0xe551`, `LOAD` `0x1040`/`0x1044` @ `32768 Hz`, `CTRL` `0x1048`) into `register_restart_handler(&sc_restart_nb)` (~`100 ms` reboot) and `pm_power_off = sc_power_off` (backlight off, USB D+ soft-disconnect, IRQs disabled, `0.5 s` reset — matching `fpdoom/syscode.c`'s `sys_exit()`).
- Updated `reboot_main()` in `user/system.c` (`shutdown -h now`, `shutdown -r now`, `poweroff`, `halt`, `reboot`) to announce status to stdout plus `/dev/ttyLCD0` and `/dev/ttySC0` (non-blocking), call `sync()`, and invoke `sys(NR_reboot, ...)` cleanly.
- Verified on hardware (`2e550ba3`): `shutdown` syncs and cleanly resets back to RTOS.

---

## 14. `[123]` 3-Line Scrollback & Option B Read-Only microSD

- **96-line color scrollback (`sc6531e-lcdcon.c`):**
  - Audited `user/` for `\x1b[5~` / `\x1b[6~`: `sh.c` ignores them, while `less.c`, `edit.c`, and `store.c` handle them (and full-screen apps use `\x1b[?1049h` alt screen).
  - Added a `96 × 31 × (1 + 2) = 8,928 B` ring buffer (`sb_chars` / `sb_fg`) in `.bss` plus `alt_screen` tracking (`\x1b[?1049h`/`1047h`/`47h`).
  - In `[123]` mode when `!alt_screen`, D-pad Up/Down scrolls **3 lines** per click with a yellow-on-blue `[^XX]` top-right badge (not gated on `ICANON`); snaps to live bottom on Enter, typing, or new output. In alt screen, emits `\x1b[5~` / `\x1b[6~`.
  - Exposed `scroll_off`, `sb`, and `alt` in `/proc/kpd`.
- **Read-only microSD (`sc6531e-sd.c` → `/dev/sd0`, `c 231:0` + `user/sd.c`):**
  - Exported mutex/spinlock-safe `sc6531e_adi_read_reg()` and `sc6531e_adi_update_bits()` from `sc6531e-usb.c` so USB and SD share ADI registers without racing.
  - Strictly read-only (`CMD17` PIO via `buf_port`, mutex-guarded so USB/TIM2 IRQs stay enabled, `.write = NULL`, `O_WRONLY`/`O_RDWR` → `-EROFS`, lazy init, bounded `jiffies` timeouts, SDHC/SDXC & SDSC CSD v1/v2 capacity parsing, `SD_IOC_GET_INFO`, `/proc/sd`).
  - Added compact read-only FAT32 CLI applet **`sd`** (`sd info`, `sd ls [path]` with LFN + 8.3 fallback, `sd cat <path>`, `sd cp <src> <dest>`) using ARM `_llseek` syscall `140` for >2 GiB cards.
  - **Build (`723d11b1`):** `build/sc6531e-linux.bin` = **`1,681,184 / 2,031,616` B** (`350,432` B free; `+12,288` B total), `root.romfs` = `515,072` B (`entries=286`, `bad_csum=0`, `bad_loops=0`, `non_final_hrd=0`, `/dev/sd0` `c 231:0`, `/bin/sd`), `vmlinux` delta `.text +4,796 B`, `.data +452 B`, `.bss +9,568 B`.
  - SHA-256: `723d11b1632589954888fd448a00be278680fc3038602c25f9f282361c750028`.

---

## 15. Full Codebase Audit & Hardening Waves 1–3 (`fullaudit.md`)

Completed a top-to-bottom multi-area audit documented in `fullaudit.md` (`5` CRITICAL, `32` HIGH, `59` MEDIUM, `60+` LOW), then patched across three waves while keeping networking applets, Monocypher, and `MK4` (`sc_power_off()` watchdog reset & `adi_lock`) intact:

- **Wave 1 (`7ef5eb79`):** Bootloader `B1` (`volatile` + barrier in HW LZMA reset pulse) & `B2` (`boot.ld` `ASSERT()`s + `build.sh` PSRAM bounds checks); kernel `K1`–`K4`, `MK2`, `MK7`–`MK9`; `usb_term_rs` `U1`–`U2`, `MU1`, `MU3`–`MU5`; userspace `MC1`, `C1`–`C6`, `E1`–`E4`, `E13`, `E15`, `MC12`, `E18`–`E22`.
- **Wave 2 (`30b63f04`):** `E5`–`E12`, `E14`, `E16`, `E17`, `MB1`–`MB6`, `MK1`, `MK3`, `MK5`, `MK6`, `B3`, `MC2`, `MC3`, `MC17`, `ME13`–`ME16`, `MU2`, `MU6`–`MU11`.
- **Wave 3 (`a605abd3`):** Core userspace `MC4`–`MC11`, `MC13`–`MC16` (`list()` recursion depth left uncapped; `expr`/`formula`/`skim` capped), extended userspace & desktop `ME1`–`ME12`, and high-value LOWs across `boot/start.S`, `boot/main.c`, `tools/mkromfs.py`, `sc6531e-usb.c`, `sc6531e-lcdcon.c`, `sc6531e-sd.c`, `user/edit.c`, `user/sd.c`, `user/init_it2163.c`, `user/build_arm.sh`, and `tools/usb_term_rs/`.
- **Verification:** All 5 drivers (`irq-sc6531e.c`, `timer-sc6531e.c`, `sc6531e-lcdcon.c`, `sc6531e-usb.c`, `sc6531e-sd.c`) verified byte-identical between `kernel/drivers/` and `src/drivers/misc/`.
  - `build/sc6531e-linux.bin`: **`1,673,120 / 2,031,616` B** (`358,496` B free), SHA-256 `a605abd3473ec148a86261baf084f7593f17b474c845b61cba187ca40c288b9a`.
  - `build/root.romfs`: `506,880` B (`vol='sc6531e-linux'`, `sb_csum=0x0`, `entries=285`, `hardlinks=229`, `bad_csum=0`, `bad_loops=0`).

---

## 16. `tools/usb_term.py` Reliability & Throughput Fixes

- Added `poll_exit()` so `Ctrl-]` and `Ctrl+C` exit immediately while waiting in `find_dev()` or during reconnect backoff.
- Drains up to `16` `EP_IN` packets per iteration (`15 ms` initial timeout, `1 ms` follow-up, `0 ms` `select` when saturated) and writes stdout via `write_all()` for short writes.
- Wrapped each session in `try`/`finally` calling `usb.util.dispose_resources(dev)` to prevent leaked `libusb` handles.
- Fixed raw-mode `stderr` warnings (`set_configuration`) to use `\r\n`, and retried up to `5` consecutive `USBTimeoutError`s around `dev.write(EP_OUT, ...)` before reconnecting.
- Removed unused `time` import. SHA-256: `fa9d9949dd6ae904eb00bee18ba5990a9ba1d3a7e27b816fdb713e648cdacb7a`.

---

## 17. `tools/usb_term_rs` Performance, Headless `--cli`, & Mouse-Drag Latency

- **UI & rendering optimizations:**
  - Moved periodic `enumerate_targets()` scanning to a background thread communicating via `mpsc` (zero hitches on startup or typing).
  - Refactored `Terminal` grid, `alt_grid`, and `FrameSnapshot` to `VecDeque<Vec<Cell>>` for O(1) full-screen scrolling with recycled `scrollback` row buffers and zero-copy `display_row()` slices.
  - Added `dirty_rows` tracking and `TermRenderCache` (per-row cached `bg_rects`, `underlines`, `special` glyphs, and `Arc<egui::Galley>` backed by a `4,096`-entry `(char, Color32)` glyph cache).
  - Kept `glow` `vsync: true` with event-driven `request_repaint()` so idle CPU stays near zero.
- **Headless `--cli` mode (`src/cli.rs`):**
  - Added `libc = "0.2"` under `[target.'cfg(unix)'.dependencies]` (already present in `Cargo.lock`; zero new downloads) and made `ctx` optional (`Option<egui::Context>`) in `backend.rs` to reuse the exact same USB/serial worker without `eframe`/`egui`.
  - Uses a `Drop` guard (`RawGuard`) for `termios` raw mode, `\r\n` `stderr` status messages, `Ctrl-]` exit (`Ctrl+C` also exits while disconnected), and unbuffered `libc::STDOUT_FILENO` writes.
- **Mouse-drag stutter fix (`src/backend.rs` & `src/cli.rs`):**
  - Reordered `run_usb_loop()` to service `q_out` completions and `rx_out` submissions **before** `EP_IN` (matching `usb_term.py`).
  - Added `coalesce_tx_queue()` to collapse consecutive SGR mouse-motion sequences (`\x1b[<32..35;X;YM`) to the latest coordinate while preserving all clicks, releases, wheel events, keystrokes, and `Ctrl+C`.
  - Lowered `EP_IN` drain cap to **`8`** packets when `q_out.pending() > 0` and **`16`** when idle, forwarding each completed packet immediately (no `rx_batch` holdback).
  - Cut idle sleep from `4 ms` → **`1 ms`** in `backend.rs` and idle `libc::poll()` timeout from `5 ms` → **`1 ms`** in `cli.rs`.
- **Verification:** `cargo build --release -j2` exited `0` with zero errors and zero warnings.

---

## 18. `/proc/battery`, `/proc/kpled`, `morse`, & Temporary `/proc/probe`

- **Battery / AUXADC (`sc6531e-usb.c` → `/proc/battery`, `0444`):**
  - Added mutex-serialized (`adc_lock`) lazy AUXADC init using `sc6531e_adi_read_reg()` / `sc6531e_adi_update_bits()` under `adi_lock` (keeping IRQs enabled during polling).
  - Enables `0x82001408` bit 5 and `0x8200140C` bits 5–6 (`ADI_ADC_RST`, leaving `ADI_ANA_EN1` at `0x1410` untouched for watchdog reset), pulses `ADC_SOFT_RST` (`0x82001414` bit 5: set `1`, `20 µs`, clear `0`), writes `0x82001348 = 0xE0`.
  - Conversion sequence writes `0x82001300 = 0x0001` (`START=0`), `0x82001304 = 0x0040` (CH0 `VBAT_DET`, large 3.0 V range, bit 5 cleared), clears `0x82001354 = 0x0FFF`, and writes `0x82001300 = 0x0003` (`START` 0→1 edge).
  - Non-failing diagnostic output reports `timeout=<0|1>`, `raw`, `chgr` (`0x8200155C` bit 2), `cv` (bit 4), `batdet` (`0x82001564` bit 9), plus hex dumps of `1408`, `140c`, `1414`, `1530` (`AUXAD_CTL`), `1300`, `1304`, `1348`, `134c`, `1350`, `1354`, `1358`, `135c`. Linear mV calibration deferred until `raw` is measured against a known voltage.
- **Keypad LED (`sc6531e-usb.c` → `/proc/kpled`, `0644`):**
  - Renamed initial `/proc/torch` (`0`/`1`) to `/proc/kpled` accepting levels `0`–`15` on `KPLED_CTRL` (`0x82001540`): `0` sets bit 11 (`KPLED_PD`), `1`–`15` clears bit 11 and writes `(level << 12)` into `[15:12]` (`0.9`–`79.2 mA`).
- **`morse` applet (`user/morse.c`):**
  - Added minimal freestanding applet (`morse [-b] [-u ms] TEXT...`, standard `1u/3u/1u/3u/7u` timing) targeting `/proc/kpled` (`4`/`0`) by default or `/proc/backlight` with `-b` (saves/restores previous brightness). Fixed freestanding `strcpy`/`atoi` → `memcpy`/inline digit loop.
- **Temporary torch/AUXADC probe (`sc6531e-usb.c` → `/proc/probe`, `0644`):**
  - Added `kpled`, `vibr` (`0x82001544` bit 8), `cama` (`0x82001438` with saved original), `camd` (`0x82001484` with saved original), `agpio <0-3> <0|1>` (`0x82001780` ADI `GPIO128–131`), `gpio <0-3> <0|1>`, and `gbank <0-4> <0-15> <0|1>` across `ioremap(0x8A000000, 0x280)` (banks `0`–`4`, stride `0x80`).
- **Latest build (`e5ed4203`):**
  - `build/sc6531e-linux.bin`: **`1,681,344 / 2,031,616` B** (`350,272` B free), SHA-256 `e5ed42031dd0e7b986341ccfc9459bc30f0dc8e0f70b6ea80716f05973b9141f`.
  - All 5 drivers verified byte-identical between `kernel/drivers/` and `src/drivers/misc/`.

---

## 19. Hardware Torch (`GPIO_22`), Upgraded `morse`, `torch`/`keypad`, & Stock AUXADC Sequence

- **Confirmed hardware torch via `/proc/probe`:**
  - Read-only `0x8B000000` dump plus temporary `gclk_set`/`gclk_clr` confirmed `GPIO_D` clocks needed to be enabled via the atomic SET register `writel((1u << 23) | (1u << 7), gclk_base + 0x10a8)` (no reset pulse to `0x8B001068`).
  - `gbank 1 6 1` (`GPIO_22`, bank 1 @ `0x8A000080` bit 6) lit the physical torch LED on **itel it2163**.
- **Promoted `/proc/torch` & removed `/proc/probe` (`sc6531e-usb.c`):**
  - Added `/proc/torch` (`0644`): configures `GPIO_22` as output (`dmsk`/`dir` bit 6 = `1`, `inen` bit 6 = `0`), writes `data` bit 6, and reads back `0`/`1`.
  - Removed temporary `/proc/probe` (`gclk_set`, `gclk_clr`, `gbank`, `gpio`, `agpio`, `vibr`, `cama`, `camd`) and narrowed `gpio0_base` `ioremap` back to `0x100` (keeping `gclk_base` at `0x1100` for `0x10a8`).
  - Kept `/proc/kpled` (`0`–`15`), `/proc/battery`, `/proc/backlight`, and `/proc/usb_ready` intact.
- **Stock `flash.bin` AUXADC sequence (`sc6531e-usb.c`):**
  - Added `sc_auxadc_hw_init()` matching `0x00DC3A` / `0x02541A` / `0x02546E`: RMW `0x1408 |= BIT(5)`, `0x140c |= 0x60`, pulse `0x1414` bit 5 (`20 µs` high / `20 µs` low), RMW `0x1300 |= BIT(0)` (no `0xffffu` clobber), direct write `0x1348 = 0x00e0u`.
  - Updated `sc_auxadc_sample_vbat()` to match `0x00DCEC` (`ch=0, scale=1`) with 1 retry (`0x00DD30`): RMW `0x1354 |= BIT(0)`, clear `0x1f | BIT(5)` / set `BIT(6)` on `0x1304`, RMW `0x1300 |= BIT(1)`, poll `0x135c & BIT(0)` (`2000 × 10 µs`), read `0x134c & 0x0fff`, clear `0x1354 |= 0x0fff`.
- **Upgraded `morse` & added `torch` / `keypad` shortcuts (`user/morse.c`, `user/tools.c`):**
  - `morse` now defaults to `/proc/torch` (`1`/`0`), adds `--kpled` (`15`/`0`), `--both`, `-b` (`/proc/backlight` with save/restore), `--wpm <1..40>` (default `12`, `dot_ms = 1200 / wpm`), `--loop`, `-h`/`--help`, and a clean `SIGINT`/`SIGTERM` handler (`NR_sigaction`) that shuts LED(s) off on exit.
  - Modes: `sos`, `beacon`, `blink`, `fast`, `strobe`, `double`, `heartbeat`, `random`, `on`, `off`, `raw "<dots/dashes>"`, and `text <message>` (`A–Z`, `0–9`, `.`, `,`, `?`, `/`, `-`).
  - Added `torch` (`-on`/`on`/`1`, `-off`/`off`/`0`, no-args read) and `keypad` (`-on`/`on` → `15`, `-off`/`off` → `0`, `<0..15>`, no-args read).
  - Renamed local `usage()` → `morse_usage()` to avoid conflicting with `pico.h`.
- **Latest build (`62a32cbe`):**
  - `build/sc6531e-linux.bin`: **`1,677,248 / 2,031,616` B** (`354,368` B free), `root.romfs` = `510,976` B, `/bin/sh` = `381,184` B, SHA-256 `62a32cbe8605b4390747ffc2f5e9ff368368df0314f5a085d1dda6582e736aa4`.
  - All 5 drivers verified byte-identical between `kernel/drivers/` and `src/drivers/misc/`.




