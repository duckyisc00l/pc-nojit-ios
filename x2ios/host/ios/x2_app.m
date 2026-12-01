// Minimal iOS host: runs the payload x2_app_entry on a background thread; output shows on screen and goes to Documents/x2_log.txt.
#import <UIKit/UIKit.h>
#include <os/proc.h>
#include <mach/mach.h>
#import <QuartzCore/CAMetalLayer.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AVFAudio/AVFAudio.h>
#import <GameController/GameController.h>
#include <os/lock.h>
#import "x2_perf_overlay.h"
#import "x2_launcher.h"
void x2_host_profile_start(const char *documents);   /* x2_host_profile.c */
extern int x2_metal_attach_layer(void *layer) __attribute__((weak_import));
extern void x2_audio_attach(uint32_t rate, uint32_t period) __attribute__((weak_import));
extern void x2_audio_render(float *out, uint32_t frames) __attribute__((weak_import));
typedef struct { uint16_t buttons; uint8_t left_trigger, right_trigger; int16_t thumb_lx, thumb_ly, thumb_rx, thumb_ry; } x2_gamepad;
extern void x2_win64_set_gamepad_source(int (*source)(uint32_t index, x2_gamepad *out)) __attribute__((weak_import));
extern void x2_win64_raw_mouse(int32_t dx, int32_t dy, uint16_t button_flags, int16_t wheel) __attribute__((weak_import));
extern void x2_win64_raw_key(uint16_t vkey, uint16_t make_code, int extended, int down) __attribute__((weak_import));
extern int x2_win64_input_script_start(const char *script) __attribute__((weak_import));

extern int x2_app_entry(void (*sink)(const char *line));

static UITextView *g_view;
static NSMutableString *g_text;
static FILE *g_log;

/* Default touch layout, fed into the same Win32 raw input as a hardware
 * keyboard and mouse: a drag starting in the left 40% is a stick for
 * W/A/S/D, a drag elsewhere moves the mouse (relative), a short tap there
 * clicks the left button, and the top-left corner button sends Escape. */
enum { TOUCH_STICK = 1, TOUCH_LOOK, TOUCH_ESCAPE };
/* Touch, the hardware keyboard and any other source may hold the same key;
 * count holders so a key goes up only when the last one releases it. Called
 * from the main thread, where all touch and GCKeyboard handlers run. */
static uint8_t g_key_holders[256];
static void send_key(uint16_t vkey, uint16_t make, int extended, int down)
{
    uint8_t *holders = &g_key_holders[vkey & 0xFF];
    if (down ? (*holders)++ : (*holders && --*holders)) return;
    x2_win64_raw_key(vkey, make, extended, down);
}
static const struct { uint16_t vkey, make; } k_stick_keys[4] = { { 'W', 0x11 }, { 'A', 0x1E }, { 'S', 0x1F }, { 'D', 0x20 } };
/* Apple's on-screen controller stands in for a gamepad while no physical
 * one is connected. It is listed in GCController.controllers, so it reaches
 * the game through XInput like any pad. While it is shown the touch stick
 * and look areas step aside so the two layouts do not compete for the same
 * touches; the Escape corner stays. X2_VIRTUAL_PAD=0 keeps the touch layout. */
static GCVirtualController *g_virtual_pad;
static BOOL g_virtual_pad_shown;
/* Dedicated touch-pad overlay (Xbox layout).  It feeds the same XInput
 * snapshot as a physical controller and replaces Apple's virtual controller
 * by default, whose fixed layout cannot offer every XInput button. */
