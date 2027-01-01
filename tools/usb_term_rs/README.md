# usb_term_rs

Cross-platform (Linux + Windows) **native GUI terminal emulator** for **sc6531e-linux** on the itel it2163 (SC6531E, `1782:4d00`).

Built with pure Rust (`eframe`/`egui` + `vte` + `nusb` + `serialport`) — no Electron, WebKitGTK, or Tauri.

## Features
- Native window on Linux (Wayland/X11) and Windows 10/11
- Embedded VT/ANSI terminal emulator (`vte` + custom cell buffer):
  - 24-bit truecolor (`38;2;R;G;B`, `48;2;R;G;B`), 256-color, bold/dim/underline/inverse
  - Main + alternate screen buffers, 2000-line scrollback, cursor & erase ops
  - Synchronized output (`\033[?2026h` / `\033[?2026l`) for tear-free `desktop -d` rendering
  - Crisp vector-drawn block/half-block, quadrant, Braille (`Plot`), box-drawing, and circle glyphs
  - Dynamic `cols × rows` resize (responds to `CSI 18t` and `CSI 6n` so `resize` works automatically)
  - Full keyboard (arrows, Enter, Backspace, Ctrl combos, F1–F12) + SGR mouse (`?1000h`/`1002h`/`1003h`/`1006h`) + bracketed paste
- Top toolbar:
  - Auto-detected device dropdown (`USB 1782:4d00` direct bulk + enumerated `COM*` / `/dev/tty*` ports)
  - Editable custom port input (`COM4`, `/dev/ttyUSB0`, etc.)
  - Refresh, Connect/Disconnect, Auto-reconnect toggle, live status dot, and `cols×rows` readout

## Build

```bash
cd tools/usb_term_rs
cargo build --release -j 2
```

Binary output:
- Linux: `tools/usb_term_rs/target/release/usb_term_rs`
- Windows: `tools\usb_term_rs\target\release\usb_term_rs.exe`

## Run

```bash
# Open GUI window (pick device in toolbar)
./target/release/usb_term_rs

# Open GUI window and auto-connect to 1782:4d00 immediately
./target/release/usb_term_rs --usb

# Open GUI window and auto-connect to a serial port
./target/release/usb_term_rs --port /dev/ttyUSB0
./target/release/usb_term_rs --port COM4
```

Inside the session, run `resize` then `desktop -d` for the full truecolor desktop GUI inside the window.

## Linux Setup (udev rule)

To connect to `1782:4d00` without `sudo`:

```bash
echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="1782", ATTR{idProduct}=="4d00", MODE="0666"' | sudo tee /etc/udev/rules.d/99-sc6531e-linux.rules
sudo udevadm control --reload-rules && sudo udevadm trigger
```

## Windows Setup (Zero-Zadig Auto-Bind)

`sc6531e-linux.bin` advertises **Microsoft OS 1.0 (WCID)** descriptors (`0xEE` `"MSFT100"` + `wIndex = 0x0004` Extended Compat ID `"WINUSB"` for interface `0`, `bcdDevice = 0x0203`), so Windows 10/11 automatically binds `WinUSB` to `1782:4d00` without Zadig. Then run:

```powershell
.\target\release\usb_term_rs.exe --usb
```
