#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <simd/simd.h>
#include <stdatomic.h>
#include <pthread.h>
#import "DisplayView.h"
#include "gpu/layers.h"

// Puts a swapchain's image over the desktop, wherever that shows the pattern
// of gpu/layers.h. If the desktop scaled the pattern, two squares blend where
// they meet, so there anything between their colors will do.
static NSString *const shaders = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"struct layer { float2 origin, scale, size, screen; uint id; };\n"
"struct corner { float4 at [[position]]; };\n"
"vertex corner layer_vertex(uint i [[vertex_id]], constant layer &l [[buffer(0)]]) {\n"
"    float2 p = l.origin + float2(i & 1, i >> 1) * l.size * l.scale;\n"
"    return {float4(p.x / l.screen.x * 2 - 1, 1 - p.y / l.screen.y * 2, 0, 1)};\n"
"}\n"
"static uint3 tile(uint id, float2 p) {\n"
"    uint2 t = uint2(max(p, 0.0)) / 64;\n"
"    return uint3(t.x & 31, t.y & 31, (t.y >> 5 & 1) << 5 | (t.x >> 5 & 1) << 4 | id);\n"
"}\n"
"fragment float4 layer_fragment(corner in [[stage_in]], constant layer &l [[buffer(0)]],\n"
"        texture2d<float> desktop [[texture(0)]], texture2d<float> image [[texture(1)]]) {\n"
"    constexpr sampler smooth(filter::linear, address::clamp_to_edge);\n"
"    float2 p = (in.at.xy - l.origin) / l.scale;\n"
"    uint3 seen = uint3(round(desktop.read(uint2(in.at.xy)).rgb * 255));\n"
"    if (all(l.scale == 1)) { if (any(seen != tile(l.id, p))) discard_fragment(); }\n"
"    else {\n"
"        float2 m = 1.5 / l.scale;\n"
"        uint3 a = tile(l.id, p - m), b = tile(l.id, p + m);\n"
"        if (any(seen + 1 < min(a, b)) || any(seen > max(a, b) + 1)) discard_fragment();\n"
"    }\n"
"    return float4(image.sample(smooth, p / l.size).rgb, 1);\n"
"}\n";
struct layer_uniforms { vector_float2 origin, scale, size, screen; uint32_t id; };

void post_key(int code, BOOL down) { if (code) lx_post(&(struct lx_event) {.type = LX_EV_KEY, .a = code, .b = down}); }

@interface LinkTarget : NSObject
@property (nonatomic, weak) DisplayView *view;
- (void)tick:(CADisplayLink *)link;
@end

// Changed pixels of the desktop, at the same place in a buffer.
@interface Upload : NSObject {
@public
    id<MTLBuffer> buffer;
    struct lx_present frame;
}
@end
@implementation Upload
@end

@implementation DisplayView {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    id<MTLRenderPipelineState> _pipeline;  // for swapchains
    dispatch_queue_t _painter;             // does all drawing
    atomic_bool _painting, _changed;       // a frame is on its way there; there is something new for the next one
    dispatch_semaphore_t _frames;          // how many more the GPU may have
    pthread_mutex_t _lock;                 // never held while waiting for the GPU or the screen
    id<MTLTexture> _texture;               // the desktop, under _lock
    NSMutableArray<Upload *> *_uploads;    // under _lock: changes that the next frame puts into _texture
    NSMutableArray<id<MTLBuffer>> *_buffers;   // under _lock: free ones for uploads
    CGSize _layerSize;                     // under _lock
    BOOL _drawable;                        // under _lock: visible
    atomic_bool _wantsFrame;
    BOOL _hadFrame;
    CADisplayLink *_link;

    UITouch *_touches[10];
    NSTimeInterval _firstTouchTime;
    CGPoint _firstTouch;
    enum { ONE_FINGER, TWO_FINGERS, IGNORED } _gesture;
    BOOL _moved;
    CGPoint _center;
    NSInteger _mostTouches;

    UIImageView *_cursor;
    CGPoint _pointer, _hot;
    UIEventButtonMask _buttons;
}

+ (Class)layerClass { return CAMetalLayer.class; }