static BOOL g_pad_overlay_active;
static void overlay_rstick(int rx, int ry);
@interface X2TouchState : NSObject
@property(nonatomic) int role;
@property(nonatomic) CGPoint origin, last;
@property(nonatomic) NSTimeInterval began;
@property(nonatomic) CGFloat travel;
@property(nonatomic) unsigned keys;     /* bit i = k_stick_keys[i] held */
@end
@implementation X2TouchState
@end
@interface X2MetalView : UIView
@property(nonatomic, strong) NSMapTable *touchStates;
@end
@implementation X2MetalView
+ (Class)layerClass { return [CAMetalLayer class]; }
- (instancetype)initWithFrame:(CGRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.multipleTouchEnabled = YES;
        self.touchStates = [NSMapTable weakToStrongObjectsMapTable];
        UILabel *escape = [[UILabel alloc] initWithFrame:CGRectMake(16, 16, 64, 44)];
        escape.text = @"Esc"; escape.textAlignment = NSTextAlignmentCenter;
        escape.textColor = [UIColor colorWithWhite:1 alpha:0.6];
        escape.backgroundColor = [UIColor colorWithWhite:0 alpha:0.3];
        escape.layer.cornerRadius = 8; escape.clipsToBounds = YES;
        [self addSubview:escape];
    }
    return self;
}
static void set_stick_keys(X2TouchState *t, unsigned keys)
{
    for (unsigned i = 0; i < 4; i++)
        if ((t.keys ^ keys) & (1u << i)) send_key(k_stick_keys[i].vkey, k_stick_keys[i].make, 0, (keys >> i) & 1);
    t.keys = keys;
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    if (!x2_win64_raw_key) return;
    for (UITouch *touch in touches) {
        X2TouchState *t = [X2TouchState new];
        CGPoint p = [touch locationInView:self];
        t.origin = t.last = p; t.began = touch.timestamp;
        t.role = CGRectContainsPoint(CGRectMake(0, 0, 96, 76), p) ? TOUCH_ESCAPE :
                 (!g_pad_overlay_active && p.x < self.bounds.size.width * 0.4) ? TOUCH_STICK : TOUCH_LOOK;
        if (g_virtual_pad_shown && t.role != TOUCH_ESCAPE) continue;
        if (t.role == TOUCH_ESCAPE) send_key(0x1B, 0x01, 0, 1);
        [self.touchStates setObject:t forKey:touch];
    }
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    for (UITouch *touch in touches) {
        X2TouchState *t = [self.touchStates objectForKey:touch];
        CGPoint p = [touch locationInView:self];
        if (t.role == TOUCH_LOOK) {
            if (g_pad_overlay_active) {
                /* With the Xbox overlay shown, right-half drags move the
                 * camera through the virtual right stick (the guest reads
                 * XInput, not the mouse, once a pad is present). */
                const CGFloat radius = 70;
                CGFloat dx = p.x - t.origin.x, dy = p.y - t.origin.y;
                CGFloat len = hypot(dx, dy);
                if (len > radius) { dx *= radius / len; dy *= radius / len; }
                overlay_rstick((int)lrint(dx / radius * 32767), (int)lrint(-dy / radius * 32767));
            } else {
                CGFloat dx = p.x - t.last.x, dy = p.y - t.last.y;
                t.travel += hypot(dx, dy);
                int32_t mx = (int32_t)lrint(dx * 2), my = (int32_t)lrint(dy * 2);
                if (mx || my) x2_win64_raw_mouse(mx, my, 0, 0);
            }
        } else if (t.role == TOUCH_STICK) {
            const CGFloat dead = 20;
            CGFloat dx = p.x - t.origin.x, dy = p.y - t.origin.y;
            set_stick_keys(t, (dy < -dead ? 1u : 0) | (dx < -dead ? 2u : 0) | (dy > dead ? 4u : 0) | (dx > dead ? 8u : 0));
        }
        t.last = p;
    }
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    (void)event;
    for (UITouch *touch in touches) {
        X2TouchState *t = [self.touchStates objectForKey:touch];
        if (t.role == TOUCH_LOOK && g_pad_overlay_active) {
            overlay_rstick(0, 0);
        } else if (t.role == TOUCH_LOOK && t.travel < 10 && touch.timestamp - t.began < 0.3) {
            x2_win64_raw_mouse(0, 0, 0x1, 0); x2_win64_raw_mouse(0, 0, 0x2, 0);
        } else if (t.role == TOUCH_STICK) set_stick_keys(t, 0);
        else if (t.role == TOUCH_ESCAPE) send_key(0x1B, 0x01, 0, 0);
        [self.touchStates removeObjectForKey:touch];
    }
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self touchesEnded:touches withEvent:event]; }
@end

static void sink(const char *line)
{
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
    }
    NSString *s = [NSString stringWithUTF8String:line] ?: @"<non-utf8>";
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_text appendFormat:@"%@\n", s];
        g_view.text = g_text;
    });
}

/* Sound output: a RemoteIO unit pulls interleaved float stereo from the
 * DirectSound mixer; the unit converts 48 kHz to the hardware rate. */
static AudioComponentInstance g_audio_unit;
static OSStatus render_audio(void *ref, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *stamp,
                             UInt32 bus, UInt32 frames, AudioBufferList *data)
{
    (void)ref; (void)flags; (void)stamp; (void)bus;
    x2_audio_render((float *)data->mBuffers[0].mData, frames);
    return noErr;
}
static void start_audio(void)
{
    AVAudioSession *session = [AVAudioSession sharedInstance];
    NSError *error = nil;
    if (![session setCategory:AVAudioSessionCategoryPlayback error:&error] || ![session setActive:YES error:&error]) {
        fprintf(stderr, "x2 audio: session unavailable: %s\n", error.localizedDescription.UTF8String ?: "unknown");
        return;
    }
    AudioComponentDescription desc = { kAudioUnitType_Output, kAudioUnitSubType_RemoteIO, kAudioUnitManufacturer_Apple, 0, 0 };
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    AudioStreamBasicDescription format = { 0 };
    format.mSampleRate = 48000; format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mChannelsPerFrame = 2; format.mBitsPerChannel = 32; format.mFramesPerPacket = 1;
    format.mBytesPerFrame = format.mBytesPerPacket = 8;
    AURenderCallbackStruct callback = { render_audio, NULL };
    if (!component || AudioComponentInstanceNew(component, &g_audio_unit) ||
        AudioUnitSetProperty(g_audio_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &format, sizeof format) ||
        AudioUnitSetProperty(g_audio_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof callback) ||
        AudioUnitInitialize(g_audio_unit)) {
        fprintf(stderr, "x2 audio: RemoteIO setup failed\n");
        return;
    }
    x2_audio_attach(48000, (uint32_t)(session.IOBufferDuration * 48000 + 0.5));
    if (AudioOutputUnitStart(g_audio_unit)) { fprintf(stderr, "x2 audio: RemoteIO start failed\n"); return; }
    fprintf(stderr, "x2 audio: RemoteIO hardware=%.0f Hz IO buffer=%.1f ms\n", session.sampleRate, session.IOBufferDuration * 1000);
}

