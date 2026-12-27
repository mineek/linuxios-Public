#import <Network/Network.h>
#import <resolv.h>
#import <sqlite3.h>
#import <Metal/Metal.h>
#include <fcntl.h>
#include <netdb.h>
#include <sys/resource.h>
#include <sys/stat.h>
#import "DesktopViewController.h"
#import "DisplayView.h"
#import "KeepAlive.h"
#import "Keys.h"
#import "Audio.h"
#import "Certificate.h"
#include "Archive.h"
#include "Boot.h"

static DesktopViewController *controller(void) { return DesktopViewController.shared; }

@interface DesktopViewController ()
- (void)keyboardWanted:(BOOL)wanted;
- (void)stage:(enum lx_stage)stage;
- (void)showProgress:(double)done;
@property (nonatomic, readonly) DisplayView *display;
@end

// ---- called by the runtime, on Linux threads -------------------------------

static void present(const void *pixels, const struct lx_present *frame) { @autoreleasepool { [controller().display present:pixels frame:frame]; } }
static void cursor(const void *pixels, const struct lx_cursor *info) { @autoreleasepool { [controller().display setCursor:pixels info:info]; } }
static void keyboard(bool wanted) { dispatch_async(dispatch_get_main_queue(), ^{ [controller() keyboardWanted:wanted]; }); }
static void stage(enum lx_stage s) { dispatch_async(dispatch_get_main_queue(), ^{ [controller() stage:s]; }); }
static void scale(unsigned scale120) { [NSUserDefaults.standardUserDefaults setInteger:scale120 forKey:@"scale120"]; }
static void halted(void) { dispatch_async(dispatch_get_main_queue(), ^{ exit(0); }); }   // powered off
static void progress(double done) { dispatch_async(dispatch_get_main_queue(), ^{ [controller() showProgress:done]; }); }
static const struct lx_host host = {.present = present, .cursor = cursor, .keyboard = keyboard, .stage = stage, .scale = scale, .audio = audio_write};

#if TARGET_OS_SIMULATOR
// For automated tests: simctl cannot touch the screen, so commands come from a
// FIFO ("tap X Y", "text ...", "key CODE", "enter",
// "rotate landscape|portrait"; coordinates in pixels).
static void read_commands(void) {
    const char *path = "/tmp/lx-input";
    for (FILE *f; (f = fopen(path, "r")); fclose(f)) {
        char line[1024]; double x, y; int code;
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\n")] = 0;
            if (sscanf(line, "tap %lf %lf", &x, &y) == 2)
                for (int i = 0; i < 2; i++) {
                    lx_post(&(struct lx_event) {.type = i ? LX_EV_TOUCH_UP : LX_EV_TOUCH_DOWN, .a = x * 64, .b = y * 64});
                    lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME});
                    usleep(60000);
                }
            else if (!strncmp(line, "text ", 5)) lx_post_text(line + 5);
            else if (!strncmp(line, "rotate ", 7)) {
                UIInterfaceOrientationMask mask = line[7] == 'l' ? UIInterfaceOrientationMaskLandscapeRight : UIInterfaceOrientationMaskPortrait;
                dispatch_async(dispatch_get_main_queue(), ^{
                    [controller().view.window.windowScene requestGeometryUpdateWithPreferences:[[UIWindowSceneGeometryPreferencesIOS alloc] initWithInterfaceOrientations:mask] errorHandler:nil];
                });
            }
            else if (!strcmp(line, "enter")) lx_post(&(struct lx_event) {.type = LX_EV_ENTER});
            else if (sscanf(line, "key %d", &code) == 1) { post_key(code, YES); post_key(code, NO); }
        }
    }
}
#endif