- (instancetype)initWithFrame:(CGRect)frame {
    if ((self = [super initWithFrame:frame])) {
        pthread_mutex_init(&_lock, NULL);
        _device = MTLCreateSystemDefaultDevice();
        _queue = [_device newCommandQueue];
        _frames = dispatch_semaphore_create(2);
        _uploads = [NSMutableArray new];
        _buffers = [NSMutableArray new];
        _painter = dispatch_queue_create("painter", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        dispatch_async(_painter, ^{ [self makePipeline]; });
        CAMetalLayer *layer = (CAMetalLayer *) self.layer;
        layer.device = _device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = NO;
        layer.opaque = YES;
        layer.allowsNextDrawableTimeout = YES;
        self.backgroundColor = UIColor.blackColor;
        self.multipleTouchEnabled = YES;
        _visible = _drawable = YES;
        LinkTarget *target = [LinkTarget new];
        target.view = self;
        _link = [CADisplayLink displayLinkWithTarget:target selector:@selector(tick:)];
        float hz = UIScreen.mainScreen.maximumFramesPerSecond;
        _link.preferredFrameRateRange = CAFrameRateRangeMake(MIN(60, hz), hz, hz);
        [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];

        _cursor = [UIImageView new];
        _cursor.hidden = YES;
        [self addSubview:_cursor];
        [self addGestureRecognizer:[[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(hover:)]];
        UIPanGestureRecognizer *scroll = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(scroll:)];
        scroll.allowedScrollTypesMask = UIScrollTypeMaskAll;
        scroll.allowedTouchTypes = @[];
        [self addGestureRecognizer:scroll];
    }
    return self;
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGFloat s = self.contentScaleFactor;
    CGSize size = CGSizeMake(round(self.bounds.size.width * s), round(self.bounds.size.height * s));
    pthread_mutex_lock(&_lock);
    if (!CGSizeEqualToSize(size, _layerSize)) {
        _layerSize = size;
        ((CAMetalLayer *) self.layer).drawableSize = size;
    }
    pthread_mutex_unlock(&_lock);
    [self paint];
}

- (void)setVisible:(BOOL)visible {
    _visible = visible;
    _link.paused = !visible;
    pthread_mutex_lock(&_lock);
    _drawable = visible;
    pthread_mutex_unlock(&_lock);
    [self paint];
}

// ---- frames ----------------------------------------------------------------

- (void)makePipeline {
    NSError *error;
    id<MTLLibrary> library = [_device newLibraryWithSource:shaders options:nil error:&error];
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"layer_vertex"];
    d.fragmentFunction = [library newFunctionWithName:@"layer_fragment"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> p = library ? [_device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    if (!p) NSLog(@"no pipeline for swapchains: %@", error);
    pthread_mutex_lock(&_lock);
    _pipeline = p;
    pthread_mutex_unlock(&_lock);
}

- (void)drawLayers:(const struct lx_layer_frame *)frames count:(unsigned)count into:(id<MTLTexture>)target with:(id<MTLCommandBuffer>)commands {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:_pipeline];
    [e setFragmentTexture:_texture atIndex:0];
    for (unsigned i = 0; i < count; i++) {
        const struct lx_layer_frame *f = &frames[i];
        id<MTLTexture> image = (__bridge id<MTLTexture>) f->texture;
        // The bytes are what the display wants, whatever they are called.
        if (image.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) image = [image newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        else if (image.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB) image = [image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
        struct layer_uniforms u = {{f->x, f->y}, {f->scale_x, f->scale_y}, {f->width, f->height}, {target.width, target.height}, f->id};
        [e setVertexBytes:&u length:sizeof u atIndex:0];
        [e setFragmentBytes:&u length:sizeof u atIndex:0];
        [e setFragmentTexture:image atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    }
    [e endEncoding];
}

// Is the frame for a screen of this size, and not from before a rotation? KWin
// has a whole number of logical pixels: at scale 2 its frame for 1179 pixels,
// as on an iPhone 14 Pro, has 1180.
- (BOOL)fits:(CGSize)size {
    return fabs(size.width - _texture.width) < 8 && fabs(size.height - _texture.height) < 8;
}

- (void)paint {
    if (!atomic_exchange(&_painting, true)) dispatch_async(_painter, ^{ @autoreleasepool { [self draw]; } });
}

// On the painter's queue.
- (void)draw {
    dispatch_semaphore_t frames = _frames;
    dispatch_semaphore_wait(frames, DISPATCH_TIME_FOREVER);
    pthread_mutex_lock(&_lock);
    bool ready = _drawable && _texture && [self fits:_layerSize];
    pthread_mutex_unlock(&_lock);
    id<CAMetalDrawable> drawable;
    if (ready) drawable = [(CAMetalLayer *) self.layer nextDrawable];

    // What arrived during the wait still gets into this frame.
    pthread_mutex_lock(&_lock);
    atomic_store(&_painting, false);
    if (!drawable || !_drawable || ![self fits:CGSizeMake(drawable.texture.width, drawable.texture.height)]) {
        pthread_mutex_unlock(&_lock);
        dispatch_semaphore_signal(frames);
        if (ready) atomic_store(&_changed, true);   // try again
        return;
    }
    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    const NSUInteger w = MIN(_texture.width, drawable.texture.width), h = MIN(_texture.height, drawable.texture.height);
    if (w < drawable.texture.width || h < drawable.texture.height) {
        MTLRenderPassDescriptor *black = [MTLRenderPassDescriptor new];
        black.colorAttachments[0].texture = drawable.texture;
        black.colorAttachments[0].loadAction = MTLLoadActionClear;
        black.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[commands renderCommandEncoderWithDescriptor:black] endEncoding];
    }
    NSArray<Upload *> *uploads = _uploads;
    _uploads = [NSMutableArray new];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    for (Upload *u in uploads)
        for (unsigned i = 0; i < u->frame.nrects; i++) {
            const struct lx_rect r = u->frame.rects[i];
            if (r.w && r.h) [blit copyFromBuffer:u->buffer sourceOffset:(size_t) r.y * u->frame.stride + r.x * 4 sourceBytesPerRow:u->frame.stride
                sourceBytesPerImage:0 sourceSize:MTLSizeMake(r.w, r.h, 1) toTexture:_texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(r.x, r.y, 0)];
        }
    [blit copyFromTexture:_texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
        toTexture:drawable.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    struct { struct lx_layer_frame v[LX_LAYERS]; } layers;
    const unsigned count = _pipeline ? lx_layers_get(layers.v) : 0;
    if (count) [self drawLayers:layers.v count:count into:drawable.texture with:commands];
    pthread_mutex_unlock(&_lock);

    [commands presentDrawable:drawable];
    [commands addCompletedHandler:^(id<MTLCommandBuffer> c) {
        dispatch_semaphore_signal(frames);
        lx_layers_put(layers.v, count);
        [self recycle:uploads];
    }];
    [commands commit];
}

- (void)recycle:(NSArray<Upload *> *)uploads {
    if (!uploads.count) return;
    pthread_mutex_lock(&_lock);
    for (Upload *u in uploads) if (_buffers.count < 3) [_buffers addObject:u->buffer];
    pthread_mutex_unlock(&_lock);
}

// On a Linux thread, which goes on as soon as the pixels are copied.
- (void)present:(const void *)pixels frame:(const struct lx_present *)p {
    Upload *u = [Upload new];
    u->frame = *p;
    const size_t size = (size_t) p->stride * p->height;
    pthread_mutex_lock(&_lock);
    // After a while without drawing it is less work to start over.
    const bool all = !_texture || _texture.width != p->width || _texture.height != p->height || _uploads.count >= 4;
    while (!u->buffer && _buffers.count) {
        if (_buffers.lastObject.length == size) u->buffer = _buffers.lastObject;
        [_buffers removeLastObject];
    }
    pthread_mutex_unlock(&_lock);
    if (all) { u->frame.nrects = 1; u->frame.rects[0] = (struct lx_rect) {0, 0, p->width, p->height}; }
    if (!u->buffer) u->buffer = [_device newBufferWithLength:size options:MTLResourceStorageModeShared];
    char *to = u->buffer.contents;
    if (!to) return;
    for (unsigned i = 0; i < u->frame.nrects; i++) {
        const struct lx_rect r = u->frame.rects[i];
        for (int y = r.y; y < r.y + r.h; y++) {
            const size_t at = (size_t) y * p->stride + r.x * 4;
            memcpy(to + at, (const char *) pixels + at, r.w * 4);
        }
    }
    pthread_mutex_lock(&_lock);
    if (all) {
        [_uploads removeAllObjects];
        if (!_texture || _texture.width != p->width || _texture.height != p->height) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:p->width height:p->height mipmapped:NO];
            d.storageMode = MTLStorageModePrivate;
            _texture = [_device newTextureWithDescriptor:d];
        }
    }
    [_uploads addObject:u];
    lx_layers_locate(pixels, p->width, p->height, p->stride);
    pthread_mutex_unlock(&_lock);
    // Games make a frame for every refresh: go along with the next one, as a
    // frame of its own would only wait in line.
    if (lx_layers_any()) atomic_store(&_changed, true);
    else [self paint];
    atomic_store(&_wantsFrame, true);
    if (!_hadFrame) {
        _hadFrame = YES;
        dispatch_async(dispatch_get_main_queue(), ^{ if (self.firstFrame) self.firstFrame(); });
    }
}

- (void)tick {
    const bool news = lx_layers_vsync();
    if (atomic_exchange(&_changed, false) || news) [self paint];
    if (atomic_exchange(&_wantsFrame, false)) lx_post(&(struct lx_event) {.type = LX_EV_FRAME});
}

// ---- fingers ---------------------------------------------------------------
// One finger is passed on as touch. Two fingers scroll, or click the right
// button when they only tap. Three fingers toggle the keyboard.

- (void)post:(int)type id:(int)id at:(CGPoint)p {
    CGFloat s = self.contentScaleFactor * 64;
    lx_post(&(struct lx_event) {.type = type, .id = id, .a = p.x * s, .b = p.y * s});
}
- (void)movePointer:(CGPoint)p show:(BOOL)show {
    _pointer = p;
    _cursor.hidden = !show || !_cursor.image;
    [self placeCursor];
    [self post:LX_EV_POINTER id:0 at:p];
}
- (void)button:(int)code down:(BOOL)down { lx_post(&(struct lx_event) {.type = LX_EV_BUTTON, .a = code, .b = down}); }
- (void)scrollBy:(CGPoint)d end:(BOOL)end {
    // Points on the screen to logical pixels of the desktop.
    lx_post(&(struct lx_event) {.type = LX_EV_SCROLL, .a = -d.x * 64, .b = -d.y * 64, .c = end});
}
- (int)slot:(UITouch *)t { for (int i = 0; i < 10; i++) if (_touches[i] == t) return i; return -1; }
- (NSInteger)count { NSInteger n = 0; for (int i = 0; i < 10; i++) n += _touches[i] != nil; return n; }
- (CGPoint)centerOfTouches {
    CGPoint c = CGPointZero; NSInteger n = self.count;
    for (int i = 0; i < 10; i++) if (_touches[i]) { CGPoint p = [_touches[i] locationInView:self]; c.x += p.x / n; c.y += p.y / n; }
    return c;
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *t in touches) {
        CGPoint p = [t locationInView:self];
        _lastTouchY = p.y;
        if (t.type == UITouchTypeIndirectPointer) { [self movePointer:p show:YES]; [self updateButtons:event.buttonMask]; continue; }
        _cursor.hidden = YES;
        int slot = [self slot:nil];
        if (slot < 0) continue;
        _touches[slot] = t;
        NSInteger n = self.count;
        _mostTouches = MAX(_mostTouches, n);
        if (n == 1) {
            _gesture = ONE_FINGER; _moved = NO; _mostTouches = 1;
            _firstTouch = p; _firstTouchTime = t.timestamp;
            [self post:LX_EV_TOUCH_DOWN id:0 at:p];
        } else if (_gesture == ONE_FINGER && !_moved && t.timestamp - _firstTouchTime < .3) {
            _gesture = TWO_FINGERS;
            [self post:LX_EV_TOUCH_CANCEL id:0 at:p];
            _center = self.centerOfTouches;
            [self movePointer:_center show:NO];
        } else if (_gesture == TWO_FINGERS) _center = self.centerOfTouches;
    }
    lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME});
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    for (UITouch *t in touches) {
        CGPoint p = [t locationInView:self];
        if (t.type == UITouchTypeIndirectPointer) { [self movePointer:p show:YES]; continue; }
        if (_gesture != ONE_FINGER || !_touches[0] || _touches[0] != t) continue;
        if (!_moved && hypot(p.x - _firstTouch.x, p.y - _firstTouch.y) > 8) _moved = YES;
        [self post:LX_EV_TOUCH_MOVE id:0 at:p];
    }
    if (_gesture == TWO_FINGERS && self.count >= 2) {
        CGPoint c = self.centerOfTouches, d = CGPointMake(c.x - _center.x, c.y - _center.y);
        if (!_moved && hypot(d.x, d.y) > 8) _moved = YES;
        if (_moved && _mostTouches == 2) { [self scrollBy:d end:NO]; _center = c; }
    }
    lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME});
}
- (void)end:(NSSet<UITouch *> *)touches event:(UIEvent *)event cancelled:(BOOL)cancelled {
    for (UITouch *t in touches) {
        CGPoint p = [t locationInView:self];
        if (t.type == UITouchTypeIndirectPointer) { [self movePointer:p show:YES]; [self updateButtons:cancelled ? 0 : event.buttonMask]; continue; }
        int slot = [self slot:t];
        if (slot < 0) continue;
        _touches[slot] = nil;
        if (_gesture == ONE_FINGER && slot == 0) [self post:cancelled ? LX_EV_TOUCH_CANCEL : LX_EV_TOUCH_UP id:0 at:p];
        if (_gesture == ONE_FINGER && self.count) _gesture = IGNORED;
        if (_gesture == TWO_FINGERS && !self.count) {
            if (_moved) [self scrollBy:CGPointZero end:YES];
            else if (!cancelled && t.timestamp - _firstTouchTime < .6) {
                if (_mostTouches == 2) { [self button:0x111 down:YES]; [self button:0x111 down:NO]; }
                else if (_mostTouches == 3 && self.threeFingerTap) self.threeFingerTap();
            }
        } else if (_gesture == TWO_FINGERS) _center = self.centerOfTouches;
    }
    lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME});
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self end:touches event:event cancelled:NO]; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self end:touches event:event cancelled:YES]; }