/* Game controllers: the main run loop samples GCExtendedGamepad at 120 Hz into
 * a locked snapshot in XInput layout; guest threads only read the snapshot. */
static os_unfair_lock g_pad_lock = OS_UNFAIR_LOCK_INIT;
static x2_gamepad g_pads[4];
static int g_pad_present[4];
/* Touch-pad overlay state lives beside the sampled physical pads: the guest
 * polls XInput through read_gamepad, which falls back to this snapshot. */
enum {
    PAD_DPAD_UP = 0x0001, PAD_DPAD_DOWN = 0x0002, PAD_DPAD_LEFT = 0x0004, PAD_DPAD_RIGHT = 0x0008,
    PAD_START = 0x0010, PAD_BACK = 0x0020, PAD_L3 = 0x0040, PAD_R3 = 0x0080,
    PAD_LB = 0x0100, PAD_RB = 0x0200,
    PAD_A = 0x1000, PAD_B = 0x2000, PAD_X = 0x4000, PAD_Y = 0x8000,
};
static x2_gamepad g_overlay_pad;
static int g_overlay_present;
static int16_t stick(float v) { v = v < -1 ? -1 : v > 1 ? 1 : v; return (int16_t)(v < 0 ? v * 32768.0f : v * 32767.0f); }
static void sample_gamepads(void)
{
    x2_gamepad pads[4] = { 0 }; int present[4] = { 0 };
    NSUInteger slot = 0;
    for (GCController *controller in GCController.controllers) {
        GCExtendedGamepad *g = controller.extendedGamepad;
        if (!g || slot >= 4) continue;
        x2_gamepad *p = &pads[slot]; present[slot++] = 1;
        struct { GCControllerButtonInput *button; uint16_t bit; } map[] = {
            { g.dpad.up, 0x0001 }, { g.dpad.down, 0x0002 }, { g.dpad.left, 0x0004 }, { g.dpad.right, 0x0008 },
            { g.buttonMenu, 0x0010 }, { g.buttonOptions, 0x0020 }, { g.leftThumbstickButton, 0x0040 },
            { g.rightThumbstickButton, 0x0080 }, { g.leftShoulder, 0x0100 }, { g.rightShoulder, 0x0200 },
            { g.buttonA, 0x1000 }, { g.buttonB, 0x2000 }, { g.buttonX, 0x4000 }, { g.buttonY, 0x8000 },
        };
        for (unsigned i = 0; i < sizeof map / sizeof *map; i++) if (map[i].button.pressed) p->buttons |= map[i].bit;
        p->left_trigger = (uint8_t)(g.leftTrigger.value * 255.0f + 0.5f);
        p->right_trigger = (uint8_t)(g.rightTrigger.value * 255.0f + 0.5f);
        p->thumb_lx = stick(g.leftThumbstick.xAxis.value); p->thumb_ly = stick(g.leftThumbstick.yAxis.value);
        p->thumb_rx = stick(g.rightThumbstick.xAxis.value); p->thumb_ry = stick(g.rightThumbstick.yAxis.value);
    }
    os_unfair_lock_lock(&g_pad_lock);
    memcpy(g_pads, pads, sizeof pads); memcpy(g_pad_present, present, sizeof present);
    os_unfair_lock_unlock(&g_pad_lock);
}
static BOOL physical_pad_connected(void)
{
    for (GCController *controller in GCController.controllers)
        if (controller != g_virtual_pad.controller && controller.extendedGamepad) return YES;
    return NO;
}
/* Show the on-screen controller exactly when no physical gamepad is present. */
static void update_virtual_pad(void)
{
    BOOL want = !physical_pad_connected();
    if (want == g_virtual_pad_shown) return;
    g_virtual_pad_shown = want;
    if (want) [g_virtual_pad connectWithReplyHandler:^(NSError *error) {
        if (error) { fprintf(stderr, "x2: virtual controller: %s\n", error.localizedDescription.UTF8String); g_virtual_pad_shown = NO; }
    }];
    else [g_virtual_pad disconnect];
}
static void start_virtual_pad(void)
{
    const char *setting = getenv("X2_VIRTUAL_PAD");
    if (setting && setting[0] == '0') return;
    /* The system rejects some element sets by throwing (a left thumbstick
     * together with a direction pad, for one). Try the full layout, then a
     * smaller one; if both are rejected keep the touch layout. */
    NSArray *layouts = @[
        @[ GCInputLeftThumbstick, GCInputRightThumbstick, GCInputButtonA, GCInputButtonB, GCInputButtonX, GCInputButtonY,
           GCInputLeftShoulder, GCInputRightShoulder, GCInputLeftTrigger, GCInputRightTrigger, GCInputButtonMenu ],
        @[ GCInputLeftThumbstick, GCInputRightThumbstick, GCInputButtonA, GCInputButtonB ],
    ];
    for (NSArray *elements in layouts) {
        GCVirtualControllerConfiguration *config = [GCVirtualControllerConfiguration new];
        config.elements = [NSSet setWithArray:elements];
        @try { g_virtual_pad = [[GCVirtualController alloc] initWithConfiguration:config]; }
        @catch (NSException *e) { fprintf(stderr, "x2: virtual controller layout rejected: %s\n", e.reason.UTF8String ?: "?"); }
        if (g_virtual_pad) break;
    }
    if (!g_virtual_pad) return;
    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    for (NSNotificationName name in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ])
        [center addObserverForName:name object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            (void)note; update_virtual_pad();
        }];
    update_virtual_pad();
}
static int read_gamepad(uint32_t index, x2_gamepad *out)
{
    os_unfair_lock_lock(&g_pad_lock);
    int present = index < 4 && g_pad_present[index];
    if (present) *out = g_pads[index];
    else if (index == 0 && g_overlay_present) { *out = g_overlay_pad; present = 1; }
    os_unfair_lock_unlock(&g_pad_lock);
    return present;
}