@implementation DesktopViewController {
    DisplayView *_display;
    UIStackView *_status;
    UILabel *_label;
    UIProgressView *_bar;
    UIActivityIndicatorView *_spinner;
    enum lx_stage _stage;
    BOOL _started, _booted, _hadFrame;
    CGSize _configured;
    NSMutableDictionary<NSNumber *, UIButton *> *_modifiers;   // latched by the key bar
    nw_path_monitor_t _network;
    CGFloat _keyboardTop;                  // in our coordinates; 0 when hidden
}

+ (DesktopViewController *)shared {
    static DesktopViewController *shared; static dispatch_once_t once;
    dispatch_once(&once, ^{ shared = [DesktopViewController new]; });
    return shared;
}
- (DisplayView *)display { return _display; }
- (BOOL)prefersStatusBarHidden { return YES; }
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskAll; }
- (BOOL)canBecomeFirstResponder { return YES; }
- (void)setVisible:(BOOL)visible { _visible = visible; _display.visible = visible; }

- (void)viewDidLoad {
    [super viewDidLoad];
    _visible = YES;
    self.view.backgroundColor = UIColor.blackColor;
    _display = [DisplayView new];
    _display.contentScaleFactor = UIScreen.mainScreen.nativeScale;
    _display.keyBar = [self makeKeyBar];
    [self.view addSubview:_display];

    _label = [UILabel new];
    _label.textColor = UIColor.lightGrayColor;
    _label.font = [UIFont preferredFontForTextStyle:UIFontTextStyleBody];
    _label.numberOfLines = 0;
    _label.textAlignment = NSTextAlignmentCenter;
    _bar = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];
    _bar.hidden = YES;
    _spinner = [[UIActivityIndicatorView alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
    _spinner.color = UIColor.whiteColor;
    [_spinner startAnimating];
    _status = [[UIStackView alloc] initWithArrangedSubviews:@[_spinner, _label, _bar]];
    _status.axis = UILayoutConstraintAxisVertical;
    _status.spacing = 20;
    _status.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:_status];
    [NSLayoutConstraint activateConstraints:@[
        [_status.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
        [_status.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
        [_status.widthAnchor constraintEqualToConstant:280],
    ]];

    __weak DesktopViewController *weak = self;
    _display.firstFrame = ^{ [weak gotFrame]; };
    _display.threeFingerTap = ^{ [weak keyboardWanted:!weak.display.isFirstResponder]; };
    _display.filterText = ^BOOL(NSString *text) { return [weak shortcut:text]; };
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(keyboardMoved:) name:UIKeyboardWillChangeFrameNotification object:nil];
}

// ---- layout ----------------------------------------------------------------

- (void)viewDidLayoutSubviews {
    [super viewDidLayoutSubviews];
    // Keep clear of the camera and the rounded corners; the home indicator may
    // lie on top of the desktop in landscape.
    CGRect r = self.view.bounds;
    UIEdgeInsets i = self.view.safeAreaInsets;
    BOOL landscape = r.size.width > r.size.height;
    r = UIEdgeInsetsInsetRect(r, UIEdgeInsetsMake(landscape ? 0 : i.top, i.left, landscape ? 0 : i.bottom, i.right));
    _display.transform = CGAffineTransformIdentity;
    _display.frame = r;
    [self raise];
    [self configure];
    if (!_started && r.size.width > 0) { _started = YES; [self start]; }
}
- (CGSize)pixels {
    CGFloat s = _display.contentScaleFactor;
    return CGSizeMake(round(_display.bounds.size.width * s), round(_display.bounds.size.height * s));
}
- (unsigned)scale120 {
    NSInteger saved = [NSUserDefaults.standardUserDefaults integerForKey:@"scale120"];
    if (saved) return (unsigned) saved;
    BOOL pad = UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad;
    return pad ? UIScreen.mainScreen.nativeScale * 105 : UIScreen.mainScreen.nativeScale * 80;   // iPad 1.75, iPhone 2
}
- (void)configure {
    CGSize p = self.pixels;
    if (CGSizeEqualToSize(p, _configured) || p.width < 1) return;
    _configured = p;
    lx_configure(p.width, p.height, self.scale120, (unsigned) UIScreen.mainScreen.maximumFramesPerSecond * 1000, true);
}
// Move the desktop up so that what was tapped stays visible above the keyboard.
- (void)raise {
    CGFloat up = 0;
    if (_keyboardTop > 0) {
        CGFloat top = _display.center.y - _display.bounds.size.height / 2, visible = _keyboardTop - top;
        CGFloat most = MAX(0, _display.bounds.size.height - visible);
        up = MIN(most, MAX(0, _display.lastTouchY + 60 - visible));
    }
    _display.transform = CGAffineTransformMakeTranslation(0, -up);
}
- (void)keyboardMoved:(NSNotification *)n {
    CGRect frame = [self.view convertRect:[n.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue] fromView:nil];
    _keyboardTop = _display.isFirstResponder && frame.origin.y < self.view.bounds.size.height - 1 ? frame.origin.y : 0;
    [UIView animateWithDuration:[n.userInfo[UIKeyboardAnimationDurationUserInfoKey] doubleValue] animations:^{ [self raise]; }];
}
- (void)keyboardWanted:(BOOL)wanted {
    if (wanted) [_display becomeFirstResponder];
    else { [_display resignFirstResponder]; [self releaseModifiers]; [self becomeFirstResponder]; }
}

// ---- status ----------------------------------------------------------------

- (void)show:(NSString *)text { _label.text = text; }
- (void)showProgress:(double)done { _bar.hidden = NO; _bar.progress = done; }
- (void)fail:(NSString *)text {
    _status.hidden = NO; _bar.hidden = YES; [_spinner stopAnimating];
    [self.view bringSubviewToFront:_status];
    _label.text = text;
}
- (void)warnSlow:(NSString *)reason {
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Debian will be slow"
        message:[@"iOS refused the precompiled programs, so they are interpreted. Check that the tool that installed the app also signed its Frameworks folder.\n\n" stringByAppendingString:reason]
        preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"Continue" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}
- (void)gotFrame { _hadFrame = YES; [self hideStatus]; }
- (void)hideStatus {
    if (!_hadFrame || _stage < LX_STAGE_SETUP || _stage == LX_STAGE_FAILED) return;
    _status.hidden = YES; [_spinner stopAnimating];
}
- (void)stage:(enum lx_stage)s {
    _stage = s;
    if (s == LX_STAGE_FAILED) [self fail:@"The desktop could not start.\nClose the app and open it again."];
    if (s == LX_STAGE_DESKTOP) [KeepAlive.shared requestPermission];
    [self hideStatus];
}

// ---- start -----------------------------------------------------------------

// The Vulkan driver, if this device can use it.
static NSString *gpu_driver(void) {
#if !TARGET_OS_SIMULATOR
    if (@available(iOS 26.0, *)) {
        NSString *path = [NSBundle.mainBundle.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_kosmickrisp.dylib"];
        if ([NSFileManager.defaultManager fileExistsAtPath:path] && [MTLCreateSystemDefaultDevice() supportsFamily:MTLGPUFamilyMetal4]) return path;
    }
#endif
    return nil;
}

- (NSString *)deviceFile {
    NSLocale *locale = NSLocale.currentLocale;
    NSString *language = [NSLocale componentsFromLocaleIdentifier:NSLocale.preferredLanguages.firstObject ?: @"en"][NSLocaleLanguageCode] ?: @"en";
    NSString *region = locale.countryCode ?: @"US";
    NSDictionary *layouts = @{@"BE": @"be", @"FR": @"fr", @"DE": @"de", @"AT": @"at", @"CH": @"ch", @"GB": @"gb", @"IE": @"ie", @"ES": @"es", @"IT": @"it",
        @"PT": @"pt", @"BR": @"br", @"SE": @"se", @"NO": @"no", @"DK": @"dk", @"FI": @"fi", @"PL": @"pl", @"CZ": @"cz", @"HU": @"hu", @"TR": @"tr", @"JP": @"jp", @"RU": @"ru", @"UA": @"ua", @"GR": @"gr"};
    CGSize p = self.pixels;
    return [NSString stringWithFormat:@"LANG=%@_%@\nTZ=%@\nKEYBOARD=%@\nWIDTH=%d\nHEIGHT=%d\nSCALE=%g\nGPU=%d\n", language, region,
        NSTimeZone.localTimeZone.name, layouts[region] ?: @"us", (int) p.width, (int) p.height, self.scale120 / 120., gpu_driver() != nil];
}

static NSString *name_servers(void) {
    NSMutableString *text = [NSMutableString string];
    struct __res_state state = {0};
    if (res_ninit(&state) == 0) {
        union res_sockaddr_union servers[NI_MAXSERV];
        int n = res_getservers(&state, servers, 3);
        for (int i = 0; i < n; i++) {
            char address[INET6_ADDRSTRLEN + 32];
            if (!getnameinfo((void *) &servers[i], servers[i].sin.sin_len, address, sizeof address, NULL, 0, NI_NUMERICHOST) && !strchr(address, '%'))
                [text appendFormat:@"nameserver %s\n", address];
        }
        res_ndestroy(&state);
    }
    return text.length ? text : @"nameserver 1.1.1.1\nnameserver 8.8.8.8\n";
}

// Reads the archive on first launch. The database remembers the inode of its
// own file to notice copies; everything else in it stays valid.
static NSString *install_root(NSString *root) {
    NSFileManager *files = NSFileManager.defaultManager;
    if ([files fileExistsAtPath:[root stringByAppendingPathComponent:@"meta.db"]]) return nil;
    NSString *archive = [NSBundle.mainBundle pathForResource:@"debian" ofType:@"lxar"];
    if (!archive) return @"The app was built without a system image.";
    NSString *fresh = [root stringByAppendingString:@".new"];
    [files removeItemAtPath:fresh error:nil];
    [files createDirectoryAtPath:root.stringByDeletingLastPathComponent withIntermediateDirectories:YES attributes:nil error:nil];
    char error[256];
    if (!archive_unpack(archive.fileSystemRepresentation, fresh.fileSystemRepresentation, progress, error, sizeof error)) {
        BOOL full = errno == ENOSPC;
        [files removeItemAtPath:fresh error:nil];
        return full ? @"There is not enough free space.\nDebian needs about 3 GB." : @(error);
    }
    NSString *path = [fresh stringByAppendingPathComponent:@"meta.db"];
    struct stat st;
    sqlite3 *db = NULL;
    BOOL ok = stat(path.fileSystemRepresentation, &st) == 0 && sqlite3_open(path.fileSystemRepresentation, &db) == SQLITE_OK &&
        sqlite3_exec(db, [NSString stringWithFormat:@"update meta set db_inode = %llu", (unsigned long long) st.st_ino].UTF8String, NULL, NULL, NULL) == SQLITE_OK;
    sqlite3_close(db);
    if (!ok) return @"The system image is damaged.";
    [[NSURL fileURLWithPath:fresh] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil];
    return rename(fresh.fileSystemRepresentation, root.fileSystemRepresentation) == 0 ? nil : @"The system folder could not be created.";
}

- (void)start {
    NSString *device = self.deviceFile;
    NSString *root = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject stringByAppendingPathComponent:@"debian"];
    NSString *documents = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    if (![NSFileManager.defaultManager fileExistsAtPath:[root stringByAppendingPathComponent:@"meta.db"]]) [self show:@"Preparing Debian"];
    UIApplication.sharedApplication.idleTimerDisabled = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        struct rlimit limit;
        if (!getrlimit(RLIMIT_NOFILE, &limit)) { limit.rlim_cur = MIN(limit.rlim_max, 10240); setrlimit(RLIMIT_NOFILE, &limit); }
        // The runtime logs to descriptor 666. The log is visible in Files.
        NSString *log = [documents stringByAppendingPathComponent:@"linuxios.log"];
        rename(log.fileSystemRepresentation, [log stringByAppendingString:@".old"].fileSystemRepresentation);
        int fd = open(log.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
        if (fd >= 0) { dup2(fd, 666); close(fd); }

        NSString *error = install_root(root);
        if (!error) {
            NSString *tmp = NSTemporaryDirectory();
            if ([tmp hasPrefix:@"/private/var/"]) tmp = [tmp substringFromIndex:@"/private".length];
#if TARGET_OS_SIMULATOR
            tmp = @"/tmp/lx-";                                   // the simulator's own path is too long for a socket
#endif
            NSString *data = [root stringByAppendingPathComponent:@"data"];
            NSString *driver = gpu_driver();
            NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
            setenv("MESA_SHADER_CACHE_DIR", caches.fileSystemRepresentation, 1);
            struct boot_config config = {
                .root = data.fileSystemRepresentation,
                .packs = NSBundle.mainBundle.privateFrameworksPath.fileSystemRepresentation,
                .index = [NSBundle.mainBundle pathForResource:@"native" ofType:@"idx"].fileSystemRepresentation,
                .gpu = driver.fileSystemRepresentation,
                .update = [NSBundle.mainBundle pathForResource:@"update" ofType:@"tar"].fileSystemRepresentation,
                .socket_prefix = [tmp stringByAppendingString:@"s"].fileSystemRepresentation,
                .device = device.UTF8String,
                .resolv_conf = name_servers().UTF8String,
                .documents = documents.fileSystemRepresentation,
                .host = &host,
                .halted = halted,
            };
            [Certificate load:caches];
            const char *failure = boot_linux(&config);
            if (failure) error = @(failure);
            dprintf(666, "NATIVE STATUS: %s\n", boot_native_status());
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            UIApplication.sharedApplication.idleTimerDisabled = NO;
            if (error) { [self fail:error]; return; }
            self->_booted = YES;
            [self show:nil]; self->_bar.hidden = YES;
            NSString *native = @(boot_native_status());
            if (![NSCharacterSet.decimalDigitCharacterSet characterIsMember:[native characterAtIndex:0]]) [self warnSlow:native];
            else [Certificate lookIn:documents from:self];
            [self becomeFirstResponder];
#if TARGET_OS_SIMULATOR
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ read_commands(); });
#endif
            [self watchNetwork:[root stringByAppendingPathComponent:@"data/etc/resolv.conf"]];
        });
    });
}

