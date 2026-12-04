/* DOAXBV iOS port (tools/patch_sdl_ios.py): SDL's MFi rumble replaced.
 *
 * SDL 3.4 made the haptics engines on the first rumble, on the thread that
 * asked (the game's: a stutter at the first vibration); once iOS stopped an
 * engine (the app in the background) it never made it again, so the pad
 * never vibrated again; and its single endless buzz is ended by iOS after
 * about 30 s, silently. The other iOS ports met all three (Sega Rally 2,
 * Lost World, HOTD). Here:
 *  - every CoreHaptics call runs on one serial queue of its own: the game's
 *    thread only records the strengths and returns;
 *  - the engines are made, started and given a player when the pad is opened
 *    and again each time the app becomes active, so the first vibration finds
 *    them ready;
 *  - an engine iOS stopped or reset is made again at the next use;
 *  - each buzz is a finite 20 s one, made new every 15 s while it lasts.
 * The trigger motors are made only when trigger rumble is asked for. */
#import <QuartzCore/QuartzCore.h>
#ifdef SDL_PLATFORM_IOS
#import <UIKit/UIKit.h>
#endif

static dispatch_queue_t SDL3_RumbleQueue(void)
{
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
      queue = dispatch_queue_create("org.libsdl.mfi-rumble", DISPATCH_QUEUE_SERIAL);
    });
    return queue;
}

#define SDL3_RUMBLE_BUZZ_SECONDS 20.0
#define SDL3_RUMBLE_RENEW_SECONDS 15.0

API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0))
@interface SDL3_RumbleMotor : NSObject
- (id)initWithController:(GCController *)controller locality:(GCHapticsLocality)locality;
- (void)setIntensity:(float)intensity; /* on the rumble queue */
- (void)warm;                          /* on the rumble queue */
- (void)cleanup;                       /* on the rumble queue */
@end

@implementation SDL3_RumbleMotor
{
    GCController *_controller;
    GCHapticsLocality _locality;
    CHHapticEngine *_engine;
    id<CHHapticPatternPlayer> _player;
    BOOL _engine_ok;
    BOOL _playing;
    float _level;
    double _started;
    unsigned _generation;
}

- (id)initWithController:(GCController *)controller locality:(GCHapticsLocality)locality
{
    if ((self = [super init])) {
        _controller = controller;
        _locality = locality;
    }
    return self;
}

- (void)dropEngine
{
    if (_player) {
        [_player cancelAndReturnError:nil];
    }
    if (_engine) {
        [_engine stopWithCompletionHandler:nil];
    }
    _player = nil;
    _engine = nil;
    _engine_ok = NO;
    _playing = NO;
}

- (BOOL)ensureEngine
{
    if (_engine && _engine_ok) {
        return YES;
    }
    [self dropEngine];
    if (!_controller.haptics) {
        return NO;
    }
    _engine = [_controller.haptics createEngineWithLocality:_locality];
    if (!_engine) {
        return NO;
    }
    __weak SDL3_RumbleMotor *weakSelf = self;
    void (^stale)(void) = ^{
      dispatch_async(SDL3_RumbleQueue(), ^{
        SDL3_RumbleMotor *motor = weakSelf;
        if (motor) {
            motor->_engine_ok = NO; /* made again at the next use */
            motor->_player = nil;
            motor->_playing = NO;
        }
      });
    };
    _engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
      (void)reason;
      stale();
    };
    _engine.resetHandler = ^{
      stale();
    };
    NSError *error = nil;
    if (![_engine startAndReturnError:&error]) {
        SDL_LogDebug(SDL_LOG_CATEGORY_INPUT, "MFi rumble: engine not started: %s", error.localizedDescription.UTF8String);
        _engine = nil;
        return NO;
    }
    _engine_ok = YES;
    return YES;
}