/* ---- Xbox-layout touch pad --------------------------------------------- */
/* For titles played with an XInput pad the overlay presents a complete virtual
 * one instead of translating touches to keyboard keys.  Each control is a
 * plain XInput button (A/B/X/Y, shoulders, triggers, stick clicks, D-pad,
 * Start); what a button does in a given game belongs in that game's notes. */
static void overlay_button(uint16_t bit, int down)
{
    os_unfair_lock_lock(&g_pad_lock);
    if (down) g_overlay_pad.buttons |= bit; else g_overlay_pad.buttons &= (uint16_t)~bit;
    uint16_t now = g_overlay_pad.buttons;
    os_unfair_lock_unlock(&g_pad_lock);
    /* X2_INPUT_TRACE=1: confirm that touches reach the XInput snapshot. */
    static int shown;
    const char *trace = getenv("X2_INPUT_TRACE");
    if (trace && trace[0] == '1' && shown < 40) {
        shown++;
        fprintf(stderr, "x2 pad overlay: bit 0x%04x %s -> buttons 0x%04x\n", bit, down ? "down" : "up", now);
    }
}
static void overlay_trigger(int which, int value)
{
    os_unfair_lock_lock(&g_pad_lock);
    if (which == 1) g_overlay_pad.left_trigger = (uint8_t)value;
    else g_overlay_pad.right_trigger = (uint8_t)value;
    os_unfair_lock_unlock(&g_pad_lock);
}
static void overlay_lstick(int lx, int ly)
{
    os_unfair_lock_lock(&g_pad_lock);
    g_overlay_pad.thumb_lx = (int16_t)lx; g_overlay_pad.thumb_ly = (int16_t)ly;
    os_unfair_lock_unlock(&g_pad_lock);
}
static void overlay_rstick(int rx, int ry)
{
    os_unfair_lock_lock(&g_pad_lock);
    g_overlay_pad.thumb_rx = (int16_t)rx; g_overlay_pad.thumb_ry = (int16_t)ry;
    os_unfair_lock_unlock(&g_pad_lock);
}

