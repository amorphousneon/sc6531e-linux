#!/bin/sh
# Builds sc6531e-linux userspace (init, sh + coreutils, desktop) as static ARM926EJ-S ELFs
# and packages root.romfs using tools/mkromfs.py.
set -e
cd "$(dirname "$0")"
O=../build
R=$O/root
S=$R/usr/share
rm -rf "$R"
mkdir -p "$R/bin" "$R/dev" "$R/proc" "$R/tmp" "$R/etc" "$R/root" "$R/data" "$R/mnt" "$R/home" "$S"

VERSION=0.1-sc6531e
CF="-mcpu=arm926ej-s -marm -mfloat-abi=soft -Os -ffreestanding -fno-builtin -nostdlib \
    -fno-strict-aliasing \
    -Wall -Wno-misleading-indentation -Wno-dangling-pointer -Wno-dangling-else \
    -Wno-unused-function -fomit-frame-pointer -DVERSION=\"$VERSION\" \
    -ffunction-sections -fdata-sections -fno-tree-loop-distribute-patterns"

link() {
    n=$1; shift
    arm-none-eabi-gcc $CF -I. -static \
        -Wl,--gc-sections,-z,max-page-size=4096,--no-warn-rwx-segments \
        -T user_elf.ld -o "$R/bin/$n" start_arm.S lib.c ctl.c "$@" -lgcc
    arm-none-eabi-strip --strip-all "$R/bin/$n"
    chmod 755 "$R/bin/$n"
    ls -l "$R/bin/$n"
}

echo "=== Building /bin/init ==="
link init init_it2163.c

echo "=== Building /bin/sh (200+ built-in commands) ==="
link sh tools.c sh.c files.c text.c system.c less.c img.c net.c tls.c edit.c pack.c \
    sftp.c daemon.c session.c usual.c mcp.c sd.c morse.c \
    ../boot/crypto/monocypher.c ../boot/crypto/monocypher-ed25519.c

echo "=== Building /bin/desktop ==="
link desktop desk/*.c

# Hardlink all applet names from tools.c -> /bin/sh
for a in $(grep -o 'A("[^"]*", [a-z0-9_]*_main' tools.c | grep -v other_main | sed 's/A("\([^"]*\)".*/\1/'); do
    [ "$a" = sh ] || ln -f "$R/bin/sh" "$R/bin/$a"
done

# Minimal /etc & device nodes (@name,c,major,minor convention)
[ -d etc ] && cp -r etc/* "$R/etc/" || true
cat > "$R/etc/os-release" <<EOF
NAME="sc6531e-linux"
VERSION="$VERSION"
PRETTY_NAME="sc6531e-linux $VERSION (SC6531E ARM926EJ-S)"
HOME_URL="local"
EOF
cat > "$R/etc/hostname" <<EOF
sc6531e
EOF
cat > "$R/etc/inittab" <<EOF
::respawn:/bin/sh
EOF

for n in console,c,5,1 tty,c,5,0 ttySC0,c,229,0 hvc0,c,229,0 ttyLCD0,c,230,0 sd0,c,231,0 \
         null,c,1,3 zero,c,1,5 urandom,c,1,9 random,c,1,8 kmsg,c,1,11 \
         pico,c,10,240 \
         ptyp0,c,2,0 ptyp1,c,2,1 ptyp2,c,2,2 ptyp3,c,2,3 \
         ttyp0,c,3,0 ttyp1,c,3,1 ttyp2,c,3,2 ttyp3,c,3,3; do
    : > "$R/dev/@$n"
done

ln -sf bin "$R/sbin"
ln -sf ../bin "$R/usr/bin"
ln -sf ../bin "$R/usr/sbin"
mkdir -p "$R/var/spool"
ln -sf /tmp "$R/run"
for d in log run tmp; do ln -sf /tmp "$R/var/$d"; done

# Keep root.romfs small and fast (strip big optional share files for 4MB PSRAM)
python3 ../tools/mkromfs.py "$R" "$O/root.romfs" sc6531e-linux
