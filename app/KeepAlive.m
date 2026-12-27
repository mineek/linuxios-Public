#import <CoreLocation/CoreLocation.h>
#import <UIKit/UIKit.h>
#import "KeepAlive.h"

@interface KeepAlive () <CLLocationManagerDelegate>
@end
@implementation KeepAlive {
    CLLocationManager *_manager;
    UIBackgroundTaskIdentifier _task;
}
+ (KeepAlive *)shared {
    static KeepAlive *shared; static dispatch_once_t once;
    dispatch_once(&once, ^{ shared = [KeepAlive new]; });
    return shared;
}
- (instancetype)init {
    if ((self = [super init])) {
        _task = UIBackgroundTaskInvalid;
        _manager = [CLLocationManager new];
        _manager.delegate = self;
        _manager.desiredAccuracy = kCLLocationAccuracyThreeKilometers;
        _manager.distanceFilter = CLLocationDistanceMax;
        _manager.pausesLocationUpdatesAutomatically = NO;
        _manager.activityType = CLActivityTypeOther;
    }
    return self;
}
- (BOOL)allowed {
    CLAuthorizationStatus s = _manager.authorizationStatus;
    return s == kCLAuthorizationStatusAuthorizedAlways || s == kCLAuthorizationStatusAuthorizedWhenInUse;
}
- (void)requestPermission {
    if (_manager.authorizationStatus == kCLAuthorizationStatusNotDetermined) [_manager requestWhenInUseAuthorization];
}
// Has to start before the app leaves the foreground.
- (void)enterBackground {
    if (self.allowed) {
        _manager.allowsBackgroundLocationUpdates = YES;
        [_manager startUpdatingLocation];
    }
    if (_task == UIBackgroundTaskInvalid)
        _task = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"Linux" expirationHandler:^{ [self endTask]; }];
}
- (void)endTask {
    if (_task == UIBackgroundTaskInvalid) return;
    UIBackgroundTaskIdentifier t = _task;
    _task = UIBackgroundTaskInvalid;
    [UIApplication.sharedApplication endBackgroundTask:t];
}
- (void)becomeActive {
    [_manager stopUpdatingLocation];
    [self endTask];
}
- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray<CLLocation *> *)locations {}
- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error {}
@end