@interface X2PadButton : UIView
@property(nonatomic) uint16_t pad_bit;
@property(nonatomic) int pad_trigger;
@property(nonatomic) BOOL held;
@property(nonatomic, strong) UILabel *label;
@property(nonatomic, strong) UIColor *tint;
@end
@implementation X2PadButton
- (instancetype)initWithTitle:(NSString *)title color:(UIColor *)color
{
    if ((self = [super initWithFrame:CGRectZero])) {
        self.tint = color;
        self.backgroundColor = [color colorWithAlphaComponent:0.24];
        self.layer.cornerRadius = 22;
        self.layer.borderWidth = 1;
        self.layer.borderColor = [color colorWithAlphaComponent:0.8].CGColor;
        self.multipleTouchEnabled = YES;
        self.exclusiveTouch = NO;
        UILabel *label = [[UILabel alloc] initWithFrame:self.bounds];
        label.text = title;
        label.textAlignment = NSTextAlignmentCenter;
        label.textColor = [UIColor colorWithWhite:1 alpha:0.92];
        label.font = [UIFont boldSystemFontOfSize:16];
        label.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        label.userInteractionEnabled = NO;
        self.label = label;
        [self addSubview:label];
    }
    return self;
}
- (void)layoutSubviews
{
    [super layoutSubviews];
    self.layer.cornerRadius = MIN(self.bounds.size.width, self.bounds.size.height) / 2;
    self.label.font = [UIFont boldSystemFontOfSize:MAX(12, MIN(self.bounds.size.width, self.bounds.size.height) * 0.30)];
}
- (void)setHeld:(BOOL)held
{
    if (_held == held) return;
    _held = held;
    self.backgroundColor = [self.tint colorWithAlphaComponent:held ? 0.65 : 0.24];
    if (self.pad_trigger) overlay_trigger(self.pad_trigger, held ? 255 : 0);
    else if (self.pad_bit) overlay_button(self.pad_bit, held);
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { self.held = YES; }
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    UITouch *touch = touches.anyObject;
    self.held = CGRectContainsPoint(self.bounds, [touch locationInView:self]);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { self.held = NO; }
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { self.held = NO; }
@end

@interface X2PadStick : UIView
@property(nonatomic, strong) UIView *knob;
@property(nonatomic) BOOL right;     /* NO = left thumbstick, YES = right thumbstick */
@end
@implementation X2PadStick
- (instancetype)initWithFrame:(CGRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.backgroundColor = [UIColor colorWithWhite:0 alpha:0.22];
        self.layer.cornerRadius = MIN(frame.size.width, frame.size.height) / 2;
        self.layer.borderWidth = 1;
        self.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.28].CGColor;
        CGFloat d = frame.size.width * 0.42;
        self.knob = [[UIView alloc] initWithFrame:CGRectMake((frame.size.width - d) / 2, (frame.size.height - d) / 2, d, d)];
        self.knob.backgroundColor = [UIColor colorWithWhite:1 alpha:0.45];
        self.knob.layer.cornerRadius = d / 2;
        self.knob.userInteractionEnabled = NO;
        [self addSubview:self.knob];
        self.multipleTouchEnabled = YES;
    }
    return self;
}
- (void)layoutSubviews
{
    [super layoutSubviews];
    CGFloat d = self.bounds.size.width * 0.42;
    self.layer.cornerRadius = MIN(self.bounds.size.width, self.bounds.size.height) / 2;
    self.knob.bounds = CGRectMake(0, 0, d, d);
    self.knob.layer.cornerRadius = d / 2;
    self.knob.center = CGPointMake(self.bounds.size.width / 2, self.bounds.size.height / 2);
}
- (void)track:(UITouch *)touch
{
    CGPoint p = [touch locationInView:self];
    CGFloat cx = self.bounds.size.width / 2, cy = self.bounds.size.height / 2;
    CGFloat dx = p.x - cx, dy = p.y - cy;
    CGFloat r = self.bounds.size.width / 2 - self.knob.bounds.size.width / 2;
    if (r < 8) r = 8;
    CGFloat len = hypot(dx, dy);
    if (len > r) { dx *= r / len; dy *= r / len; }
    self.knob.center = CGPointMake(cx + dx, cy + dy);
    int x = (int)lrint(dx / r * 32767), y = (int)lrint(-dy / r * 32767);
    if (self.right) overlay_rstick(x, y); else overlay_lstick(x, y);
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self track:touches.anyObject]; }
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self track:touches.anyObject]; }
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    self.knob.center = CGPointMake(self.bounds.size.width / 2, self.bounds.size.height / 2);
    if (self.right) overlay_rstick(0, 0); else overlay_lstick(0, 0);
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { [self touchesEnded:touches withEvent:event]; }
@end

/* Controls in Xbox controller order.  Index order is used by layoutSubviews. */
enum { PB_A, PB_B, PB_X, PB_Y, PB_LB, PB_RB, PB_LT, PB_RT, PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT,
       PB_L3, PB_R3, PB_VIEW, PB_MENU, PB_COUNT };
