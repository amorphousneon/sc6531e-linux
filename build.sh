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
python3 -c "import os,sys; sz=os.path.getsize('build/sc6531e-linux.bin'); lim=(2<<20)-0x10000; print(f'fpmenu limit check: {sz} / {lim} bytes ({lim-sz} B free)'); sys.exit(sz>lim)"
ls -lh "$KIMG" "$DTB" "$ROMFS" build/sc6531e-linux.bin
sha256sum build/sc6531e-linux.bin
