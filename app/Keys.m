#import "Keys.h"
int linux_key_for_hid(UIKeyboardHIDUsage u) {
    static const uint8_t map[0xe8] = {
        [0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44, // a-z
        [0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,                                       // 1-0
        [0x28] = 28, 1, 14, 15, 57, 12, 13, 26, 27, 43, 43, 39, 40, 41, 51, 52, 53, 58, // enter ... caps lock
        [0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,                       // F1-F12
        [0x46] = 99, 70, 119, 110, 102, 104, 111, 107, 109, 106, 105, 108, 103,        // print ... up
        [0x53] = 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71, 72, 73, 82, 83, 86, 127, // keypad, 102nd, menu
        [0x7f] = 113, 115, 114,                                                        // mute, volume
        [0xe0] = 29, 42, 56, 125, 97, 54, 100, 126,                                    // modifiers
    };
    return u >= 0 && u < 0xe8 ? map[u] : 0;
}
int linux_key_for_character(unichar c, BOOL *shift) {
    static const char plain[] = "\0\0331234567890-=\b\tqwertyuiop[]\n\0asdfghjkl;'`\0\\zxcvbnm,./\0*\0 ";
    static const char shifted[] = "\0\0!@#$%^&*()_+\0\0QWERTYUIOP{}\0\0ASDFGHJKL:\"~\0|ZXCVBNM<>?\0\0\0\0";
    if (!c || c > 126) return 0;
    for (int i = 1; i < (int) sizeof plain - 1; i++) if (plain[i] == (char) c) { *shift = NO; return i; }
    for (int i = 1; i < (int) sizeof shifted - 1; i++) if (shifted[i] == (char) c) { *shift = YES; return i; }
    return 0;
}
