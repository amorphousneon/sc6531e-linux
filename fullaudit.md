# sc6531e-linux Full Codebase Audit

Comprehensive read-only security & bug audit performed across the entire `sc6531e-linux` codebase using 5 parallel subsystem auditors (`boot/` & build, `kernel/drivers/`, core userspace, extended userspace & `desktop`, and `tools/usb_term_rs/`). No source files were modified.

- **Untouched read-only boundaries:** `tools/usb_term.py`, upstream `fpdoom` / `fpj2me-unified` references.
- **Driver sync parity:** All 5 SC6531E drivers (`irq-sc6531e.c`, `timer-sc6531e.c`, `sc6531e-lcdcon.c`, `sc6531e-usb.c`, `sc6531e-sd.c`) are byte-identical between `kernel/drivers/` and `src/drivers/misc/`, and `boot/mini_font.h` matches `src/drivers/misc/mini_font.h`.
- **Two previously reported `nano` / `usb_term_rs` bugs included & highlighted:**
  1. **`Ctrl+X` / `Ctrl+C` dropped in `usb_term_rs`:** [HIGH #U1](#u1-eguieventcopy-and-eventcut-drop-ctrlc-and-ctrlx) — `tools/usb_term_rs/src/main.rs:275-312`
  2. **`F10` (`\x1b[21~`) prints `~` in `nano`/`vi`:** [MEDIUM #C1](#c1-editc-f10-x1b21-and-multi-digit-csi-sequences-leak-trailing--and-mis-map-keys) — `user/edit.c:34-39`

## Summary by Severity & Subsystem

| Subsystem | CRITICAL | HIGH | MEDIUM | LOW (groups/items) |
| :--- | :---: | :---: | :---: | :---: |
| Bootloader, Build & `mkromfs` | 0 | 3 | 6 | 8 |
| Kernel SC6531E Drivers | 0 | 4 | 9 | 9 |
| Core Userspace (`sh`, `edit`, `sd`, `system`, `lib`, `init`) | 0 | 6 | 17 | 9 |
| Extended Userspace & `desktop` | 5 | 17 | 16 | 30+ (grouped) |
| Host Rust Terminal (`tools/usb_term_rs`) | 0 | 2 | 11 | 8 |
| **Total Verified** | **5** | **32** | **59** | **60+** |

*(Note: `boot/crypto/*` Monocypher was excluded from bootloader scope since it is only compiled into userspace `sh`. `build/root.romfs` currently validates cleanly: 286 entries, `bad=0`, superblock checksum OK.)*

---

## CRITICAL (5)

Immediate crashes (SIGSEGV / data abort / hang) or major stack/BSS buffer overflows on SC6531E ARM926EJ-S.

### E1. Leftover RP2350 MMIO dereferences in `gpio`, `adc`, `temp`, `levels`, `centi`
- **Location:** `user/tools.c:59-138`
- **Root cause & impact:** Comments claim SC6531E stubs, but the functions directly read/write RP2350 peripheral addresses (`0xd0000000`, `0x40028000`, `0x40038000`, `0x400a0000`, `0x40020000`, `0x400b0028`) via `R32(...)`. Invoking `gpio`, `adc`, or `temp` causes an immediate SIGSEGV/data abort (or infinite busy-wait loop at line 71) on SC6531E.
- **Minimal fix:** Guard with `#ifdef RP2350` or return `-ENODEV` / `bad("not supported on SC6531E")`, and stub `centi()`, `adc()`, `levels()` to return `0`.

### E2. Leftover RP2350 MMIO dereferences in `mcp` (`read_analog` and `board_status`)
- **Location:** `user/mcp.c:201, 215-220`
- **Root cause & impact:** `analog()` (`read_analog`, exposed even under `--read-only`) dereferences RP2350 `PADS_BANK0` (`0x40038000`) and `SIO` (`0xd0000030`) and calls `adc()`. `status_()` (`board_status`) calls `centi()`. Both crash/hang on SC6531E.
- **Minimal fix:** Return an error for `read_analog` and omit/stub temperature in `status_()` on SC6531E.

### E3. Leftover RP2350 MMIO & `SHM_ADDR` dereferences in `daemon.c`
- **Location:** `user/daemon.c:4, 76`; `kernel/shm.h:5, 8-15, 28-30` (also used by `user/init.c:5, 65-222`)
- **Root cause & impact:** `last_main()` directly reads RP2350 timer registers `0x400b0024`/`0x400b0028` via `R32(...)` in a loop. `daemon.c` and `user/init.c` map `mbx` to RP2350 SRAM `SHM_ADDR = 0x20080000u` and ring `0xd0000180u`. Reachability of `mbx` is gated by `pico("mailbox", ...)`, so if `/dev/pico` reports success it faults immediately.
- **Minimal fix:** Read uptime in `last_main()` via `NR_clock_gettime(CLOCK_MONOTONIC)` and guard/compile out RP2350 mailbox/doorbell MMIO on SC6531E.

### E4. `.bss` buffer overflow in `wol_main()` (`4095` B into `scratch[1920]`)
- **Location:** `user/net.c:310` (vs `user/pico.h:65`)
- **Root cause & impact:** `load("/etc/ethers", scratch, 4095)` reads up to 4094 bytes + NUL into `scratch[1920]`, overflowing `.bss` by up to **2,175 bytes** into adjacent globals whenever a hostname lookup falls back to `/etc/ethers`.
- **Minimal fix:** Change `4095` to `sizeof scratch` (`1920`).

### E5. Stack buffer overflow, OOB write & path traversal in `session` FIFO server (`serve()`)
- **Location:** `user/session.c:46-48`
- **Root cause & impact:**
  - `b[0] == 'a'` writes `d[l - 1] = 0` without checking `l >= 5` (underflows into `b[1]` if `l == 0`; reads stale bytes at `d + 4` if `l < 5`).
  - `spot(way, d + 4)` copies up to ~250 client-supplied bytes into `char way[48]` on the stack with no length check and no rejection of `/` or `..` (**~225-byte stack overflow** + arbitrary `unlink(way)`).
  - `b[0] == 'a' || b[0] == 'w'` executes `memcpy(..., d, 4)` without verifying `l >= 4`.
- **Minimal fix:** Require `l >= 4` for `'w'`, `6 <= l <= 20` for `'a'`, reject `'/'` in `d + 4`, and bound `spot()` to `48` bytes.

---

## HIGH (32)

### Host Rust Terminal (`tools/usb_term_rs/`)

#### U1. `egui::Event::Copy` and `Event::Cut` drop `Ctrl+C` and `Ctrl+X` *(User-reported `nano` bug)*
- **Location:** `tools/usb_term_rs/src/main.rs:275-312` (dropped at `_ => {}` line 309; dead mappings at lines 936, 957)
- **Root cause & impact:** `egui-winit` `0.29.1` (`src/lib.rs:760-765`) converts `Ctrl+C`/`Ctrl+Insert` into `egui::Event::Copy` and `Ctrl+X`/`Shift+Delete` into `egui::Event::Cut` and returns early before emitting `Event::Key`. `handle_keyboard()` only matches `Paste`, `Text`, and `Key`, silently dropping `SIGINT` (`0x03`, `Ctrl+C`) and `0x18` (`Ctrl+X` — `nano` exit). `Ctrl+O` (`0x0f`) is unaffected.
- **Minimal fix:** Handle `egui::Event::Copy => self.send_bytes(vec![0x03])` and `egui::Event::Cut => self.send_bytes(vec![0x18])` (resetting `view_offset = 0`), guarded with `ctx.input(|i| i.modifiers.ctrl && !i.modifiers.mac_cmd)` so `Shift+Delete`/`Ctrl+Insert`/`Cmd+C` don't emit unintended control bytes.

#### U2. USB bulk IN drain loop can starve TX (`Ctrl+C`), `q_out` completion, and `TX_STALL_TIMEOUT`
- **Location:** `tools/usb_term_rs/src/backend.rs:245-264`
- **Root cause & impact:** `while !stop.load(Ordering::Acquire) && q_in.pending() > 0` drains completed 64-byte packets and immediately re-submits `RequestBuffer::new(64)` inside the same unbounded loop. Under continuous device output, the worker can spin in the IN loop indefinitely — starving `q_out` completion draining, `rx_out` sending (`Ctrl+C`), and `TX_STALL_TIMEOUT`, while calling `notify()` + `request_repaint()` per 64-byte packet.
- **Minimal fix:** Cap IN draining per iteration (e.g., `for _ in 0..16`), coalesce bytes into one `Vec<u8>`, and call `notify()` once per batch before servicing `q_out` and `rx_out`.

### Bootloader, Build & `mkromfs`

#### B1. HW LZMA reset-pulse delay loop completely optimized out by `-Os` *(Disassembly verified)*
- **Location:** `boot/main.c:379-382`
- **Root cause & impact:** `for (guard = 0; guard < 1000u; guard++) ;` has no volatile access or barrier. In `build/sc6531e-linux.elf` (`0x04000df4`–`0x04000df8`), GCC emits back-to-back stores to `0x20501040` (assert) and `0x20502040` (release) with **zero delay**, risking unreliable HW LZMA reset/decompression.
- **Minimal fix:** Make `guard` `volatile` or place `__asm__ volatile("" ::: "memory")` inside the loop.

#### B2. No PSRAM/section bounds checks; `build.sh` limit allows `.bss` to overlap `LZMA_TMP_BUF`
- **Location:** `boot/main.c:50-53, 329-330, 376, 512-522, 610-619`; `boot/boot.ld:16-38`; `build.sh:19-20, 41`
- **Root cause & impact:** `build.sh:41` allows `sc6531e-linux.bin` up to `0x1f0000` (`0x041f0000`), but `objcopy -O binary` drops `.bss`, so a binary near the limit puts `__bss_start..__bss_end` at `>= 0x041f0000 == LZMA_TMP_BUF`, causing `kpd_lzma_decode()` to clobber bootloader globals. There are also no guards against `__payload_start > IMAGE_DST`, `IMAGE_DST + ilen > __bss_start`, `DTB_DST + dlen > ROMFS_DST`, or `ROMFS_DST + RSZ > FB_ADDR` (currently `40 KiB` margin).
- **Minimal fix:** Add `ASSERT()` checks in `boot/boot.ld` (`__payload_start <= 0x04008000`, `__bss_end <= 0x041f0000`) and enforce DTB/ROMFS/FB bounds in `build.sh`.

#### B3. `mkromfs.py` `continue` on unsupported file types corrupts directory `next` links
- **Location:** `tools/mkromfs.py:40-48, 98-99`
- **Root cause & impact:** `prev_hdr_off`'s `next` pointer is patched *before* checking the file type. Encountering a FIFO, socket, or real device node hits `else: continue` without emitting a header, crashing the next iteration or leaving `next` pointing past the directory. *(Latent: current `build/root` has no such entries.)*
- **Minimal fix:** Classify and skip unsupported entries *before* aligning `buf` or patching `prev_hdr_off`.

### Kernel SC6531E Drivers (`kernel/drivers/` & `src/drivers/misc/`)

#### K1. EP3 IN TX permanently wedges on `INT_CLR_EP3` clear-after-kick race
- **Location:** `kernel/drivers/sc6531e-usb.c:398-406, 471-478`
- **Root cause & impact:** `usb_handle_ep3()` calls `usb_ep3_kick_locked()` and *then* writes `INT_CLR_EP3 = 0x3fff` (including `BIT(9)`). If the new packet completes before the clear, `BIT(9)` is lost while `ep3_busy` stays `1`, permanently stalling EP3 TX (and stale-busy recovery requires `BIT(9)` to still be set).
- **Minimal fix:** Snapshot `INT_STS_EP3`, write `INT_CLR_EP3 = 0x3fff` *before* calling `usb_ep3_kick_locked()`.

#### K2. EP2 OUT packet drop on `INT_CLR_EP2` clear-after-rearm race
- **Location:** `kernel/drivers/sc6531e-usb.c:427-434`
- **Root cause & impact:** `usb_handle_ep2()` re-arms `EP2_CTRL |= BIT(28)` and *then* clears `INT_CLR_EP2 = 0x3fff`. A back-to-back OUT packet completing between those two writes loses its status bit (so even the 10 ms poll timer misses it).
- **Minimal fix:** Write `INT_CLR_EP2 = 0x3fff` *before* re-arming `EP2_CTRL |= BIT(28)`.

#### K3. Unsynchronized concurrent `lcdcon_flush_hw()` between `lcdcon_write()` and `lcd_flush_work_fn()`
- **Location:** `kernel/drivers/sc6531e-lcdcon.c:529-545, 574-591`
- **Root cause & impact:** `lcd_flush_work_fn()` releases `lcd_buf_lock` before calling `lcdcon_flush_hw()` under `lcd_hw_mutex`, while `lcdcon_write()` calls `lcdcon_flush_hw()` under `lcd_buf_lock` *without* `lcd_hw_mutex`. A hard-IRQ `printk`, oops, or `lcd_tty_active` flip to `0` can preempt inside `lcdcon_flush_hw()`, racing on `lcd_inflight`, `LCDC_IRQ_CLR`/`LCDC_CTRL`, and `SPI_CTL*`/`lcm_*`. Line 590 (`schedule_work`) is also dead code, so every non-TTY `printk` flushes the full frame with IRQs disabled.
- **Minimal fix:** Move `INIT_WORK(&lcd_flush_work, ...)` into `sc6531e_lcdcon_init()`, defer non-oops `lcdcon_write()` flushes to the workqueue once initialized, and protect hardware kicks consistently.

#### K4. `timer-sc6531e.c` registers `sched_clock`/clocksource before `request_irq()`, which unmaps `tim_base = NULL` on failure
- **Location:** `kernel/drivers/timer-sc6531e.c:137-145`
- **Root cause & impact:** If `request_irq()` fails, `iounmap(tim_base); tim_base = NULL;` runs while `sc6531e_read_syst` and `sc6531e_cs_read` remain registered — guaranteed kernel NULL-pointer dereference on the next `sched_clock()` call.
- **Minimal fix:** Call `request_irq()` *before* `sched_clock_register()` and `clocksource_mmio_init()`.

### Core Userspace (`user/`)

#### C1. Stack buffer overflow in `nano` Save As / Exit-save (`^O`, `^X` → `Y`)
- **Location:** `user/edit.c:200, 211` (vs `341, 345`)
- **Root cause & impact:** `edit_main()` accepts filenames up to 119 bytes (`name[128]`), but `nano_key()` copies `path` into `char b[80]` via `memcpy(b, path, strlen(path) + 1)` — overflowing the stack by up to 40 bytes on paths 80–119 bytes long.
- **Minimal fix:** Change `char b[80];` to `char b[128];` and pass `120` to `ask()`.

#### C2. Use-After-Free in `sh` `set` builtin across function/`source` calls
- **Location:** `user/sh.c:750-753` (interacts with `call()` at `638, 643` and `source` at `766`)
- **Root cause & impact:** `set` keeps one `static char *old` page and calls `munmap(old, PAGE)` when replacing positional params. If a caller ran `set a b` (`P1`), then a function/`source` runs `set x y` (`P2`, unmapping `P1`), returning restores `pos = op` pointing into unmapped `P1` → SIGSEGV on `$1`.
- **Minimal fix:** Track `old` per call frame (or refcount it) so outer frames' `pos` pages stay mapped.

#### C3. Signed-integer OOB read/write in `sh` `shift` builtin
- **Location:** `user/sh.c:739, 768`
- **Root cause & impact:** `u32` return from `num()` is assigned to signed `int r`. Values like `shift 0xffffffff` or `shift 2147483648` make `r` negative, bypassing `if (r >= npos)`, moving `pos` backwards OOB, inflating `npos`, and writing `pos[0] = z` OOB.
- **Minimal fix:** Store/validate as `u32` and verify `*end == '\0'`.

#### C4. Missing NUL termination on arena overflow in `sh` `put(0)`
- **Location:** `user/sh.c:61` (affects `126, 181, 194, 333, 660, 760, 771, 937, 965`)
- **Root cause & impact:** Once `ap == aend - 1`, `put(0)` sets `over = 1` without writing `'\0'` into `aend[-1]`. Callers then invoke `strlen`/`strchr`/`setvar` on the unterminated buffer.
- **Minimal fix:** Always write `*ap = 0` when `c == 0` and `ap < aend`.

#### C5. `fat_mount()` 32-bit integer overflows & missing BPB/cluster bounds checks
- **Location:** `user/sd.c:68-76, 129-138, 216, 359`
- **Root cause & impact:** `part_lba + rsv`, `nfats * fat_sec`, `fat_lba + nfats * fat_sec`, and `dsec / spc + 2` are unchecked `u32`. `fat_is_bpb()` omits checks for `nfats >= 1`, `rsv >= 1`, `total_sec != 0`, `root_clus < max_clus`. `dir_iter()`/`stream_file()` never check `clus < f->max_clus` before computing `(clus - 2) * spc`.
- **Minimal fix:** Compute in `u64`, validate all BPB fields, cap `max_clus <= 0x0ffffff0u`, and enforce `clus >= 2 && clus < f->max_clus` on every step.

#### C6. FAT32 `stream_file()` lacks cycle detection / bad-cluster check and hides truncation
- **Location:** `user/sd.c:350-381`
- **Root cause & impact:** A cyclic FAT chain causes `sd cat`/`sd cp` to loop until `d->size` bytes (up to 4 GiB) are emitted or RAM/tmpfs fills up. Does not reject `0x0ffffff7u` (bad cluster), and silently returns `0` if the chain ends while `left > 0`.
- **Minimal fix:** Reject `0x0ffffff7u` / `clus >= f->max_clus`, add O(1) cycle detection (Brent/Floyd) or cluster cap, and return an error if `left != 0`.

### Extended Userspace & Desktop (`user/`)

#### E6. Stack buffer overflow in `sed_main()` with repeated `-ne`
- **Location:** `user/text.c:303, 306`
- **Root cause & impact:** `-e` checks `ns < 4`, but `-ne` increments `script[ns++]` into `const char *script[4]` with no bounds check, overflowing the stack on 5+ `-ne` arguments.
- **Minimal fix:** Add `&& ns < 4` to `-ne`.

#### E7. Buffer overflow & OOB read on `[:class:]` in `trset()` and `set()`
- **Location:** `user/text.c:52-56, 560`
- **Root cause & impact:** `trset()`'s `[:space:]` loop does not check `n < 256` (overflows `a[256]`/`b[256]`). Both `trset()` (`s += 9`) and `set()` (`rs += 9`) advance 9 bytes without checking `:]` exists (reads past NUL on `[[:alpha`).
- **Minimal fix:** Check `n < 256` and validate `strlen(p) >= 9 && p[7] == ':' && p[8] == ']'`.

#### E8. NULL pointer dereference in `find` when `-maxdepth` lacks an argument
- **Location:** `user/files.c:317, 346`
- **Root cause & impact:** Trailing `-maxdepth` with no value skips validation and passes `NULL` to `num(e[1], NULL)` → SIGSEGV.
- **Minimal fix:** Validate `!fs_.expr[++i]` unconditionally for `-maxdepth`.

#### E9. OOB read in `sum_main() -c` on truncated checksum line
- **Location:** `user/text.c:741`
- **Root cause & impact:** `*name++ = 0; name++;` unconditionally skips a second byte past the space, reading past the NUL terminator if the line ends right after one space.
- **Minimal fix:** Check `if (*name != ' ' && *name != '*') continue; name++;`.

#### E10. OOB read in `sed` `y` command when replacement set is shorter than source set
- **Location:** `user/text.c:334`
- **Root cause & impact:** Indexes past `T + m->with` if `strlen(re) > strlen(with)`.
- **Minimal fix:** Require `strlen(re) == strlen(with)` in `sed_parse()`.

#### E11. Command injection & dead commands in Desktop `how()` (`Editor` / `CodeLyne`)
- **Location:** `user/desk/apps.c:138, 263, 282`
- **Root cause & impact:** Unquoted path `p` is interpolated into `"sh %s"` / `"cc %s ..."` / `"sc6531elyne %s"` and passed to `sh -c`. Metacharacters execute arbitrary commands. Also `cc` and `sc6531elyne` exit 127.
- **Minimal fix:** Quote/sanitize `p` (or pass argv directly) and disable/remove dead `cc`/`sc6531elyne` entries.

#### E12. Broken/dead applet commands registered in `tools.c` & `mcp.c`
- **Location:** `user/tools.c:229, 245, 277`; `user/usual.c:36-37, 47-60`; `user/mcp.c:267, 286`
- **Root cause & impact:** `awk`, `cc`, `sc6531elyne`, `view` all map to `other_main` (exit 127), breaking `gcc` and `bc`. `mcp.c` invokes non-existent `"picolyne"` and `"pwm"` applets.
- **Minimal fix:** Remove/guard dead wrappers and update `mcp.c`'s advertised tool list.

#### E13. Desktop `term.c`: `vfork()` failure leaves `t->fd` open & kills `-errno` (e.g. PID `12`)
- **Location:** `user/desk/term.c:104, 109, 149`
- **Root cause & impact:** On `vfork() < 0`, negative errno is saved in `t->pid` and `t->fd` stays open. `tclose()` later calls `kill(-t->pid, SIGHUP)` (killing PID `12`!).
- **Minimal fix:** On `pid < 0`, close `t->fd`, set `t->fd = -1`, and set `t->pid = 0`.

#### E14. Desktop `term.c`: SGR 24-bit color index overflows `u8` palette index
- **Location:** `user/desk/term.c:41, 86`
- **Root cause & impact:** RGB components up to `2999` aren't clamped to `0..255`, wrapping `t->fg`/`t->bg` into arbitrary theme palette slots.
- **Minimal fix:** Clamp each RGB component to `0..255` before shifting `>> 6`.

#### E15. Desktop `apps.c`: OOB read in Monitor `/proc/<pid>/stat` parser
- **Location:** `user/desk/apps.c:174-175`
- **Root cause & impact:** `q += 2` advances past `b[n] = 0` into uninitialized stack memory if `/proc/<pid>/stat` lacks `)` or ends with `)`.
- **Minimal fix:** Check `if (*q != ')' || q + 2 >= b + n) continue;`.

#### E16. `tar` extraction allows arbitrary hardlink/symlink targets (`b + 157`)
- **Location:** `user/pack.c:143-144`
- **Root cause & impact:** Only entry name `nm` is checked for `..`, not link target `b + 157`, allowing hardlinks/symlinks escaping the extraction directory.
- **Minimal fix:** Reject leading `/` and `..` components in `b + 157` for hardlinks (and optionally symlinks).

#### E17. `backup_main()` negative `read()` size passed to `memcpy()`
- **Location:** `user/pack.c:302-305`
- **Root cause & impact:** `u32 l = sys(NR_read, ...)` turns `-errno` into a huge unsigned length passed straight to `memcpy(t->b, x, l)`.
- **Minimal fix:** Store in `long r`, check `r < 0`, then assign `l = r`.

#### E18. `scp_main()` sink mode (`-t`): path traversal & silent short writes
- **Location:** `user/tools.c:48-55`
- **Root cause & impact:** Remote filename `q + 1` is not checked for `/` or `..`; `NR_write` ignores short writes (`0 < ret < k`), silently corrupting files.
- **Minimal fix:** Reject `/` / `.` / `..` in `q + 1` and loop `NR_write` until complete.

#### E19. `tls.c`: `CertificateVerify` reads past truncated message end
- **Location:** `user/tls.c:430-433`
- **Root cause & impact:** Reads `b[6] << 8 | b[7]` without checking `n >= 8`.
- **Minimal fix:** Add `if (n < 8) return -1;`.

#### E20. `tls.c`: `ServerHello` extension check ignores high byte of extension type and group
- **Location:** `user/tls.c:411`
- **Root cause & impact:** Ignores `p[0]` and `p[4]`, matching non-standard IDs like `0x012b`/`0x0133`/`0x011d`.
- **Minimal fix:** Check `!p[0] && p[1] == 43` and `!p[0] && p[1] == 51 && n == 36 && !p[4] && p[5] == 0x1d`.

#### E21. `net.c`: CRLF header injection in HTTP redirect `Location:` handler
- **Location:** `user/net.c:259-262`
- **Root cause & impact:** Stops at `\r` only, not `\n`, allowing header injection via redirects.
- **Minimal fix:** Stop at `e[r] == '\r' || e[r] == '\n'`.

#### E22. `sshc.c`: SSH receive window (`win`) underflow permanently stalls session
- **Location:** `user/sshc.c:189`
- **Root cause & impact:** `win -= n;` wraps `u32` near `0xffffffff` if peer sends more than `win`, preventing `SSH_MSG_CHANNEL_WINDOW_ADJUST` from ever firing again.
- **Minimal fix:** `win = n > win ? 0 : win - n;`.

---

## MEDIUM (59)

### Bootloader, Build & `mkromfs` (6)
- **MB1. `kernel/shm.h:5,8-15,28-30`:** Leftover RP2350 mailbox/doorbell/watchdog addresses (see also **E3**); `struct port` lacks memory barriers if ever used across cores.
- **MB2. `boot/main.c:504-509, 521`:** Missing 4-byte alignment checks on `coff` and `s_off` in flash `DRPS`/`BLOC` parsing before `kpd_rd32()` / HW LZMA DMA.
- **MB3. `boot/main.c:477-490`:** Flash keymap scan (`off < 0x001ffff0u`) allows `kpd_check_keymap(off + 12u)` to read up to 88 bytes past `0x00200000` (check `off + 108u <= 0x00200000u`).
- **MB4. `boot/main.c:397-400`:** HW LZMA timeout disables clock (`0x20502080`) without asserting reset (`0x20501040 = 0x2000u`), risking stuck DMA on re-enable.
- **MB5. `boot/main.c:76-84, 100-105, 569`:** `adi_read()` omits pre-command readiness wait and silently returns stale/busy bits on timeout, which callers RMW back into PMIC registers.
- **MB6. `build.sh:20` / `kernel/sc6531e-it2163.dts:55-58`:** Unchecked `sed` DTS patch exits 0 even if pattern stops matching, silently compiling `flash@04180000` inside Linux RAM. Verify with `grep -q` before `dtc`.

### Kernel SC6531E Drivers (9)
- **MK1. `sc6531e-usb.c:359-396, 292-299`:** `usb_handle_ep0()` ignores `bmRequestType` direction bit (`a & 0x7f`), sets `usb_host_ready = 1` even on `SET_CONFIGURATION(0)`, clears `INT_CLR_EP0` after `usb_send_ep0()`, and writes non-power-of-2 / `0` `maxpsize = len`.
- **MK2. `sc6531e-usb.c:333-348, 391, 414, 461-469`:** No USB disconnect/bus-reset handling — `usb_host_ready` stays `1` forever after unplug, filling `ep3_tx_buf` and stalling `ttySC0` writers.
- **MK3. `sc6531e-usb.c:152-161, 194, 211-216, 645-652`:** `sc_adi_read()` silently returns stale bits on timeout, propagating garbage into PMIC/LDO/WDG RMW writes.
- **MK4. `sc6531e-usb.c:635-686`:** `sc_power_off()` performs a 0.5 s watchdog reset instead of a true power-down (intentional `fpdoom` parity, worth documenting/probing `ANA_POWER_PD_HW`), and calls `spin_lock_irqsave(&adi_lock)` after `local_irq_disable()` (deadlock under `DEBUG_SPINLOCK`/SMP).
- **MK5. `sc6531e-lcdcon.c:279, 282, 383-388`:** Signed `int` overflow (UB) in CSI parser (`esc_cur = esc_cur * 10 + ...`) wraps `cur_y + (u32)p0` on 10+ digit params. Use saturating `u32`.
- **MK6. `sc6531e-lcdcon.c:391-397`:** CSI sequences with 3+ parameters overwrite `esc_p[1]` (e.g., `\x1b[1;2;3H` moves to col 3 instead of col 2).
- **MK7. `sc6531e-sd.c:125, 237, 255`:** `sd_bounce` has 1-byte alignment in `.bss` (`readelf -S`), cast to `u32 *` for PIO reads. Add `__aligned(4)` (currently lands at `0xc012ea84` by luck).
- **MK8. `sc6531e-sd.c:432-442, 486, 488, 541-543`:** CSD v2 `c_size == 0x3fffff` wraps `u32` `sectors` to `0`; reserved `csd_ver` (`2`/`3`) mis-parsed as v1; `sd_sectors == 0` disables all bounds checks; `lba << 9` wraps `u32` for >4 GiB SDSC.
- **MK9. `sc6531e-sd.c:239-256, 262, 288-295, 358-463` & `timer-sc6531e.c:102-105`:**
  - `sdio_cmd()` resets its 500 ms deadline inside the 128-word PIO loop (up to 64 s stall), ignores `SDIO_INT_DATA_TIMEOUT` without `SDIO_INT_ERR`, skips CMD/DAT soft reset on error, and `sc_sd_hw_init_locked()` leaks LDO power/clocks ON on init failure.
  - `timer-sc6531e.c`: `sc6531e_tim2_irq()` clears `TIM_INT_CLR` before stopping `TIM_CTRL` in oneshot mode (tiny re-latch window).

### Core Userspace (17)
- **MC1. `user/edit.c:34-39` *(User-reported `F10` bug)*:** `key1()` reads at most 3 bytes after `ESC` (`i < 3`), so 5-byte sequences like `F10` (`\x1b[21~`), `F5`–`F9`, `F11`–`F12`, and `\x1b[1;5C` stop early and leak the trailing `'~'` (or `'5C'`) straight into the buffer. Also mis-maps `2`/`4`/`8`/`9` → `End`, `1` → `Home`, and never emits `256 + '2'` (dead `vi_key` case at line 306). Fix: read until CSI final byte (`0x40..0x7e`, capped e.g. 16 bytes), parse full param number, and ignore unknown `F`-keys.
- **MC2. `user/sd.c:179-196, 230-238`:** LFN parser skips checksum (`e[13]`) and sequence countdown verification, and drops `seq > 10` chunks while keeping `lfn_ok = 1` (corrupting filenames >130 chars).
- **MC3. `user/sd.c:304-307`:** `resolve_path()` silently splits path components >= 132 bytes into child segments instead of returning `-ENAMETOOLONG` (`-36`).
- **MC4. `user/sh.c:431-445`:** `vfork()` child in `spawn()` mutates parent stdio globals on redirection errors (`apply()` → `fail()`) and overwrites parent's `c->argv[0]` with `"sh"` on `-ENOEXEC`.
- **MC5. `user/sh.c:1114-1119`:** `tab()` completion after `<`/`>`/`=` without spaces scans past NUL (`for (l = at; b[l] != ' '; l++) ;`).
- **MC6. `user/sh.c:1183`:** `edit()` prompt-width calculation reads past NUL if `USER` or cwd contains `\x1b` without `'m'`.
- **MC7. `user/sh.c:367, 382`:** `into()`/`apply()` unconditionally `close(fd)` even when `fd == to` (closes the redirected fd if fd 0/1/2 was previously closed).
- **MC8. `user/sh.c:841, 845`:** `pipeline()` leaks previous pipe read fd `in` (and `first`) on syntax/overflow/interrupt error.
- **MC9. `user/sh.c:294-296`:** `writeout()` signed overflow on `step == INT_MIN` and wide numeric ranges (`{-2000000000..2000000000}`).
- **MC10. `user/sh.c:74-77, 86, 100-101, 104, 265, 584`:** `$((..))` hangs on huge `**`, UB on shift count `>= 32` or `INT_MIN / -1`, and unbounded recursion in `expr()`/`formula()`/`skim()`/`list()`.
- **MC11. `user/sh.c:562, 373`:** `redir()` accepts multi-digit fd targets like `3>&12` and silently dups fd `1`.
- **MC12. `user/system.c:99`:** `top_main` kill prompt sends `SIGTERM` to PID `0` (entire process group!) on `"0"` or non-numeric input.
- **MC13. `user/system.c:277-278`:** `timeout 1. cmd` underflows `u32 ms` by `-4800` (~49.7 days); `vfork() < 0` falls through to `wait4(-1, ...)`.
- **MC14. `user/system.c:254`:** `dmesg_main()` 1-byte OOB read (`b[r]`) if syslog ends inside `<...>` without `>`.
- **MC15. `user/lib.c:253, 256-262`:** `readall()` truncates `s64 st.size` to `u32` and treats `read() < 0` (including `-EINTR`) as success (truncated data).
- **MC16. `user/lib.c:297-299`:** `edge()` reads past NUL on malformed `TZ` rules (e.g. `EST5EDT,M1`) and can spin on huge `w`.
- **MC17. `user/sh.c:11`, `user/edit.c:13-14`, `user/system.c:4,27`, `user/build_arm.sh:13-16`:** `char scratch[1920]` cast to `u16 *`/`struct dirent64 *` without `__attribute__((aligned(8)))` (ARMv5TEJ alignment hazard); `build_arm.sh` omits `-fno-strict-aliasing`.

### Extended Userspace & Desktop (16)
- **ME1. `user/desk/main.c:102, 163`:** `/proc/stat` parser reads `b + 4` without checking `n >= 4`; `settings()` reads uninitialized `b[2]` when `.desktop` is 2 bytes.
- **ME2. `user/desk/draw.c:40, 125-126`:** Trailing `%` in `fmt()` reads past NUL; `send()` drops data on `EINTR` (`-4`).
- **ME3. `user/desk/apps.c:52, 59, 69-70`:** `fdel()` leaves `t->sure` armed after delete (skips confirmation next time); `fask()`/`ftake()` index `t->at[t->sel]` before bounds check.
- **ME4. `user/desk/apps.c:224`:** Potential stack buffer overflow in `istep()` copying basename (up to 183 B) into `char me_[64]`.
- **ME5. `user/desk/term.c:75, 80`:** Reads stale `t->osc[1]` when `t->nosc == 0`; negative `int v` in `fdraw()` overflows `b[8]`.
- **ME6. `user/files.c:377` (`user/mcp.c:208`):** `df_main()` reports 100% full when block size `< 1024` (`s.bs / 1024 == 0`).
- **ME7. `user/files.c:78, 84, 407`:** `readlink -f` loops infinitely on symlink cycles; `ls_dir()` leaks `fd` on `mmap2` fail (line 78) and only breaks inner loop (line 84).
- **ME8. `user/pack.c:335, 340, 343-347`:** `unzip_main()` underflows `nm[-1]` on `"/"`-only entry, leaks `out` on CRC/inflate error, and stores EOF (`-1`) as `0xff` in filename loop.
- **ME9. `user/tools.c:183, 190-191, 197-198`:** `dd_main()` matches key prefixes instead of exact names and overflows `u32` on `skip*bs`/`seek*bs`.
- **ME10. `user/text.c:340, 460-461`:** `tee_main()` prints wrong filename on error if an earlier `open()` failed; `sed -i` renames partial output on error/`q`.
- **ME11. `user/less.c:20`:** Defensive: `t[i + 1] == '['` reads `t[n]` on trailing `ESC` (safe today due to `readall()` NUL).
- **ME12. `user/mcp.c:275`:** `write_file` allows embedded `\u0000` in path (silent truncation), unlike `read_file`/`run_command`.
- **ME13. `user/tls.c:239-243, 394`:** Unchecked `/dev/urandom` open/read; `when_()` skips digit/range/`'Z'` checks in DER time.
- **ME14. `user/mqtt.c:30-31`:** Unchecked `/dev/urandom` open/read; leaks `mfd`/TLS on length validation failure.
- **ME15. `user/net.c:187, 338`:** `nc -u` hex decoder overreads odd-length reply; `ping` reads `e + 1` past NUL if space missing.
- **ME16. `user/net.c:247, 249-251`:** `wget`/`curl` leaks `fd`/TLS on `say1()` failure and never unmaps `big` (`12 KiB`).

### Host Rust Terminal (`tools/usb_term_rs/`) (11)
- **MU1. `term.rs:148-157`, `main.rs:437, 654-656`:** Sync output (`?2026h`) permanently freezes display if no further bytes arrive (`SYNC_TIMEOUT` only checked in `feed()`).
- **MU2. `main.rs:279-290`:** Bracketed paste sends raw clipboard contents without neutralizing embedded `\x1b[201~` (command injection on untrusted paste).
- **MU3. `main.rs:206-226`, `backend.rs:122-127, 141-146, 331-336, 450`:** Rapid Disconnect → Connect races old worker still holding USB/serial device (`claim interface 0 failed` / `Access denied`).
- **MU4. `backend.rs:173-175, 194-196, 214-216, 352-354, 385-387, 466-468`, `main.rs:239-247, 489-513`:** Worker exit with `auto_reconnect == false` emits no exit event, leaving UI stuck on `"Disconnect"` repainting every 250 ms.
- **MU5. `backend.rs:296-313, 429-444`:** Queued TX bytes survive disconnect/reconnect and replay into the new session.
- **MU6. `term.rs:583-604, 632-653, 784-788`:** Non-empty `intermediates` ignored in `esc_dispatch`/`csi_dispatch` (`ESC # 8` restores cursor, `ESC ( c` resets terminal, `CSI > 4;2 m` applies SGR, `CSI = c` sends Primary DA).
- **MU7. `main.rs:291-297`:** `Event::Text` drops Windows/Linux AltGr characters (`ctrl && alt`) and suffers end-of-frame modifier race.
- **MU8. `main.rs:334-395`, `term.rs:92, 422`:** `mouse_sgr` flag ignored (always emits SGR); single `last_mouse_btn` causes spurious releases and stuck drag buttons outside window; smooth-scroll deltas fire full wheel steps without accumulation.
- **MU9. `backend.rs:249-256, 274-281, 330-355`:** USB `Fault`/`Stall` never calls `clear_halt()` or `dev.reset()` despite `"resetting interface"` status text.
- **MU10. `term.rs:362-388, 394-400`:** `enter_alt()`/`leave_alt()` overwrites main-screen `DECSC` cursor slot and merges `?47`/`?1047`/`?1049`.
- **MU11. `term.rs:191-220`:** Vertical `resize()` truncates bottom rows instead of scrolling top lines into scrollback.

---

## LOW (Grouped by Subsystem)

### Bootloader & Build
- `boot/start.S:21, 53`: CP15 TLB invalidate passes non-zero `Rd` (violates ARMv5 SBZ); add `mov r0, #0`.
- `boot/start.S:14-20, 44-52`: Cache invalidation runs before clearing `C`/`I` bits in CP15 `c1`.
- `boot/main.c:143-155`: `lcd_flush()` ignores `SPI_STS2` poll timeouts and kicks `SW_TX_REQ` anyway.
- `boot/main.c:182-186`: `w == 1` passes check and masks to `fb_w = 0` (`w < 2u` guard).
- `boot/main.c:99-105`: `set_backlight(pct)` lacks upper clamp (`pct > 100u` overflows 5-bit `0x1f` mask).
- `boot/update.h:5, 8`: Leftover RP2350 `STAGE = 0x7c000u`; 12-bit length cannot encode `4096` without special case.
- `tools/mkromfs.py:18, 20, 70-76, 95, 144`: Non-`'c'` device type silently becomes block dev (`ftype = 4`); missing `open()` `with` context; entry checksum missing 512 B cap; unused `align=32`; `encode('ascii')` fails on non-ASCII.
- `build.sh:24-31, 35`: Unvalidated `KPD_SAFE_SKIP` and unescaped `.incbin` paths.

### Kernel SC6531E Drivers
- `sc6531e-usb.c:584-592`: `pico_read()` ignores `*p` offset (`cat /dev/pico` loops infinitely).
- `sc6531e-usb.c:208, 228-241`: `bl_proc_write()` silently truncates `>15 B`; `bl_pct` updated outside `adi_lock`.
- `sc6531e-usb.c:335, 429-432, 456, 489`: `tty_insert_flip_string()` called under `usb_lock` (unchecked return); plain `int usb_in_service`.
- `sc6531e-usb.c:606, 700, 719, 725, 759-772, 783-792`: Unchecked `proc_create`/`misc_register`/`register_restart_handler`; hardcoded `.minor = 240`; `mdelay(320)` in sleepable init; missing `irq_dispose_mapping`/`tty_port_destroy` on errors.
- `sc6531e-lcdcon.c:693-699, 862-915`: Keystrokes while `/dev/ttyLCD0` closed buffer into `tty_port` and replay on open.
- `sc6531e-lcdcon.c:1012-1036, 1068-1094`: Error-path `ioremap` leaks; unchecked `lcm_*`/`spi_base`; missing `fb_w >= 5 && fb_h >= 7` guard; `lcd_cursor_timer` armed before `tty_register_driver()`.
- `sc6531e-lcdcon.c:290-308, 355, 399-405, 428, 891-911`: `CSI 0 J`/`K`/backspace leave old `lcd_fg`; `CSI 1 J` missing; `status & 8` skips key releases (can stick `rsoft_down` → spurious Ctrl+C); unknown CSI chars end parsing early.
- `sc6531e-sd.c:189-204, 235-256, 337-340, 516, 600-605`: Unchecked `sdio_sw_reset`/`sdio_intclk_on`; `size % 4` assumed; unlocked reads in `llseek`/`proc_show`.
- `timer-sc6531e.c:117-123, 126-134, 138-145` & `irq-sc6531e.c:88-99`: Unchecked `ioremap`/`clocksource_mmio_init`; missing `irq_dispose_mapping`; `intc_base[]` leak on error.

### Core Userspace
- `user/edit.c:158-161`: `save()` renames truncated file if `write()` returns `0` before `k == n`.
- `user/edit.c:311, 315, 323, 347, 350-352`: Unchecked `stat64()`, leaked `fd` on `ISDIR`/`mmap2` error, `vi` `'O'` underflows `cur` on OOM at `0`, `'~'` corrupts UTF-8 bytes, `d<cnt><cnt>j` bypasses `9999` clamp.
- `user/sd.c:165, 194, 410, 465-468`: `0x05 -> 0xe5` applied to all 8 bytes instead of byte 0; unescaped control chars in `sd ls`; unchecked `ioctl`; `/dev/sd` check bypassable via `/dev//sd0` (kernel still enforces `-EROFS`).
- `user/ctl.c:8, 12, 14`: `store()`/`pico()` ignore short writes; `max == 0`/`n == 0` underflow.
- `user/lib.c:65-66, 79-86`: `flush()` drops bytes on `-EINTR`; `pf("%")` reads past NUL.
- `user/init_it2163.c:14-16, 69-70, 80-88`: `vfork() < 0` leaves shell permanently dead; zero-delay respawn on signal kill; omits `O_NOCTTY`.
- `user/sh.c:231-249, 476, 538-539, 686-688, 726, 769, 830, 1075, 1245, 1276-1281`: Static `c`/`words` reentrancy in `pipeline()`; stale `/tmp/.here<pid>` `O_EXCL`; unchecked `getcwd()` in `cd`; `u8` wrap in `getopts`/`break`; `0x06` placeholder in `onestring()`; CSI loop range in `key()`; `resize_main()` uses `ofd` instead of fd `0`; non-tty line split at `894 B`.
- `user/system.c:16-18, 74, 86, 163, 183, 231, 329, 352-354, 441, 447-448`: `top -n 0` wraps `u32`; `u32` mem underflows; `getproc()` missing `')'` check; `hostname -I` short reply; `man -k` no arg; `watch -n 0.25` parses as `2500 ms`; `shutdown -r -h now` ignores `-h`; `tools.c:262` advertises removed `bootsel`; `neofetch` hardcodes `"0.1"` and divides `s.bs / 1024`.
- `user/build_arm.sh:40`: Applet `grep` regex skips handler names containing underscores.

### Extended Userspace & Desktop
- **Unclosed FDs (minor in short-lived applets):** `desk/plotwin.h:11`, `desk/apps.c:50`, `tools.c:15-16,20,34,53`, `less.c:42,44,77`, `img.c:108-116,151-164`, `pack.c:53,185,193,239-240,290,329,347`, `text.c:16,460,653`, `daemon.c:43,51,65`, `usual.c:43-44`, `sshc.c:207`.
- **Ignored CLI options:** `text.c:636` (`hexdump -n:`), `text.c:750` (`base64 -w:`).
- **Minor edge cases:** `text.c:575` (dead `memset`), `text.c:630` (`seq` `INT_MAX` overflow), `text.c:303,335` (`sed` 511 B output buf), `files.c:109` (`ls -R` skips `DT_UNKNOWN`), `files.c:149` (`cp` symlink >127 B), `desk/apps.c:25` (`fread_` skips `retitle`), `desk/plotwin.h:22-23,39` (silent `strlen >= 80`, hardcoded `/root/plot-%d.csv`), `sshc.c:84` (`known()` `strstr`), `tls.c:393,399` (lowercase hex, skips SNI if starts with digit), `session.c:37,71,95`, `sftp.c:104,124,131`, `pack.c:61,72,105`, `net.c:219,239`, `desk/main.c:167`, `desk/draw.c:126` (`INT_MIN` UB), `desk/write.h:105`.

### Host Rust Terminal (`tools/usb_term_rs/`)
- `term.rs:712-716`: `CSI 3 J` clears visible screen in addition to scrollback.
- `main.rs:437, 544-545`: `drain_backend()` replies to `CSI 18t`/`6n` before `resize()` updates dimensions.
- `term.rs:649,787,791,794,803`, `backend.rs:118`, `main.rs:141`: Unbounded `replies` and `mpsc` queues under query floods.
- `main.rs:660-680, 932-1010`: Missing `Ctrl+^`/`Ctrl+/`/`Alt+.`; `FLAG_ITALIC` unrendered; dead no-op `if` in `resolve_colors`.
- `main.rs:439-441, 1025`: Periodic port scan runs on UI thread; min window width `480` clips toolbar.
- `main.rs:1`: Missing `windows_subsystem = "windows"` on Windows release builds.
- `term.rs:237-274, 285-321`: O(rows² × cols) scroll shift; sync snapshot scrollback flicker.
- `term.rs:484-509`, `main.rs:42-45, 145-150`: SGR 256/RGB wraps `as u8` instead of clamping; `--baud 0` accepted; `--usb` silently overrides `--port`.

---

## Theoretical / Hardware-Dependent Notes & Verified Non-Bugs

- **`timer-sc6531e.c:43-52`:** `sc6531e_read_syst()` double-read loop has no iteration bound (defensive cap recommended).
- **`sc6531e-lcdcon.c:160-166`:** Timeout waiting for `LCDC_IRQ_RAW & 1` kicks the next frame anyway (possible tearing).
- **`sc6531e-sd.c:456`:** R1 status error bits not checked on `ACMD6`/`CMD7`/`CMD16`/`CMD55`; `cpu_relax()` polling without `cond_resched()` under `PREEMPT_NONE`.
- **`sc6531e-usb.c:175-197`:** `sc6531e_adi_read_reg`/`update_bits` don't bounds-check `off < 0x2000`.
- **`kernel/sc6531e_defconfig`:** `CONFIG_SECTION_MISMATCH_WARN_ONLY=y` masks `__init` mismatches; `# CONFIG_BUG is not set` is an intentional size trade-off.
- **`usb_term_rs`:** `run_serial_loop` `Ok(0)` spin if `serialport` returns `Ok(0)` on hangup; Windows CRLF paste normalization; `SYNC_TIMEOUT` (200 ms) is tight over 115200 baud UART.
- **Verified clean:** `user/start_arm.S` ARM32 syscall register mapping & `vfork()`, `user/pico.h` syscall numbers & struct layouts (`stat64`, `statfs64`, `termios`, `O_*`), `sc6531e-sd.c` read-only enforcement (`-EROFS`, `.write = NULL`, no `.mmap`), `boot/mini_font.h`, `build/root.romfs`, and `term.rs` grid bounds (no panics/underflows found).
