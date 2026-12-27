#import <UIKit/UIKit.h>
// Linux key codes for a hardware key and for a typed character (US layout,
// which is what shortcuts use); 0 if there is none.
int linux_key_for_hid(UIKeyboardHIDUsage usage);
int linux_key_for_character(unichar c, BOOL *shift);