- (BOOL)newPlayer
{
    NSError *error = nil;
    if (_player) {
        @try {
            [_player stopAtTime:CHHapticTimeImmediate error:nil];
        } @catch (NSException *e) {
        }
        _player = nil;
    }
    _playing = NO;
    CHHapticEventParameter *full = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1.0f];
    CHHapticEvent *buzz = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                                        parameters:@[ full ]
                                                      relativeTime:0
                                                          duration:SDL3_RUMBLE_BUZZ_SECONDS];
    CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[ buzz ] parameters:@[] error:&error];
    /* SMO iOS port: CoreHaptics throws (not an error) when the engine has stopped, as iOS does in the background before
     * stoppedHandler runs: a renew due then ended the app (uncaught 'com.apple.CoreHaptics' ... checkEngineRunning). */
    @try {
        _player = (pattern && _engine_ok) ? [_engine createPlayerWithPattern:pattern error:&error] : nil;
    } @catch (NSException *e) {
        _player = nil;
    }
    if (!_player) {
        _engine_ok = NO;
        return NO;
    }
    _started = CACurrentMediaTime();
    ++_generation;
    return YES;
}

- (BOOL)send:(float)level
{
    NSError *error = nil;
    CHHapticDynamicParameter *p = [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl
                                                                                  value:level
                                                                           relativeTime:0];
    BOOL ok = NO;
    @try {
        ok = [_player sendParameters:@[ p ] atTime:CHHapticTimeImmediate error:&error];
    } @catch (NSException *e) {
        ok = NO;
    }
    if (!ok) {
        _engine_ok = NO;
        return NO;
    }
    return YES;
}

- (void)setIntensity:(float)intensity
{
    _level = intensity < 0.0f ? 0.0f : intensity > 1.0f ? 1.0f : intensity;
    if (_level == 0.0f) {
        if (_player && _playing) {
            @try {
                [_player stopAtTime:CHHapticTimeImmediate error:nil];
            } @catch (NSException *e) {
            }
        }
        _playing = NO;
        return;
    }
    if (![self ensureEngine]) {
        return;
    }
    if (_player && CACurrentMediaTime() - _started > SDL3_RUMBLE_RENEW_SECONDS) {
        [self newPlayer];
    }
    if (!_player && ![self newPlayer]) {
        return;
    }
    if (![self send:_level]) {
        return;
    }
    if (!_playing) {
        NSError *error = nil;
        BOOL ok = NO;
        @try {
            ok = [_player startAtTime:CHHapticTimeImmediate error:&error];
        } @catch (NSException *e) {
            ok = NO;
        }
        if (!ok) {
            _engine_ok = NO;
            return;
        }
        _playing = YES;
        [self renewLater:_generation];
    }
}

/* A held vibration outlives a 20 s buzz: a new one before it ends. */
- (void)renewLater:(unsigned)generation
{
    __weak SDL3_RumbleMotor *weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(SDL3_RUMBLE_RENEW_SECONDS * NSEC_PER_SEC)), SDL3_RumbleQueue(), ^{
      SDL3_RumbleMotor *motor = weakSelf;
      if (!motor || !motor->_playing || !motor->_engine_ok || motor->_generation != generation || motor->_level <= 0.0f) {
          return;
      }
      @autoreleasepool {
          float level = motor->_level;
          [motor newPlayer];
          [motor setIntensity:level];
      }
    });
}

- (void)warm
{
    if (![self ensureEngine]) {
        return;
    }
    if (!_player || CACurrentMediaTime() - _started > SDL3_RUMBLE_RENEW_SECONDS) {
        [self newPlayer];
    }
}

- (void)cleanup
{
    [self dropEngine];
    _controller = nil;
}
@end

API_AVAILABLE(macos(11.0), ios(14.0), tvos(14.0))
@interface SDL3_RumbleContext : NSObject
- (id)initWithController:(GCController *)controller;
- (bool)rumbleWithLowFrequency:(Uint16)low_frequency_rumble andHighFrequency:(Uint16)high_frequency_rumble;
- (bool)rumbleLeftTrigger:(Uint16)left_rumble andRightTrigger:(Uint16)right_rumble;
- (void)warm;
- (void)cleanup;
@end

@implementation SDL3_RumbleContext
{
    GCController *_controller;
    SDL3_RumbleMotor *_motor[4]; /* low (left handle), high (right handle), left trigger, right trigger */
    SDL_AtomicInt _wanted[4];    /* the strengths asked for, 0..65535 */
    SDL_AtomicInt _queued;
    id _activeObserver;
    BOOL _triggers;
}

