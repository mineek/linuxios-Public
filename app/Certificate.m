#import <Security/Security.h>
#import "Certificate.h"
#include "native/late.h"
#include "native/sign.h"

static NSString *cache;
static NSMutableSet<NSString *> *declined;
static BOOL asking;

static NSDictionary *item(void) {
    return @{(id) kSecClass: (id) kSecClassGenericPassword, (id) kSecAttrService: @"signing certificate", (id) kSecAttrAccount: @"p12"};
}

// Returns what is wrong, or nil after switching translation on.
static NSString *use(NSData *p12, NSString *password) {
    CFArrayRef items = NULL;
    OSStatus err = SecPKCS12Import((__bridge CFDataRef) p12, (__bridge CFDictionaryRef) @{(id) kSecImportExportPassphrase: password}, &items);
    NSArray *found = CFBridgingRelease(items);
    if (err == errSecAuthFailed || err == errSecPkcs12VerifyFailure) return @"The password is wrong.";
    id identity = found.firstObject[(id) kSecImportItemIdentity];
    if (err || !identity) return [NSString stringWithFormat:@"The file could not be read (%d).", (int) err];
    // Signatures include the chain up to Apple's root.
    NSData *der = [NSData dataWithContentsOfFile:[NSBundle.mainBundle pathForResource:@"AppleWWDRCAG3" ofType:@"cer"]];
    id apple = der ? CFBridgingRelease(SecCertificateCreateWithData(NULL, (__bridge CFDataRef) der)) : nil;
    if (apple) SecItemAdd((__bridge CFDictionaryRef) @{(id) kSecClass: (id) kSecClassCertificate, (id) kSecValueRef: apple}, NULL);
    sign_use_identity((__bridge CFTypeRef) identity);
    char error[512] = "";
    late_init(cache.fileSystemRepresentation, sign_macho);
    if (late_test(error, sizeof error)) return nil;
    late_init(cache.fileSystemRepresentation, NULL);
    return [NSString stringWithFormat:@"iOS does not accept this certificate. It has to be the one the app was signed with.\n\n%s", error];
}

static NSString *keep(NSData *p12, NSString *password, NSURL *file) {
    NSString *problem = use(p12, password);
    if (!problem) {
        NSData *data = [NSPropertyListSerialization dataWithPropertyList:@{@"p12": p12, @"password": password} format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
        NSMutableDictionary *add = item().mutableCopy;
        SecItemDelete((__bridge CFDictionaryRef) add);
        add[(id) kSecValueData] = data;
        add[(id) kSecAttrAccessible] = (id) kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly;
        OSStatus err = SecItemAdd((__bridge CFDictionaryRef) add, NULL);
        if (err) problem = [NSString stringWithFormat:@"It works, but could not be saved (%d).", (int) err];
        // Linux programs can read the folder; a private key has no place there.
        else if ([file.path containsString:NSHomeDirectory()]) [NSFileManager.defaultManager removeItemAtURL:file error:NULL];
    }
    dprintf(666, "LATE: import: %s\n", problem ? problem.UTF8String : "ok");
    return problem;
}

static NSURL *newest(NSString *documents) {
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:documents error:NULL])
        if ([name.pathExtension.lowercaseString isEqual:@"p12"] && ![declined containsObject:name])
            return [NSURL fileURLWithPath:[documents stringByAppendingPathComponent:name]];
    return nil;
}

static void tell(UIViewController *controller, NSString *title, NSString *text) {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:text preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [controller presentViewController:alert animated:YES completion:nil];
}

@implementation Certificate

+ (void)load:(NSString *)caches {
    cache = [caches stringByAppendingPathComponent:@"translated"];
    // For developers, who can start the app with an environment: no need to type it.
    const char *password = getenv("LX_P12_PASSWORD");
    NSURL *file = password ? newest(NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject) : nil;
    if (file && !keep([NSData dataWithContentsOfURL:file], @(password), file)) return;
    NSMutableDictionary *query = item().mutableCopy;
    query[(id) kSecReturnData] = @YES;
    CFTypeRef data = NULL;
    if (SecItemCopyMatching((__bridge CFDictionaryRef) query, &data)) { dprintf(666, "LATE: no certificate\n"); return; }
    NSDictionary *saved = [NSPropertyListSerialization propertyListWithData:CFBridgingRelease(data) options:0 format:NULL error:NULL];
    NSString *problem = use(saved[@"p12"], saved[@"password"]);
    dprintf(666, "LATE: %s\n", problem ? problem.UTF8String : late_status());
}

+ (void)lookIn:(NSString *)documents from:(UIViewController *)controller {
    NSURL *file = newest(documents);
    if (file) [self import:file from:controller];
}

+ (void)import:(NSURL *)file from:(UIViewController *)controller {
    if (asking || controller.presentedViewController || !cache) return;
    BOOL scoped = [file startAccessingSecurityScopedResource];
    NSData *p12 = [NSData dataWithContentsOfURL:file];
    if (scoped) [file stopAccessingSecurityScopedResource];
    if (!p12) return;
    asking = YES;
    if (!declined) declined = [NSMutableSet new];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Run new programs at full speed?"
        message:[NSString stringWithFormat:@"With the certificate this app was signed with, programs you install yourself run natively, too. Enter the password of “%@”. It is kept in the keychain of this device.", file.lastPathComponent]
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addTextFieldWithConfigurationHandler:^(UITextField *field) { field.secureTextEntry = YES; field.placeholder = @"Password"; }];
    [alert addAction:[UIAlertAction actionWithTitle:@"Not Now" style:UIAlertActionStyleCancel handler:^(UIAlertAction *a) {
        asking = NO; [declined addObject:file.lastPathComponent]; [controller becomeFirstResponder];
    }]];
    __weak UIAlertController *weak = alert;
    UIAlertAction *ok = [UIAlertAction actionWithTitle:@"Use" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
        NSString *password = weak.textFields.firstObject.text ?: @"";
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            NSString *problem = keep(p12, password, file);
            dispatch_async(dispatch_get_main_queue(), ^{
                asking = NO;
                if (problem) { [declined addObject:file.lastPathComponent]; tell(controller, @"Certificate", problem); }
                else tell(controller, @"Done", @"Programs you install run at full speed from now on. The first start of each takes a little longer.");
            });
        });
    }];
    [alert addAction:ok]; alert.preferredAction = ok;
    [controller presentViewController:alert animated:YES completion:nil];
}
@end