- (void)watchNetwork:(NSString *)resolvConf {
    _network = nw_path_monitor_create();
    nw_path_monitor_set_queue(_network, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    nw_path_monitor_set_update_handler(_network, ^(nw_path_t path) {
        if (nw_path_get_status(path) != nw_path_status_satisfied) return;
        // In place, since the file system's database refers to this very file.
        int fd = open(resolvConf.fileSystemRepresentation, O_WRONLY | O_TRUNC | O_CLOEXEC);
        if (fd < 0) return;
        NSData *text = [name_servers() dataUsingEncoding:NSUTF8StringEncoding];
        write(fd, text.bytes, text.length);
        close(fd);
    });
    nw_path_monitor_start(_network);
}

// ---- keys ------------------------------------------------------------------

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses event:event down:YES]; }
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses event:event down:NO]; }
- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event { [self presses:presses event:event down:NO]; }
- (void)presses:(NSSet<UIPress *> *)presses event:(UIPressesEvent *)event down:(BOOL)down {
    NSMutableSet *rest = [NSMutableSet set];
    for (UIPress *p in presses) {
        int code = p.key ? linux_key_for_hid(p.key.keyCode) : 0;
        if (code) post_key(code, down); else [rest addObject:p];
    }
    if (!rest.count) return;
    if (down) [super pressesBegan:rest withEvent:event]; else [super pressesEnded:rest withEvent:event];
}

