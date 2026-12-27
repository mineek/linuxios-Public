#import <UIKit/UIKit.h>
@interface DesktopViewController : UIViewController
@property (class, readonly) DesktopViewController *shared;
@property (nonatomic) BOOL visible;
@end
