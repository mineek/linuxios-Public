#import <UIKit/UIKit.h>
#include "fs/lxdisplay.h"
// The screen of the Linux desktop, and its touch, mouse and text input.
@interface DisplayView : UIView <UIKeyInput>
@property (nonatomic) BOOL visible;        // Metal may not draw in the background
@property (nonatomic, copy) void (^firstFrame)(void);
@property (nonatomic, copy) void (^threeFingerTap)(void);
@property (nonatomic, readonly) CGFloat lastTouchY;
@property (nonatomic) UIView *keyBar;
@property (nonatomic, copy) BOOL (^filterText)(NSString *text);   // YES if handled
// Called on Linux threads.
- (void)present:(const void *)pixels frame:(const struct lx_present *)frame;
- (void)setCursor:(const void *)pixels info:(const struct lx_cursor *)info;
@end
void post_key(int code, BOOL down);
