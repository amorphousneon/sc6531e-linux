# sc6531e-linux

> Standalone **Linux 6.12** on Spreadtrum SC6531E feature phones — `4 MiB` PSRAM, `128×160` SPI1 LCD, keypad shell, USB bulk console, and a native Rust GUI terminal, launched from [fpdoom](https://github.com/ilyakurdyukov/fpdoom)

![Arch](https://img.shields.io/badge/CPU-ARM926EJ--S%20%40%20208%20MHz-1f6feb?style=flat-square)
![Kernel](https://img.shields.io/badge/Linux-6.12.123-238636?style=flat-square)
![RAM](https://img.shields.io/badge/PSRAM-4%20MiB-8957e5?style=flat-square)
![Client](https://img.shields.io/badge/Host%20GUI-Rust%20%28eframe%2Fegui%29-dea584?style=flat-square)

> **Currently tested on:** **itel it2163** (Spreadtrum SC6531E, `MEM_REMAP == 0`)
>
> **Zero upstream patches:** Packaged as a single self-contained `.bin` launched directly from [Ilya Kurdyukov's upstream `fpdoom`](https://github.com/ilyakurdyukov/fpdoom) (`fpmenu`) — **no modifications to upstream `fpdoom` are required.**

---

## What It Does

- **Standalone pocket Linux terminal (`/dev/ttyLCD0`):** Full interactive `/bin/sh` (`31×26` grid, `3×5` font, blinking green cursor) on the built-in `128×160` SPI1 LCD with DECSC/DECRC, `CSI 6n`, and a **96-line color scrollback buffer** (`3` lines per click in `[123]` mode).
- **Built-in keypad matrix + SMS multi-tap:** `25 ms` debounced scanner (no `CONFIG_INPUT`/`evdev` bloat) using the device's own firmware keymap extracted at boot via SC6531E HW LZMA. Includes `abc` / `ABC` / `123` (and `[^XX]` scrollback) indicator in the top-right corner.
- **Read-only microSD access (`sd`):** Lazy PIO SDIO0 driver (`/dev/sd0`, `c 231:0`) + compact userspace FAT32 CLI (`sd info`, `sd ls`, `sd cat`, `sd cp`) with LFN support and zero `CONFIG_BLOCK`/`CONFIG_FAT_FS` bloat.
- **Clean power control:** `shutdown -h now`, `shutdown -r now`, `poweroff`, `halt`, and `reboot` announce status on both TTYs, call `sync()`, and trigger the SC6531E watchdog reset.
- **Dual independent shells:** `/dev/ttyLCD0` (keypad + LCD) and `/dev/ttySC0` (USB `1782:4d00` bulk console) run separate `/bin/sh` instances so they never clobber each other.
- **Zero-Zadig Windows USB:** Built-in Microsoft OS 1.0 (WCID / `MSFT100` / `WINUSB`) descriptors auto-bind WinUSB on Windows 10/11.
- **Native cross-platform terminal (`tools/usb_term_rs/`):** Pure-Rust `eframe`/`egui` + `vte` + `nusb` + `serialport` client with truecolor, synchronized output (`\033[?2026h`), O(1) ring-buffer scrollback, cached row rendering, SGR mouse reporting with drag coalescing, auto-reconnect, `TransferError::Fault` recovery, and a headless `--cli` mode (Unix/Linux).
- **IRQ-friendly display driver:** Normal SPI1 LCD flushes run in a process-context workqueue under a mutex so USB interrupts are never starved.
- **Lean userspace:** Static ARM926EJ-S `/bin/init`, `/bin/sh` (200+ built-in commands including `neofetch`, `edit`, `ls`, `cat`, `ps`, `dmesg`), and `/bin/desktop` packed inside `root.romfs`.

---

## How It Works

### Memory Map (`MEM_REMAP == 0`)

| Region | Address | Size | Purpose |
| :--- | :--- | :--- | :--- |
| NOR Flash (XIP RO) | `0x00000000..0x003FFFFF` | `4 MiB` | Source firmware (`TRAPGAMI` → `DRPS` → `COLBGAMI` keymap) |
| Internal SRAM (`KPD1`) | `0x40007F00..0x40007F4B` | `76 B` | Bootloader → kernel keymap handoff (`magic=0x4b504431`) |
| Internal SRAM Stack | `0x40008FF0` (grows down) | — | Boot stub temporary stack |
| PSRAM (Boot / Kernel) | `0x04000000..0x04365FFF` | `~3.4 MiB` | Boot stub, uncompressed Linux `Image` @ `0x04008000` |
| PSRAM (DTB) | `0x04366000..0x0436DFFF` | `32 KiB` | Flattened Device Tree |
| PSRAM (`root.romfs`) | `0x0436E000..0x043F5FFF` | `~500 KiB` | Read-only ROMFS root filesystem (`mtd-rom`) |
| PSRAM (Framebuffer) | `0x043F6000..0x043FFFFF` | `40 KiB` | Shared `128×160` RGB565 framebuffer (boot stub + `lcdcon`) |

### Boot Flow

1. `fpmenu` loads `build/sc6531e-linux.bin` (must stay under **`2,031,616` B**) at `0x04000000`.
2. [boot/main.c](boot/main.c) initializes the `128×160` LCD console, copies `root.romfs` and `DTB` into top PSRAM, extracts the firmware keymap via SC6531E HW LZMA (`0x20e00000`, `500 ms` timeout) into `0x40007f00`, copies `Image` to `0x04008000`, and jumps cleanly with MMU/caches off.
3. Linux 6.12 boots with `irq-sc6531e`, `timer-sc6531e` (`TIM2@26MHz` + `SYST@1kHz`), `sc6531e-usb` (`IRQ 37`), and `sc6531e-lcdcon` (`/dev/ttyLCD0` + keypad scanner).
4. `/bin/init` mounts `/proc` and `/tmp`, dims the backlight to `25%` via `/proc/backlight`, and spawns independent shells on `/dev/ttySC0` and `/dev/ttyLCD0`.

---

## Keypad Mapping (`/dev/ttyLCD0`)

Polled every `25 ms` with edge debounce and a `600 ms` multi-tap commit window:

| Key (Raw Code) | `abc` | `ABC` | `123` |
| :--- | :--- | :--- | :--- |
| `2` (`0x32`) | `abc2` | `ABC2` | `2` |
| `3` (`0x33`) | `def3` | `DEF3` | `3` |
| `4` (`0x34`) | `ghi4` | `GHI4` | `4` |
| `5` (`0x35`) | `jkl5` | `JKL5` | `5` |
| `6` (`0x36`) | `mno6` | `MNO6` | `6` |
| `7` (`0x37`) | `pqrs7` | `PQRS7` | `7` |
| `8` (`0x38`) | `tuv8` | `TUV8` | `8` |
| `9` (`0x39`) | `wxyz9` | `WXYZ9` | `9` |
| `1` (`0x31`) | `.,?!'"-1` | `.,?!'"-1` | `1` |
| `0` (`0x30`) | ` 0` (space, `0`) | ` 0` | `0` |
| `*` (`0x2a`) | `/-._\|><~:*` | `/-._\|><~:*` | `/-._\|><~:*` |
| `#` (`0x23`) | Cycle mode `abc` → `ABC` → `123` | | |
| D-pad Up / Down (`0x04` / `0x05`) | `\x1b[A` / `\x1b[B` | `\x1b[A` / `\x1b[B` | 3-line scrollback (`[^XX]` badge; `\x1b[5~` / `\x1b[6~` in alt screen) |
| D-pad Left / Right (`0x06` / `0x07`) | `\x1b[D` / `\x1b[C` | `\x1b[D` / `\x1b[C` | `\x1b[D` / `\x1b[C` |
| Center / Dial (`0x0d` / `0x01`) | Enter (`\r`) | | |
| Left softkey (`0x08`) | Tab (`\t`) | | |
| Right softkey / Back (`0x09`) | Short: Backspace (`\x7f`) · Hold `>800 ms`: Ctrl+C (`\x03`) | | |

---

## Building & Flashing

See **[BUILDING.md](BUILDING.md)** for the full build walkthrough, SD card setup, and a complete porting checklist covering every hardcoded `itel it2163` / SC6531E value you need to change for another device.

Prerequisites: `arm-none-eabi-gcc`, `dtc`, `python3`, and Rust (`cargo`) for the host GUI client.

Quick build:

```sh
# 1. Build Linux kernel Image
env PATH="$PWD/tools:/usr/local/bin:/usr/bin:/bin" \
  make -C src ARCH=arm CROSS_COMPILE=arm-none-eabi- Image -j$(nproc)

# 2. Build static ARM926EJ-S userspace and pack build/root.romfs
./user/build_arm.sh

# 3. Assemble self-contained build/sc6531e-linux.bin
./build.sh
```

> Pass `KPD_SAFE_SKIP=1 ./build.sh` to skip flash/LZMA keymap extraction during boot debugging.

Copy `build/sc6531e-linux.bin` to `/fpbin/sc6531e-linux.bin` on your SD card and launch it from **upstream `fpdoom`'s `fpmenu`** (`config.txt`) — no fork or patches to `fpdoom` needed.

### Host Terminal (`tools/usb_term_rs/`)

```sh
cargo build --release --manifest-path tools/usb_term_rs/Cargo.toml
./tools/usb_term_rs/target/release/usb_term_rs --usb        # GUI mode
./tools/usb_term_rs/target/release/usb_term_rs --cli --usb  # Headless CLI (Ctrl-] to quit)
```

Or use the minimal Python script:

```sh
python3 tools/usb_term.py
```

---

## Read-Only microSD (`sd`)

Access a FAT32 microSD card via `/dev/sd0` (`c 231:0`, lazy PIO init, strictly read-only — zero `CONFIG_BLOCK`/`CONFIG_FAT_FS` overhead):

```sh
sd info              # card type, capacity, MBR/FAT32 info, volume label
sd ls [path]         # compact listing (LFN + 8.3 fallback)
sd cat <path>        # stream file to stdout
sd cp <src> <dest>   # copy file from microSD to RAM (e.g. /tmp/...)
```

---

## Debug Interfaces

| Path | Mode | Description |
| :--- | :--- | :--- |
| `/proc/kpd` | `0444` | Live keypad `ticks`, `cur_ticks`, `jiffies`, `mode`, `scroll_off`, `sb`, `alt`, raw registers (`ctrl`/`raw`/`st`/`en`/`pol`/`deb`/`div`), `magic`/`rows`/`cols`, last event, and extracted `kpd_map[]` |
| `/proc/sd` | `0444` | microSD `state`, `type`, `rca`, `sectors`, `mib`, `last_cmd`, `last_err`, and `int_st` |
| `/proc/backlight` | `0644` | Read/write LCD backlight percentage (`0`–`100`); `init` defaults to `25` |
| `/proc/torch` | `0644` | Read/write hardware torch LED (`GPIO_22`, `0` or `1`) |
| `/proc/kpled` | `0644` | Read/write keypad LED brightness (`0` = off, `1`–`15` = `0.9`–`79.2 mA`) |
| `/proc/battery` | `0444` | AUXADC CH0 (`VBAT_DET`) sample, `chgr`/`cv`/`batdet` flags, and raw register diagnostics |
| `/proc/usb_ready` | `0444` | USB host enumeration readiness flag |

---

## Torch, Keypad LED & Morse Commands

Built directly into `/bin/sh` (and hardlinked under `/bin/`):

```sh
# Hardware torch (/proc/torch, GPIO_22)
torch                 # print current state (0 or 1)
torch -on             # turn on  (also accepts: on, 1)
torch -off            # turn off (also accepts: off, 0)

# Keypad LED (/proc/kpled, KPLED_CTRL)
keypad                # print current level (0..15)
keypad -on            # max brightness 15 (also accepts: on)
keypad -off           # turn off 0 (also accepts: off)
keypad 4              # set brightness 0..15

# Morse & blink modes (defaults to /proc/torch; Ctrl+C turns LEDs off cleanly)
morse sos
morse --both --wpm 15 text "HELLO WORLD"
morse --kpled --loop raw "... --- ..."
morse -b beacon
```

**`morse` flags:** `--kpled` (drive `/proc/kpled` `15`/`0`), `--both` (torch + keypad), `-b` (blink `/proc/backlight`, restoring previous level), `--wpm N` (`1`–`40`, default `12`), `--loop` (repeat `text`/`raw`), `-h`/`--help`.

**`morse` modes:** `sos`, `beacon`, `blink` (1 Hz), `fast` (`100 ms`), `strobe` (`40 ms`), `double`, `heartbeat`, `random`, `on`, `off`, `raw "<dots/dashes>"`, `text <message>` (`A–Z`, `0–9`, `.`, `,`, `?`, `/`, `-`).

---

## Documentation & Credits

- **[BUILDING.md](BUILDING.md)** — Full build steps, host clients, and porting guide for other SC6531E / SC6531DA devices.
- **[DEVLOG.md](DEVLOG.md)** — Full chronological bring-up journal (blink/morse debugging, `MEM_REMAP == 0`, GCC `-Os` `udf #0`, `TIM2` clock gating, and every bug fix along the way).
- **[CREDITS.md](CREDITS.md)** — Full attributions and upstream links:
  - **Author:** **AmorphousNeon**
  - **Linux Kernel** (Linus Torvalds & contributors, GPL-2.0) — https://www.kernel.org/
  - **PicoLinux** by **Andrei-Alexandru Staicu** — https://github.com/andrei-staicu/picolinux
  - **fpdoom** by **Ilya Kurdyukov** — https://github.com/ilyakurdyukov/fpdoom (runs directly from unmodified upstream `fpdoom` / `fpmenu`)
  - **Monocypher** — https://monocypher.org/
