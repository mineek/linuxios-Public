#!/bin/sh
# unity.sh OUT: the program of a Unity game, position independent
set -e
t=$(mktemp -d); cd "$t"
echo 'int player(int c, char **v) __asm__("_Z10PlayerMainiPPc"); int player(int c, char **v) { return 0; }' > lib.c
echo 'int player(int c, char **v) __asm__("_Z10PlayerMainiPPc"); int main(int c, char **v) { return player(c, v); }' > main.c
x86_64-linux-gnu-gcc -shared -fPIC -Wl,-soname,UnityPlayer.so -o UnityPlayer.so lib.c
x86_64-linux-gnu-gcc -O2 -pie -fPIE -s -Wl,-rpath,'$ORIGIN' -Wl,--no-as-needed -o "$1" main.c ./UnityPlayer.so -lm -lpthread
