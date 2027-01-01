#!/bin/sh
# Assembles self-contained /fpbin/sc6531e-linux.bin (tested on itel it2163, SC6531E).
# Output layout inside sc6531e-linux.bin:
#   - SC6531E boot stub (linked at 0x04000000, SRAM stack at 0x40008FF0)
#   - Embedded uncompressed Linux Image (direct jump @ 0x04008000) + DTB
#   - Embedded root.romfs (init, sh + 200+ commands, desktop)
set -e
cd "$(dirname "$0")"
mkdir -p build

KIMG=src/arch/arm/boot/Image
ROMFS=build/root.romfs
DTB=build/sc6531e-it2163.dtb

[ -f "$KIMG" ] || { echo "ERROR: missing $KIMG (build kernel first)"; exit 1; }
[ -f "$ROMFS" ] || { echo "ERROR: missing $ROMFS (run user/build_arm.sh first)"; exit 1; }

# Patch exact romfs size into DTS (rounded up to 4 KB boundary) and compile DTB
RSZ=$(python3 -c "import os; sz=os.path.getsize('$ROMFS'); print(hex((sz + 4095) & ~4095))")
sed "s/flash@04180000/flash@0436e000/; s/reg = <0x04180000 0x00100000>;/reg = <0x0436e000 $RSZ>;/" kernel/sc6531e-it2163.dts > build/sc6531e-it2163.dts
grep -q "flash@0436e000" build/sc6531e-it2163.dts || { echo "ERROR: DTS flash node patch failed"; exit 1; }
grep -q "reg = <0x0436e000 $RSZ>;" build/sc6531e-it2163.dts || { echo "ERROR: DTS reg size patch failed"; exit 1; }
dtc -q -I dts -O dtb -o "$DTB" build/sc6531e-it2163.dts

# Generate tiny payload wrapper asm (uncompressed Image, separate DTB, and romfs)
cat > build/payload.S <<EOF
	.section .payload.zimage,"a",%progbits
	.incbin "$KIMG"
	.section .payload.dtb,"a",%progbits
	.incbin "$DTB"
	.section .payload.romfs,"a",%progbits
	.incbin "$ROMFS"
EOF

# Compile & link self-contained sc6531e-linux.elf -> sc6531e-linux.bin
arm-none-eabi-gcc -mcpu=arm926ej-s -marm -mfloat-abi=soft -Os -ffreestanding -nostdlib \
	-fno-stack-protector -fno-delete-null-pointer-checks -DKPD_SAFE_SKIP=${KPD_SAFE_SKIP:-0} -Wall -Wextra \
	-T boot/boot.ld \
	boot/start.S boot/main.c build/payload.S \
	-lgcc -o build/sc6531e-linux.elf

arm-none-eabi-objcopy -O binary build/sc6531e-linux.elf build/sc6531e-linux.bin
python3 - "$KIMG" "$DTB" "$ROMFS" "$RSZ" <<'PYEOF'
import os, sys, subprocess
kimg, dtb, romfs, rsz_hex = sys.argv[1:5]
sz = os.path.getsize("build/sc6531e-linux.bin")
lim = (2 << 20) - 0x10000
print(f"fpmenu limit check: {sz} / {lim} bytes ({lim - sz} B free)")
if sz > lim:
    sys.exit("ERROR: sc6531e-linux.bin exceeds fpmenu limit")

syms = {}
out = subprocess.check_output(["arm-none-eabi-nm", "build/sc6531e-linux.elf"], text=True)
for line in out.splitlines():
    parts = line.split()
    if len(parts) == 3:
        syms[parts[2]] = int(parts[0], 16)

image_dst = 0x04008000
dtb_dst = 0x04366000
romfs_dst = 0x0436e000
fb_addr = 0x043f6000
lzma_buf = 0x041f0000

ilen = os.path.getsize(kimg)
dlen = os.path.getsize(dtb)
rsz = int(rsz_hex, 16)
pstart = syms["__payload_start"]
bss_start = syms["__bss_start"]
bss_end = syms["__bss_end"]

assert pstart <= image_dst, f"__payload_start {pstart:#x} > IMAGE_DST {image_dst:#x}"
assert bss_end <= lzma_buf, f"__bss_end {bss_end:#x} > LZMA_TMP_BUF {lzma_buf:#x}"
assert image_dst + ilen <= bss_start, f"Image end {image_dst + ilen:#x} > __bss_start {bss_start:#x}"
assert dtb_dst + dlen <= romfs_dst, f"DTB end {dtb_dst + dlen:#x} > ROMFS_DST {romfs_dst:#x}"
assert romfs_dst + rsz <= fb_addr, f"ROMFS end {romfs_dst + rsz:#x} > FB_ADDR {fb_addr:#x}"
print(f"PSRAM bounds OK: Image+={bss_start - (image_dst + ilen)}B, DTB+={romfs_dst - (dtb_dst + dlen)}B, ROMFS+={fb_addr - (romfs_dst + rsz)}B")
PYEOF
ls -lh "$KIMG" "$DTB" "$ROMFS" build/sc6531e-linux.bin
sha256sum build/sc6531e-linux.bin
