#!/bin/sh
# icudata.sh DESTDIR: relink Debian's libicudata (30 MB of tables, loaded by
# every Qt program) as one read-only segment. The runtime maps such a library
# only once for all processes; see nmem_map_common.
set -e
lib=/usr/lib/aarch64-linux-gnu
so=$(readlink -f $lib/libicudata.so.[0-9]*[0-9] | head -n 1)
soname=$(objdump -p "$so" | awk '$1 == "SONAME" {print $2}')
set -- "$1" $(objdump -T "$so" | awk '$NF ~ /^icudt[0-9]+_dat$/ {print $1, $NF}')
start=$((0x$2)) symbol=$3
set -- "$1" $(objdump -h "$so" | awk '$2 == ".rodata" {print $3, $4, $6}')
size=$((0x$2)) addr=$((0x$3)) off=$((0x$4))
tmp=$(mktemp -d)
tail -c +$((off + start - addr + 1)) "$so" | head -c $((size - (start - addr))) > "$tmp/data"
printf '.section .rodata\n.balign 16\n.globl %s\n.type %s, %%object\n%s:\n.incbin "%s"\n.size %s, . - %s\n.section .note.GNU-stack,"",%%progbits\n' \
    $symbol $symbol $symbol "$tmp/data" $symbol $symbol | as -o "$tmp/data.o" -
mkdir -p "$1$lib"
ld.lld -shared -soname "$soname" --hash-style=gnu --build-id -z rodynamic -z norelro -z max-page-size=65536 -o "$1$so" "$tmp/data.o"
chmod 644 "$1$so"
rm -r "$tmp"
readelf -lW "$1$so" | grep -E 'LOAD|DYNAMIC'
[ "$(readelf -lW "$1$so" | grep -c LOAD)" = 1 ]
