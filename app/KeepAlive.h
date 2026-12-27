#import <Foundation/Foundation.h>
// Keeps Linux running while the app is in the background, by using location
// updates of the lowest accuracy. The location itself is never read.
@interface KeepAlive : NSObject
@property (class, readonly) KeepAlive *shared;
- (void)requestPermission;
- (void)enterBackground;
- (void)becomeActive;
@end