// ---- mouse and trackpad ----------------------------------------------------

- (void)updateButtons:(UIEventButtonMask)mask {
    for (int i = 0; i < 3; i++)
        if ((mask ^ _buttons) >> i & 1) [self button:0x110 + i down:mask >> i & 1];
    _buttons = mask;
}
- (void)hover:(UIHoverGestureRecognizer *)g {
    if (g.state == UIGestureRecognizerStateBegan || g.state == UIGestureRecognizerStateChanged) [self movePointer:[g locationInView:self] show:YES];
    else _cursor.hidden = YES;
}
- (void)scroll:(UIPanGestureRecognizer *)g {
    [self scrollBy:[g translationInView:self] end:g.state == UIGestureRecognizerStateEnded || g.state == UIGestureRecognizerStateCancelled];
    [g setTranslation:CGPointZero inView:self];
}
- (void)placeCursor {
    CGSize s = _cursor.image.size;
    _cursor.frame = CGRectMake(_pointer.x - _hot.x, _pointer.y - _hot.y, s.width, s.height);
}
- (void)setCursor:(const void *)pixels info:(const struct lx_cursor *)k {
    UIImage *image = nil;
    CGFloat scale = UIScreen.mainScreen.nativeScale;
    if (pixels) {
        NSMutableData *data = [NSMutableData dataWithLength:k->width * k->height * 4];
        for (unsigned y = 0; y < k->height; y++) memcpy((char *) data.mutableBytes + y * k->width * 4, (const char *) pixels + y * k->stride, k->width * 4);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef provider = CGDataProviderCreateWithCFData((CFDataRef) data);
        CGImageRef cg = CGImageCreate(k->width, k->height, 8, 32, k->width * 4, space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, provider, NULL, false, kCGRenderingIntentDefault);
        image = [UIImage imageWithCGImage:cg scale:scale orientation:UIImageOrientationUp];
        CGImageRelease(cg); CGDataProviderRelease(provider); CGColorSpaceRelease(space);
    }
    CGPoint hot = CGPointMake(k->hot_x / scale, k->hot_y / scale);
    dispatch_async(dispatch_get_main_queue(), ^{
        self->_cursor.image = image; self->_hot = hot;
        if (!image) self->_cursor.hidden = YES;
        [self placeCursor];
    });
}