@interface X2PadOverlayView : UIView
@property(nonatomic, strong) X2PadStick *stick;
@property(nonatomic, strong) X2PadStick *rstick;
@property(nonatomic, strong) NSArray<X2PadButton *> *buttons;
@end
@implementation X2PadOverlayView
- (instancetype)initWithFrame:(CGRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.backgroundColor = [UIColor clearColor];
        self.multipleTouchEnabled = YES;
        self.stick = [[X2PadStick alloc] initWithFrame:CGRectZero];
        [self addSubview:self.stick];
        self.rstick = [[X2PadStick alloc] initWithFrame:CGRectZero];
        self.rstick.right = YES;
        [self addSubview:self.rstick];
        UIColor *white = [UIColor whiteColor];
        UIColor *green = [UIColor colorWithRed:0.38 green:0.80 blue:0.33 alpha:1];
        UIColor *red = [UIColor colorWithRed:0.93 green:0.30 blue:0.28 alpha:1];
        UIColor *blue = [UIColor colorWithRed:0.25 green:0.55 blue:0.98 alpha:1];
        UIColor *yellow = [UIColor colorWithRed:0.98 green:0.80 blue:0.22 alpha:1];
        struct { const char *title; uint16_t bit; int trigger; UIColor *color; } defs[PB_COUNT] = {
            [PB_A] = {"A", PAD_A, 0, green}, [PB_B] = {"B", PAD_B, 0, red},
            [PB_X] = {"X", PAD_X, 0, blue},  [PB_Y] = {"Y", PAD_Y, 0, yellow},
            [PB_LB] = {"LB", PAD_LB, 0, white}, [PB_RB] = {"RB", PAD_RB, 0, white},
            [PB_LT] = {"LT", 0, 1, white},      [PB_RT] = {"RT", 0, 2, white},
            [PB_UP] = {"↑", PAD_DPAD_UP, 0, white}, [PB_DOWN] = {"↓", PAD_DPAD_DOWN, 0, white},
            [PB_LEFT] = {"←", PAD_DPAD_LEFT, 0, white}, [PB_RIGHT] = {"→", PAD_DPAD_RIGHT, 0, white},
            [PB_L3] = {"L3", PAD_L3, 0, white}, [PB_R3] = {"R3", PAD_R3, 0, white},
            [PB_VIEW] = {"⧉", PAD_BACK, 0, white}, [PB_MENU] = {"☰", PAD_START, 0, white},
        };
        NSMutableArray *buttons = [NSMutableArray array];
        for (unsigned i = 0; i < PB_COUNT; i++) {
            X2PadButton *b = [[X2PadButton alloc] initWithTitle:[NSString stringWithUTF8String:defs[i].title]
                                                          color:defs[i].color];
            b.pad_bit = defs[i].bit;
            b.pad_trigger = defs[i].trigger;
            [self addSubview:b];
            [buttons addObject:b];
        }
        self.buttons = buttons;
    }
    return self;
}
/* Empty areas must pass touches through to the Metal view, where a drag moves
 * the virtual right stick; only the controls themselves consume touches. */
- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event
{
    for (UIView *v in self.subviews.reverseObjectEnumerator) {
        if (v.hidden || v.alpha < 0.01) continue;
        CGPoint p = [v convertPoint:point fromView:self];
        if ([v pointInside:p withEvent:event]) return v;
    }
    return nil;
}
- (void)layoutSubviews
{
    [super layoutSubviews];
    CGFloat w = self.bounds.size.width, h = self.bounds.size.height;
    CGFloat sx = w / 1210.0, sy = h / 834.0;
    /* Mirrors an Xbox controller held in landscape (design space 1210×834 pt):
     * triggers above bumpers on each side, View/Menu at the top centre, left
     * stick above the D-pad on the left, A/B/X/Y above the right stick on the
     * right (Y top, A bottom, X left, B right). */
    #define X2R(x, y, rw, rh) CGRectMake((x) * sx, (y) * sy, (rw) * sx, (rh) * sy)
    NSArray<X2PadButton *> *b = self.buttons;
    b[PB_LT].frame = X2R(24, 92, 120, 50);
    b[PB_LB].frame = X2R(24, 152, 120, 50);
    b[PB_RT].frame = X2R(1066, 92, 120, 50);
    b[PB_RB].frame = X2R(1066, 152, 120, 50);
    b[PB_VIEW].frame = X2R(530, 24, 60, 48);
    b[PB_MENU].frame = X2R(620, 24, 60, 48);
    self.stick.frame = X2R(44, 300, 190, 190);
    b[PB_L3].frame = X2R(244, 438, 54, 54);
    b[PB_UP].frame = X2R(168, 560, 58, 58);
    b[PB_DOWN].frame = X2R(168, 680, 58, 58);
    b[PB_LEFT].frame = X2R(108, 620, 58, 58);
    b[PB_RIGHT].frame = X2R(228, 620, 58, 58);
    b[PB_Y].frame = X2R(1030, 250, 76, 76);
    b[PB_X].frame = X2R(950, 330, 76, 76);
    b[PB_B].frame = X2R(1110, 330, 76, 76);
    b[PB_A].frame = X2R(1030, 410, 76, 76);
    self.rstick.frame = X2R(860, 560, 190, 190);
    b[PB_R3].frame = X2R(1066, 696, 54, 54);
    #undef X2R
}
@end

static void start_pad_overlay(UIView *host)
{
    X2PadOverlayView *overlay = [[X2PadOverlayView alloc] initWithFrame:host.bounds];
    overlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [host addSubview:overlay];
    g_overlay_present = 1;
    g_pad_overlay_active = YES;
    for (NSNotificationName name in @[ GCControllerDidConnectNotification, GCControllerDidDisconnectNotification ])
        [NSNotificationCenter.defaultCenter addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
                                                    usingBlock:^(NSNotification *note) {
            (void)note;
            BOOL hide = physical_pad_connected();
            overlay.hidden = hide;
            g_pad_overlay_active = !hide;
        }];
    fprintf(stderr, "x2: virtual pad overlay (Xbox layout)\n");
}

/* Hardware keyboard and mouse become Win32 raw input. GCKeyCode values are
 * HID keyboard usages; each maps to a Windows virtual key and a PS/2 set 1
 * make code (bit 8 = E0 prefix). Unmapped usages are dropped. */
