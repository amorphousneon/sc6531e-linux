# Building & Porting `sc6531e-linux`

This guide covers building the firmware image and host terminal from scratch, plus **every hardcoded itel it2163 / SC6531E assumption** you may need to adapt when porting to another Spreadtrum SC6531E (or SC6531DA) feature phone.

---

## 1. Prerequisites

| Tool | Purpose |
| :--- | :--- |
| `arm-none-eabi-gcc` / `binutils` | Cross-compiling the boot stub, Linux 6.12 kernel (`Image`), and static userspace ELFs |
| `dtc` (Device Tree Compiler) | Compiling `kernel/sc6531e-it2163.dts` → `build/sc6531e-it2163.dtb` |
| `python3` | Running `tools/mkromfs.py` and `build.sh` size checks |
| `make` | Building the Linux kernel |
| Rust (`cargo`) | Optional — building the native GUI terminal (`tools/usb_term_rs/`) |
| `pyusb` | Optional — running the minimal Python terminal (`tools/usb_term.py`) |

---

## 2. Full Build Steps

Run all commands from the repository root.

### A. Linux Kernel (`Image`)

```sh
env PATH="$PWD/tools:/usr/local/bin:/usr/bin:/bin" \
  make -C src ARCH=arm CROSS_COMPILE=arm-none-eabi- Image -j$(nproc)
```

> **Note:** `tools/bc` is included in `PATH` because kernel builds expect `bc`. If you modify any driver inside `kernel/drivers/`, copy it into `src/drivers/misc/` so both copies stay identical before building `Image`:
>
> ```sh
> cp kernel/drivers/sc6531e-lcdcon.c kernel/drivers/sc6531e-usb.c kernel/drivers/sc6531e-sd.c kernel/drivers/timer-sc6531e.c src/drivers/misc/
> ```

### B. Static Userspace & `root.romfs`

```sh
./user/build_arm.sh
```

This builds `/bin/init`, `/bin/sh` (with 200+ built-in commands including `sd`), and `/bin/desktop`, creates `/dev/@*` device nodes (including `/dev/ttyLCD0` `c 230:0`, `/dev/ttySC0` `c 229:0`, and `/dev/sd0` `c 231:0`), and packs `build/root.romfs` via `tools/mkromfs.py`.

### C. Self-Contained Firmware Image (`build/sc6531e-linux.bin`)

```sh
./build.sh
```

`build.sh` patches the exact `root.romfs` size (4 KB-aligned) into the DTS, compiles the DTB, embeds `Image` + DTB + `root.romfs` into the boot stub, links `build/sc6531e-linux.elf`, outputs `build/sc6531e-linux.bin`, verifies it stays under `fpmenu`'s **`2,031,616` B** ceiling, and prints the SHA-256.

- **Debug bypass:** Run `KPD_SAFE_SKIP=1 ./build.sh` to skip flash/HW LZMA keymap extraction in `boot/main.c`.

### D. Deploying to SD Card (`fpmenu`)

1. Copy `build/sc6531e-linux.bin` to `/fpbin/sc6531e-linux.bin` on your FAT32 SD card.
2. Add an entry in `/fpbin/config.txt` matching your `fpmenu` format (same style as your other `.bin` entries).
3. Launch from `fpmenu`.

### E. Host Terminal Clients

**Native Rust GUI (`tools/usb_term_rs/` — Linux & Windows):**

```sh
cargo build --release --manifest-path tools/usb_term_rs/Cargo.toml
./tools/usb_term_rs/target/release/usb_term_rs --usb
```

Useful CLI flags: `--cli` (headless terminal bridge without GUI; Unix/Linux, `Ctrl-]` to quit), `--usb` (auto-attach `1782:4d00`), `--port <path>` (e.g. `COM4` or `/dev/ttyUSB0`), `--baud <rate>`. On Windows 10/11, the gadget exposes Microsoft OS 1.0 WCID (`WINUSB`) descriptors so no Zadig install is required.

**Minimal Python CLI (`tools/usb_term.py`):**

```sh
python3 tools/usb_term.py
```

---

## 3. Porting Checklist (Hardcoded `itel it2163` / SC6531E Values)

If you are porting this codebase to a different SC6531E / SC6531DA phone, check **every** item below:

### A. PSRAM Base Address (`MEM_REMAP`)
This `itel it2163` runs with `MEM_REMAP == 0`, so PSRAM starts at **`0x04000000`** (4 MiB: `0x04000000..0x043FFFFF`). Some SC6531E boards boot with `MEM_REMAP == 1` (`0x14000000`) or `3` (`0x34000000`), and some have `8 MiB` PSRAM instead of `4 MiB`.

