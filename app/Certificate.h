#import <UIKit/UIKit.h>
// The certificate the app was signed with. With it, programs that did not come
// with the app are signed on the device (runtime/native/late.h) and run as
// fast as the others. It is optional, stays in this device's keychain, and gets
// here as a .p12 file: opened with the app, or put in the app's folder in Files.
@interface Certificate : NSObject
+ (void)load:(NSString *)caches;           // before Linux starts
// Is there a new one in the folder? Asks for its password.
+ (void)lookIn:(NSString *)documents from:(UIViewController *)controller;
+ (void)import:(NSURL *)file from:(UIViewController *)controller;
@end