// A row above the on-screen keyboard with the keys it lacks.
- (UIView *)makeKeyBar {
    UIInputView *bar = [[UIInputView alloc] initWithFrame:CGRectMake(0, 0, 320, 40) inputViewStyle:UIInputViewStyleKeyboard];
    bar.backgroundColor = UIColor.secondarySystemBackgroundColor;   // the style alone may draw nothing
    UIStackView *row = [UIStackView new];
    row.distribution = UIStackViewDistributionFillEqually;
    row.translatesAutoresizingMaskIntoConstraints = NO;
    _modifiers = [NSMutableDictionary dictionary];
    __weak DesktopViewController *weak = self;
    void (^add)(NSString *, NSString *, void (^)(UIButton *)) = ^(NSString *title, NSString *symbol, void (^action)(UIButton *)) {
        UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
        if (symbol) [b setImage:[UIImage systemImageNamed:symbol] forState:UIControlStateNormal]; else [b setTitle:title forState:UIControlStateNormal];
        b.accessibilityLabel = title;
        b.tintColor = UIColor.labelColor;
        b.layer.cornerRadius = 6;
        [b addAction:[UIAction actionWithHandler:^(UIAction *a) { action((UIButton *) a.sender); }] forControlEvents:UIControlEventTouchDown];
        [row addArrangedSubview:b];
    };
    void (^key)(NSString *, NSString *, int) = ^(NSString *title, NSString *symbol, int code) {
        add(title, symbol, ^(UIButton *b) { [weak tap:code]; });
    };
    void (^modifier)(NSString *, int) = ^(NSString *title, int code) {
        add(title, nil, ^(UIButton *b) { [weak toggle:code button:b]; });
    };
    key(@"Esc", nil, 1); key(@"Tab", nil, 15);
    modifier(@"Ctrl", 29); modifier(@"Alt", 56);
    key(@"Left", @"arrow.left", 105); key(@"Down", @"arrow.down", 108); key(@"Up", @"arrow.up", 103); key(@"Right", @"arrow.right", 106);
    add(@"Hide keyboard", @"keyboard.chevron.compact.down", ^(UIButton *b) { [weak keyboardWanted:NO]; });
    [bar addSubview:row];
    [NSLayoutConstraint activateConstraints:@[
        [row.leadingAnchor constraintEqualToAnchor:bar.safeAreaLayoutGuide.leadingAnchor constant:4],
        [row.trailingAnchor constraintEqualToAnchor:bar.safeAreaLayoutGuide.trailingAnchor constant:-4],
        [row.topAnchor constraintEqualToAnchor:bar.topAnchor], [row.bottomAnchor constraintEqualToAnchor:bar.bottomAnchor],
    ]];
    return bar;
}
- (void)toggle:(int)code button:(UIButton *)b {
    if (_modifiers[@(code)]) { _modifiers[@(code)] = nil; b.backgroundColor = nil; post_key(code, NO); }
    else { _modifiers[@(code)] = b; b.backgroundColor = [UIColor.systemBlueColor colorWithAlphaComponent:.5]; post_key(code, YES); }
}
- (void)releaseModifiers {
    for (NSNumber *code in _modifiers.allKeys) [self toggle:code.intValue button:_modifiers[code]];
}
- (void)tap:(int)code { post_key(code, YES); post_key(code, NO); [self releaseModifiers]; }
// With Ctrl or Alt latched, typed characters are key presses.
- (BOOL)shortcut:(NSString *)text {
    if (!_modifiers.count || text.length != 1) return NO;
    BOOL shift = NO;
    int code = linux_key_for_character([text characterAtIndex:0], &shift);
    if (code) {
        if (shift) post_key(42, YES);
        post_key(code, YES); post_key(code, NO);
        if (shift) post_key(42, NO);
    }
    [self releaseModifiers];
    return code != 0;
}
@end