Files to update if your PSRAM base or size differs:
- **`boot/boot.ld`:** `IMAGE_START = 0x04000000;`
- **`boot/main.c`:** `IMAGE_DST` (`0x04008000`), `DTB_DST` (`0x04366000`), `ROMFS_DST` (`0x0436e000`), `FB_ADDR` (`0x043f6000`), `LZMA_TMP_BUF` (`0x041f0000`), `LZMA_TMP_MAX` (`0x00160000`).
- **`kernel/sc6531e-it2163.dts`:** `memory@04000000` (`reg = <0x04000000 0x00366000>`), `flash@04180000` placeholder (also update the `sed` command in `build.sh`).
- **`kernel/sc6531e_defconfig` & `src/.config`:** `CONFIG_PHYS_OFFSET` / `CONFIG_DRAM_BASE` (rebuild the kernel `Image` after changing).
- **`kernel/drivers/sc6531e-lcdcon.c`:** `SHARED_FB_ADDR` (`0x043f6000`).

> **Tip:** If `boot/main.c` hangs right after jumping to Linux, verify your runtime `_start` address matches `IMAGE_START`. Reading from `0x14000000` when `MEM_REMAP == 0` reads NOR flash (`0xE59FF04C`) instead of PSRAM.

### B. Display Resolution, Bus & Framebuffer
Hardcoded for **`128×160` RGB565** over **SPI1 (`0x69000000`)** with parallel LCM fallback (`0x20800000` / `0x60000000`):
- **`boot/main.c`:** `FB_ADDR`, `LCDC_BASE` (`0x20d00000`), `PIN_SPI1_CLK` (`0x8c00013c`), `SPI1_BASE` (`0x69000000`), `LCM_REG_BASE` (`0x20800000`).
- **`kernel/drivers/sc6531e-lcdcon.c`:** `SHARED_FB_ADDR`, `SHARED_FB_SIZE` (`128 * 160 * 2`), `MAX_COLS` (`31`), `MAX_ROWS` (`26`), `SB_LINES` (`96` — 3-line scrollback ring in `[123]` mode, `8,928 B` `.bss`), and the `fb_w * fb_h > (128u * 160u)` check inside `sc6531e_lcdcon_init()`.
- For a **`240×320`** panel, resize `SHARED_FB_SIZE` (`153,600 B`), reserve `~152 KiB` at the top of PSRAM, shift `ROMFS_DST`/`DTB_DST` down accordingly, and adjust `MAX_COLS`/`MAX_ROWS`.

### C. Keypad Matrix & Firmware Keymap Extraction
`boot/main.c` scans NOR flash (`0x00000000..0x00200000`) for a direct keymap or `TRAPGAMI` → `DRPS` → `COLBGAMI` (decoded by SC6531E HW LZMA @ `0x20e00000`) and hands it to Linux via internal SRAM:
- **`boot/main.c`:** `KPD_SRAM_ADDR` (`0x40007f00`), `LZMA_BASE` (`0x20e00000`), `LZMA_TMP_BUF` (`0x041f0000`). Keep `-fno-delete-null-pointer-checks` and `kpd_rd32()` inline asm so GCC `-Os` does not turn reads from `0x00000000` into `udf #0`.
- **`kernel/drivers/sc6531e-lcdcon.c`:** `KEYPAD_BASE_ADDR` (`0x87000000`), `APB_PWR_EN_ADDR` (`0x8b0010a8`), `KPD_SRAM_ADDR` (`0x40007f00`), and the raw keycode table in `kpd_handle_key()` / `kpd_multitap_seq()` (`0x01`=DIAL, `0x04..0x07`=D-pad, `0x08`=LSOFT, `0x09`=RSOFT, `0x0d`=CENTER, `0x23`=`#`, `0x2a`=`*`, `0x30..0x39`=`0..9`).
- **Debugging a different keypad:** Boot over USB and run `cat /proc/kpd` idle and while holding each key to inspect live `raw`, `st`, `last_rc`, and the extracted `map:`.