// ---- on-screen keyboard ----------------------------------------------------

- (BOOL)canBecomeFirstResponder { return YES; }
- (UIView *)inputAccessoryView { return self.keyBar; }
- (BOOL)hasText { return YES; }            // keeps backspace working
- (void)insertText:(NSString *)text {
    if (self.filterText && self.filterText(text)) return;
    if ([text isEqualToString:@"\n"]) lx_post(&(struct lx_event) {.type = LX_EV_ENTER});
    else if ([text isEqualToString:@"\t"]) { post_key(15, YES); post_key(15, NO); }
    else lx_post_text(text.UTF8String);
}
- (void)deleteBackward { lx_post(&(struct lx_event) {.type = LX_EV_BACKSPACE}); }
- (UITextAutocorrectionType)autocorrectionType { return UITextAutocorrectionTypeNo; }
- (UITextAutocapitalizationType)autocapitalizationType { return UITextAutocapitalizationTypeNone; }
- (UITextSpellCheckingType)spellCheckingType { return UITextSpellCheckingTypeNo; }
- (UITextSmartQuotesType)smartQuotesType { return UITextSmartQuotesTypeNo; }
- (UITextSmartDashesType)smartDashesType { return UITextSmartDashesTypeNo; }
- (UITextSmartInsertDeleteType)smartInsertDeleteType { return UITextSmartInsertDeleteTypeNo; }
- (UIKeyboardAppearance)keyboardAppearance { return UIKeyboardAppearanceDark; }
@end

@implementation LinkTarget
- (void)tick:(CADisplayLink *)link { [self.view performSelector:@selector(tick)]; }
@end