static const uint16_t k_hid_keys[][2] = {
    [0x04]={'A',0x1E},{'B',0x30},{'C',0x2E},{'D',0x20},{'E',0x12},{'F',0x21},{'G',0x22},{'H',0x23},{'I',0x17},
    {'J',0x24},{'K',0x25},{'L',0x26},{'M',0x32},{'N',0x31},{'O',0x18},{'P',0x19},{'Q',0x10},{'R',0x13},{'S',0x1F},
    {'T',0x14},{'U',0x16},{'V',0x2F},{'W',0x11},{'X',0x2D},{'Y',0x15},{'Z',0x2C},
    [0x1E]={'1',0x02},{'2',0x03},{'3',0x04},{'4',0x05},{'5',0x06},{'6',0x07},{'7',0x08},{'8',0x09},{'9',0x0A},{'0',0x0B},
    [0x28]={0x0D,0x1C},{0x1B,0x01},{0x08,0x0E},{0x09,0x0F},{0x20,0x39},{0xBD,0x0C},{0xBB,0x0D},{0xDB,0x1A},{0xDD,0x1B},
    {0xDC,0x2B},[0x33]={0xBA,0x27},{0xDE,0x28},{0xC0,0x29},{0xBC,0x33},{0xBE,0x34},{0xBF,0x35},{0x14,0x3A},
    [0x3A]={0x70,0x3B},{0x71,0x3C},{0x72,0x3D},{0x73,0x3E},{0x74,0x3F},{0x75,0x40},{0x76,0x41},{0x77,0x42},{0x78,0x43},
    {0x79,0x44},{0x7A,0x57},{0x7B,0x58},
    [0x49]={0x2D,0x152},{0x24,0x147},{0x21,0x149},{0x2E,0x153},{0x23,0x14F},{0x22,0x151},{0x27,0x14D},{0x25,0x14B},
    {0x28,0x150},{0x26,0x148},
    [0xE0]={0x11,0x1D},{0x10,0x2A},{0x12,0x38},{0x5B,0x15B},{0x11,0x11D},{0x10,0x36},{0x12,0x138},{0x5C,0x15C},
};
static void key_changed(GCKeyCode code, BOOL pressed)
{
    if (code < 0 || (NSUInteger)code >= sizeof k_hid_keys / sizeof *k_hid_keys || !k_hid_keys[code][0]) return;
    uint16_t make = k_hid_keys[code][1];
    send_key(k_hid_keys[code][0], make & 0xFF, (make & 0x100) != 0, pressed);
}
static void attach_keyboard(GCKeyboard *keyboard)
{
    keyboard.keyboardInput.keyChangedHandler = ^(GCKeyboardInput *input, GCControllerButtonInput *key, GCKeyCode code, BOOL pressed) {
        (void)input; (void)key; key_changed(code, pressed);
    };
}
/* RI_MOUSE_* button transitions; the scroll axis arrives in lines. */
static void attach_mouse(GCMouse *mouse)
{
    GCMouseInput *m = mouse.mouseInput;
    m.mouseMovedHandler = ^(GCMouseInput *input, float dx, float dy) {
        (void)input; x2_win64_raw_mouse((int32_t)lrintf(dx), (int32_t)lrintf(-dy), 0, 0);
    };
    m.leftButton.pressedChangedHandler = ^(GCControllerButtonInput *b, float v, BOOL down) { (void)b; (void)v; x2_win64_raw_mouse(0, 0, down ? 0x1 : 0x2, 0); };
    m.rightButton.pressedChangedHandler = ^(GCControllerButtonInput *b, float v, BOOL down) { (void)b; (void)v; x2_win64_raw_mouse(0, 0, down ? 0x4 : 0x8, 0); };
    m.middleButton.pressedChangedHandler = ^(GCControllerButtonInput *b, float v, BOOL down) { (void)b; (void)v; x2_win64_raw_mouse(0, 0, down ? 0x10 : 0x20, 0); };
    m.scroll.yAxis.valueChangedHandler = ^(GCControllerAxisInput *axis, float v) {
        (void)axis; if (v) x2_win64_raw_mouse(0, 0, 0x400, (int16_t)lrintf(v * 120));
    };
}
static void start_keyboard_mouse(void)
{
    if (GCKeyboard.coalescedKeyboard) attach_keyboard(GCKeyboard.coalescedKeyboard);
    for (GCMouse *mouse in GCMouse.mice) attach_mouse(mouse);
    [[NSNotificationCenter defaultCenter] addObserverForName:GCKeyboardDidConnectNotification object:nil queue:nil
        usingBlock:^(NSNotification *note) { attach_keyboard(note.object); }];
    [[NSNotificationCenter defaultCenter] addObserverForName:GCMouseDidConnectNotification object:nil queue:nil
        usingBlock:^(NSNotification *note) { attach_mouse(note.object); }];
}

/* Relative mouse input needs the pointer locked to the game view. */
@interface X2ViewController : UIViewController
@end
@implementation X2ViewController
- (BOOL)prefersPointerLocked { return YES; }
/* The status bar shows only when X2_STATUS_BAR=1 (a launcher setting). */
- (BOOL)prefersStatusBarHidden { const char *v = getenv("X2_STATUS_BAR"); return !(v && !strcmp(v, "1")); }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
@end