- (id)initWithController:(GCController *)controller
{
    if ((self = [super init])) {
        _controller = controller;
        _motor[0] = [[SDL3_RumbleMotor alloc] initWithController:controller locality:GCHapticsLocalityLeftHandle];
        _motor[1] = [[SDL3_RumbleMotor alloc] initWithController:controller locality:GCHapticsLocalityRightHandle];
        NSSet *localities = controller.haptics.supportedLocalities;
        _triggers = [localities containsObject:GCHapticsLocalityLeftTrigger] &&
                    [localities containsObject:GCHapticsLocalityRightTrigger];
#ifdef SDL_PLATFORM_IOS
        __weak SDL3_RumbleContext *weakSelf = self;
        _activeObserver = [NSNotificationCenter.defaultCenter addObserverForName:UIApplicationDidBecomeActiveNotification
                                                                           object:nil
                                                                            queue:nil
                                                                       usingBlock:^(NSNotification *note) {
                                                                         [weakSelf warm];
                                                                       }];
#endif
    }
    return self;
}

- (void)apply
{
    SDL_SetAtomicInt(&_queued, 0);
    for (int i = 0; i < 4; ++i) {
        if (i >= 2 && !_motor[i]) {
            if (!_triggers || SDL_GetAtomicInt(&_wanted[i]) == 0) {
                continue;
            }
            _motor[i] = [[SDL3_RumbleMotor alloc] initWithController:_controller
                                                            locality:i == 2 ? GCHapticsLocalityLeftTrigger : GCHapticsLocalityRightTrigger];
        }
        [_motor[i] setIntensity:(float)SDL_GetAtomicInt(&_wanted[i]) / 65535.0f];
    }
}

- (void)queueApply
{
    if (SDL_CompareAndSwapAtomicInt(&_queued, 0, 1)) {
        dispatch_async(SDL3_RumbleQueue(), ^{
          @autoreleasepool {
              [self apply];
          }
        });
    }
}

- (bool)rumbleWithLowFrequency:(Uint16)low_frequency_rumble andHighFrequency:(Uint16)high_frequency_rumble
{
    SDL_SetAtomicInt(&_wanted[0], low_frequency_rumble);
    SDL_SetAtomicInt(&_wanted[1], high_frequency_rumble);
    [self queueApply];
    return true;
}

- (bool)rumbleLeftTrigger:(Uint16)left_rumble andRightTrigger:(Uint16)right_rumble
{
    if (!_triggers) {
        return SDL_Unsupported();
    }
    SDL_SetAtomicInt(&_wanted[2], left_rumble);
    SDL_SetAtomicInt(&_wanted[3], right_rumble);
    [self queueApply];
    return true;
}

- (void)warm
{
    dispatch_async(SDL3_RumbleQueue(), ^{
      @autoreleasepool {
          [self->_motor[0] warm];
          [self->_motor[1] warm];
      }
    });
}

- (void)cleanup
{
    if (_activeObserver) {
        [NSNotificationCenter.defaultCenter removeObserver:_activeObserver];
        _activeObserver = nil;
    }
    for (int i = 0; i < 4; ++i) {
        SDL_SetAtomicInt(&_wanted[i], 0);
    }
    dispatch_async(SDL3_RumbleQueue(), ^{
      @autoreleasepool {
          for (int i = 0; i < 4; ++i) {
              [self->_motor[i] cleanup];
              self->_motor[i] = nil;
          }
      }
    });
}
@end

static SDL3_RumbleContext *IOS_JoystickInitRumble(GCController *controller)
{
    @autoreleasepool {
        if (@available(macOS 11.0, iOS 14.0, tvOS 14.0, *)) {
            if (controller.haptics) {
                return [[SDL3_RumbleContext alloc] initWithController:controller];
            }
        }
    }
    return nil;
}

/* Called as the pad is opened: the engines made ahead of the first rumble. */
static void SDL_DOAXBV_WarmRumble(SDL_JoystickDeviceItem *device)
{
    if (@available(macOS 11.0, iOS 14.0, tvOS 14.0, *)) {
        if (!device->rumble && device->controller && device->controller.haptics) {
            SDL3_RumbleContext *rumble = IOS_JoystickInitRumble(device->controller);
            if (rumble) {
                device->rumble = (void *)CFBridgingRetain(rumble);
            }
        }
        if (device->rumble) {
            [(__bridge SDL3_RumbleContext *)device->rumble warm];
        }
    }
}

