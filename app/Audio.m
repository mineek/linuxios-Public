#import <AVFoundation/AVFoundation.h>
#include <stdatomic.h>
#include <unistd.h>
#import "Audio.h"

enum { RATE = 48000, FRAMES = 9600, LOW = 1920 };  // 200 ms buffer, starts at 40 ms
static int16_t ring[FRAMES][2];
static atomic_ullong written, played;
static atomic_bool running, starting;
static atomic_uint idle;                   // silent render calls in a row
static bool filling = true;                // render thread only

static AVAudioEngine *engine;

static void stop(void) {
    [engine stop];
    atomic_store(&running, false);
    [AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
}

static void start(void) {
    if (!engine) {
        engine = [AVAudioEngine new];
        AVAudioFormat *format = [[AVAudioFormat alloc] initStandardFormatWithSampleRate:RATE channels:2];
        AVAudioSourceNode *source = [[AVAudioSourceNode alloc] initWithFormat:format renderBlock:
            ^OSStatus(BOOL *silence, const AudioTimeStamp *time, AVAudioFrameCount count, AudioBufferList *out) {
                unsigned long long w = atomic_load_explicit(&written, memory_order_acquire), r = atomic_load_explicit(&played, memory_order_relaxed);
                unsigned have = (unsigned) (w - r);
                if (filling && have < LOW) have = 0; else filling = false;
                float *left = out->mBuffers[0].mData, *right = out->mBuffers[1].mData;
                unsigned n = have < count ? have : count;
                for (unsigned i = 0; i < n; i++) {
                    left[i] = ring[(r + i) % FRAMES][0] / 32768.f;
                    right[i] = ring[(r + i) % FRAMES][1] / 32768.f;
                }
                for (unsigned i = n; i < count; i++) left[i] = right[i] = 0;
                if (n < count) filling = true;
                atomic_store_explicit(&played, r + n, memory_order_release);
                *silence = n == 0;
                if (n) atomic_store(&idle, 0);
                else if (atomic_fetch_add(&idle, 1) == RATE * 3 / count)
                    dispatch_async(dispatch_get_main_queue(), ^{ if (atomic_load(&idle)) stop(); });
                return noErr;
            }];
        [engine attachNode:source];
        [engine connect:source to:engine.mainMixerNode format:format];
        // A phone call or unplugged headphones stop the engine; the next sound starts it.
        for (NSNotificationName name in @[AVAudioSessionInterruptionNotification, AVAudioEngineConfigurationChangeNotification])
            [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *n) {
                if (!engine.isRunning) atomic_store(&running, false);
            }];
    }
    AVAudioSession *session = AVAudioSession.sharedInstance;
    [session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeDefault options:AVAudioSessionCategoryOptionMixWithOthers error:nil];
    [session setPreferredIOBufferDuration:0.01 error:nil];
    atomic_store(&idle, 0);
    if ([session setActive:YES error:nil] && [engine startAndReturnError:nil]) atomic_store(&running, true);
    atomic_store(&starting, false);
}

size_t audio_write(const void *pcm, size_t size) {
    size_t frames = size / 4, done = 0;
    const int16_t (*in)[2] = pcm;
    unsigned waits = 0;
    while (done < frames) {
        if (!atomic_load(&running) && !atomic_exchange(&starting, true)) dispatch_async(dispatch_get_main_queue(), ^{ start(); });
        unsigned long long w = atomic_load_explicit(&written, memory_order_relaxed), r = atomic_load_explicit(&played, memory_order_acquire);
        size_t space = FRAMES - (size_t) (w - r), n = frames - done < space ? frames - done : space;
        if (!n) {
            // Without an output device, sound passes at its normal speed.
            if (!atomic_load(&running) && ++waits > 40) return size;
            usleep(5000);
            continue;
        }
        for (size_t i = 0; i < n; i++) memcpy(ring[(w + i) % FRAMES], in[done + i], 4);
        atomic_store_explicit(&written, w + n, memory_order_release);
        done += n;
    }
    return size;
}
