#import <UIKit/UIKit.h>
#import "DesktopViewController.h"
#import "KeepAlive.h"
#import "Certificate.h"
#include "gpu/gpu.h"

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation AppDelegate
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    return [UISceneConfiguration configurationWithName:@"Desktop" sessionRole:session.role];
}
@end

@interface SceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation SceneDelegate
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *) scene];
    self.window.rootViewController = DesktopViewController.shared;
    [self.window makeKeyAndVisible];
}
- (void)sceneWillResignActive:(UIScene *)scene { [KeepAlive.shared enterBackground]; }
- (void)sceneDidBecomeActive:(UIScene *)scene {
    [KeepAlive.shared becomeActive];
    [Certificate lookIn:NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject from:DesktopViewController.shared];
}
- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)urls { [Certificate import:urls.anyObject.URL from:DesktopViewController.shared]; }
- (void)sceneDidEnterBackground:(UIScene *)scene { DesktopViewController.shared.visible = NO; gpu_pause(true); }
- (void)sceneWillEnterForeground:(UIScene *)scene { gpu_pause(false); DesktopViewController.shared.visible = YES; }
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class)); }
}