### D. Backlight, Clocks, Torch, KPLED & AUXADC
- **Backlight register:** `ADI_WHTLED_CTRL` (`0x8200153c`) in `boot/main.c` and `kernel/drivers/sc6531e-usb.c`. Different Spreadtrum PMIC revisions can use different ADI offsets.
- **Hardware torch (`GPIO_22`):** `sc6531e-usb.c` enables `GPIO_D` APB/RTC clocks via `0x8B0010A8 = (1 << 23) | (1 << 7)` (no reset pulse to `0x8B001068`) and drives bank 1 bit 6 at `0x8A000080` (`dmsk`/`dir`/`inen`/`data`) via `/proc/torch`. On another phone, adjust `GPIO_BANK1_OFF` and `TORCH_GPIO_BIT`.
- **Keypad LED (`KPLED_CTRL`):** `0x82001540` via `/proc/kpled` (`0` sets bit 11 `KPLED_PD`; `1`–`15` writes `(level << 12)` into `[15:12]`).
- **Battery / AUXADC:** `sc6531e-usb.c` uses `0x82001408` bit 5, `0x8200140C` bits 5–6, `0x82001414` bit 5 (`ADC_SOFT_RST` pulse), `0x82001300`–`0x8200135C` (CH0 `VBAT_DET`), `CHGR_STATUS` (`0x8200155C`), and `MIXED_CTRL1` (`0x82001564`) via `/proc/battery`.
- **Timer (`TIM2` + `SYST`):** `kernel/drivers/timer-sc6531e.c` enables `APB_TIM02_EB = 0x00410000` (`0x8b0010a8`) and pulses `APB_TIM02_RST = 0x00002000` (`0x8b001068` / `0x8b002068`). Without this, `jiffies` stalls and all `timer_list` callbacks (keypad, cursor blink) never fire.
- **Bootargs & `lpj`:** `kernel/sc6531e-it2163.dts` sets `lpj=1040000` (tuned for 208 MHz ARM926EJ-S).

### E. USB Gadget, Power Control & Host Client
- **`kernel/drivers/sc6531e-usb.c`:** `AHB_USB_PWR` (`0x20501080`), `GR_USB_CTRL` (`0x8b000220`), `ADI_LDO_USB` (`0x8200147c`), UDC base (`0x90000000`), `IRQ 37` (`INTC1 bit 5`), VID/PID `1782:4d00`, endpoints `EP_OUT = 0x02` / `EP_IN = 0x83`.
- **Watchdog reboot / power-off (`sc6531e-usb.c`):** `ADI_ANA_EN0` (`0x1408`), `ADI_ANA_EN1` (`0x1410`), `ADI_WDG_BASE` (`0x1040`), `ADI_WDG_LOCK` (`0x1060 = 0xe551`). Wired to `register_restart_handler()` (`reboot`) and `pm_power_off` (`poweroff` / `shutdown -h now`).
- **Shared ADI helpers:** `sc6531e_adi_read_reg()` and `sc6531e_adi_update_bits()` are exported under `adi_lock` so USB and SD never race on ADI registers.
- **`tools/usb_term_rs/src/backend.rs` & `tools/usb_term.py`:** Update VID/PID or endpoint numbers if you change them in `sc6531e-usb.c`.

### F. Read-Only microSD (`SDIO0`)
- **`kernel/drivers/sc6531e-sd.c` (`/dev/sd0`, `c 231:0`):** `SDIO0_BASE_ADDR` (`0x20700000`), AHB enable (`0x20501080 = 0x200`), soft reset (`0x20501040`/`0x20502040 = 0x100`), slot select (`0x205000b0`), 48 MHz clock mux (`0x8d200044`), pinmux (`0x8c00009c..0x8c0000b0`, 6 pins), `ADI_LDO_SD_REG2` (`0x1460` bit 0 clear).
- **Strictly read-only:** Lazy PIO (`CMD17` via `buf_port`), mutex-guarded so USB/TIM2 IRQs stay enabled, bounded `jiffies` timeouts, `/proc/sd` debug output.
- **`user/sd.c`:** Compact read-only FAT32 CLI (`sd info`, `sd ls [path]`, `sd cat <path>`, `sd cp <src> <dest>`) supporting MBR + superfloppy, LFN + 8.3, and >2 GiB cards via ARM `_llseek` (`140`).
- **Device node:** Matches `sd0,c,231,0` in `user/build_arm.sh`.

### G. Branding & Hostname
If you fork for another model, update:
- `kernel/sc6531e_defconfig` & `src/.config` (`CONFIG_LOCALVERSION`, `CONFIG_DEFAULT_HOSTNAME`)
- `user/init_it2163.c` (hostname and `PS1` prompt)
- `user/build_arm.sh` (`VERSION`, `/etc/os-release`, `/etc/hostname`, `mkromfs` label)
- `user/system.c` (`about_main`, `neofetch_main`)
- `user/etc/motd`, `user/desk/main.c` top bar, `boot/main.c` banner
