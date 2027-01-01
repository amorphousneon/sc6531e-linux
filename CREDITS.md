# Credits & Acknowledgments

**sc6531e-linux** is built by **AmorphousNeon** and stands on the shoulders of the following open-source projects and authors:

## Primary Upstreams

- **Linux Kernel (`6.12`)** — Created by **Linus Torvalds** and maintained by thousands of contributors worldwide under the **GPL-2.0** license.
  - https://www.kernel.org/
- **PicoLinux** — Created by **Andrei-Alexandru Staicu**.
  - https://github.com/andrei-staicu/picolinux
  - Provided the inspiration and foundation for the ultra-lean static userspace (`sh`, coreutils, `desktop`), ROMFS layout, and kernel-shrinking techniques adapted for ARM926EJ-S and `4 MiB` PSRAM in this port.

## Libraries & Hardware References

- **Monocypher** — Loup Vaillant and contributors (CC0-1.0 / BSD-2-Clause), used for lightweight crypto primitives in userspace/boot tooling.
  - https://monocypher.org/
- **fpdoom / SC6531E bare-metal tooling** — **Ilya Kurdyukov** and contributors, referenced for Spreadtrum SC6531E hardware initialization (LCDC/SPI1, ADI backlight/LDO, UDC USB, HW LZMA, keypad matrix, and `TIM2` clock/reset registers).
  - https://github.com/ilyakurdyukov/fpdoom
- **Rust Host GUI (`tools/usb_term_rs/`)** — Built with `eframe`/`egui`, `vte`, `nusb`, and `serialport`.

## Author

- **AmorphousNeon** — SC6531E (`itel it2163`) Linux 6.12 port, bootloader, hardware LZMA keymap handoff, `/dev/ttyLCD0` + SMS multi-tap keypad driver, `sc6531e-usb` WCID gadget driver, `timer-sc6531e` fixes, and `usb_term_rs` native GUI terminal.