static void start_game(UIWindow *window);

@interface X2AppDelegate : UIResponder <UIApplicationDelegate>
@property (strong, nonatomic) UIWindow *window;
@end

@implementation X2AppDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts
{
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIWindow *window = self.window;
    /* The settings screen first; the game starts once its values are in the
     * environment (x2_launcher.h). */
    x2_launcher_run(window, ^{ start_game(window); });
    return YES;
}
@end

static void start_game(UIWindow *window)
{
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    UIViewController *vc = [X2ViewController new];
    g_text = [NSMutableString new];
    g_view = [[UITextView alloc] initWithFrame:vc.view.bounds];
    g_view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    g_view.editable = NO;
    g_view.font = [UIFont monospacedSystemFontOfSize:15 weight:UIFontWeightRegular];
    /* A home-screen launch has no environment: use Metal whenever it is
     * linked; X2_GFX_BACKEND=none keeps the text log view. */
    const char *backend = getenv("X2_GFX_BACKEND");
    if (backend && strcmp(backend,"metal") && strcmp(backend,"none")) { fprintf(stderr,"x2: unknown X2_GFX_BACKEND %s\n",backend); abort(); }
    if (backend && !strcmp(backend,"metal") && !x2_metal_attach_layer) { fprintf(stderr,"x2: Metal backend is not linked\n"); abort(); }
    BOOL hasMetal = x2_metal_attach_layer && !(backend && !strcmp(backend,"none"));
    if (hasMetal) {
        X2MetalView *surface = [[X2MetalView alloc] initWithFrame:vc.view.bounds];
        surface.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        surface.contentScaleFactor = UIScreen.mainScreen.scale;
        [vc.view addSubview:surface];
        if (!x2_metal_attach_layer((__bridge void *)surface.layer)) abort();
    } else [vc.view addSubview:g_view];
    window.rootViewController = vc;
    [window makeKeyAndVisible];

    g_log = fopen([[docs stringByAppendingPathComponent:@"x2_log.txt"] fileSystemRepresentation], "w");
    if (getenv("X2_MEMORY_TRACE")) {
        /* Advisory per-process budget from the current OS; no allocation
         * stress, entitlements, or device configuration changes. */
        [NSTimer scheduledTimerWithTimeInterval:15 repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            task_vm_info_data_t info;
            mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
            if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
                size_t available = os_proc_available_memory();
                fprintf(stderr, "x2 memory: footprint=%llu available=%zu reported_limit=%llu\n",
                    (unsigned long long)info.phys_footprint, available,
                    (unsigned long long)info.phys_footprint + available);
            }
        }];
    }
    const char *audio = getenv("X2_AUDIO_BACKEND");
    /* Sound output is on whenever the mixer is linked: an app started from the
     * home screen has no environment.  X2_AUDIO_BACKEND=none turns it off. */
    if (audio && !strcmp(audio, "coreaudio") && !x2_audio_render) {
        fprintf(stderr, "x2: audio backend is not linked\n"); abort();
    }
    if (x2_audio_render && !(audio && !strcmp(audio, "none"))) start_audio();
    if (x2_win64_raw_key) start_keyboard_mouse();
    if (x2_win64_input_script_start) x2_win64_input_script_start(getenv("X2_INPUT_SCRIPT"));
    if (x2_win64_set_gamepad_source) {
        x2_win64_set_gamepad_source(read_gamepad);
        const char *pad = getenv("X2_VIRTUAL_PAD");
        if (!pad || strcmp(pad, "0")) {
            if (pad && !strcmp(pad, "gc")) start_virtual_pad();
            else start_pad_overlay(vc.view);
        }
        [NSTimer scheduledTimerWithTimeInterval:1.0 / 120 repeats:YES block:^(NSTimer *timer) { (void)timer; sample_gamepads(); }];
    }
    x2_perf_overlay_start(vc.view, docs, hasMetal, g_pad_overlay_active);
    x2_host_profile_start(docs.fileSystemRepresentation);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int rc = x2_app_entry(sink);
        char buf[64];
        snprintf(buf, sizeof buf, "x2_app_entry returned %d", rc);
    });
}

/* A home-screen launch has no environment. Documents/x2_env.txt supplies
 * KEY=VALUE lines (one per line, '#' starts a comment) for such launches;
 * variables already set by a debugger launch take precedence. */
static void load_launch_settings(void)
{
    NSString *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
    FILE *f = fopen([[docs stringByAppendingPathComponent:@"x2_env.txt"] fileSystemRepresentation], "r");
    if (!f) return;
    /* Input scripts (X2_INPUT_SCRIPT) can be several hundred steps long. */
    static char line[65536];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (line[0] == '#' || !eq || eq == line) continue;
        *eq = 0;
        setenv(line, eq + 1, 0);
    }
    fclose(f);
}

int main(int argc, char *argv[])
{
    @autoreleasepool {
        load_launch_settings();
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([X2AppDelegate class]));
    }
}

