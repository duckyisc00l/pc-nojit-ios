#import "x2_perf_overlay.h"
#include "x2_perf.h"
#include <os/proc.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <sys/resource.h>

static UIColor *perf_color(void)
{
    return [UIColor colorWithRed:.50 green:1 blue:.72 alpha:1];
}

@interface X2FrameGraph : UIView
- (void)showFrames:(const x2_perf_snapshot *)stats;
@end

@implementation X2FrameGraph {
    float _ms[X2_PERF_WINDOW], _limit;
    unsigned _count;
}
- (void)showFrames:(const x2_perf_snapshot *)stats
{
    _count = stats->count;
    memcpy(_ms, stats->frame_ms, _count * sizeof *_ms);
    _limit = fmax(33.34, stats->p95_ms * 1.25);
    [self setNeedsDisplay];
}
- (void)drawRect:(CGRect)rect
{
    CGContextRef ctx = UIGraphicsGetCurrentContext();
    CGFloat width = self.bounds.size.width, height = self.bounds.size.height - 2;
    CGFloat guide = 1 + height * (1 - 16.67 / _limit);
    CGContextSetStrokeColorWithColor(ctx, [UIColor colorWithWhite:1 alpha:.2].CGColor);
    CGContextMoveToPoint(ctx, 0, guide);
    CGContextAddLineToPoint(ctx, width, guide);
    CGContextStrokePath(ctx);
    if (!_count) return;
    CGContextSetStrokeColorWithColor(ctx, perf_color().CGColor);
    CGContextSetLineWidth(ctx, 1.25);
    CGFloat step = width / (X2_PERF_WINDOW - 1);
    for (unsigned i = 0; i < _count; ++i) {
        CGFloat x = width - (_count - 1 - i) * step;
        CGFloat y = 1 + height * (1 - fminf(1, _ms[i] / _limit));
        if (i) CGContextAddLineToPoint(ctx, x, y);
        else CGContextMoveToPoint(ctx, x, y);
    }
    CGContextStrokePath(ctx);
}
@end

@interface X2PerfOverlay : NSObject
- (instancetype)initInView:(UIView *)parent expanded:(BOOL)expanded touchPad:(BOOL)touchPad
                    change:(void (^)(enum x2_perf_mode))change;
- (void)showTitle:(NSString *)title timing:(NSString *)timing details:(NSString *)details
            graph:(const x2_perf_snapshot *)stats;
@end

@implementation X2PerfOverlay {
    UIButton *_toggle;
    UIStackView *_panel;
    UILabel *_timing, *_details;
    X2FrameGraph *_graph;
    void (^_change)(enum x2_perf_mode);
    enum x2_perf_mode _mode;
}
- (UILabel *)labelWithSize:(CGFloat)size
{
    UILabel *label = [UILabel new];
    label.font = [UIFont monospacedSystemFontOfSize:size weight:UIFontWeightMedium];
    label.textColor = [UIColor colorWithWhite:.95 alpha:1];
    label.numberOfLines = 0;
    return label;
}
- (instancetype)initInView:(UIView *)parent expanded:(BOOL)expanded touchPad:(BOOL)touchPad
                    change:(void (^)(enum x2_perf_mode))change
{
    if (!(self = [super init])) return nil;
    _change = [change copy];
    _mode = expanded ? X2_PERF_FULL : X2_PERF_FPS;
    UIColor *scrim = [UIColor colorWithWhite:.045 alpha:.88];
    _toggle = [UIButton buttonWithType:UIButtonTypeSystem];
    _toggle.translatesAutoresizingMaskIntoConstraints = NO;
    _toggle.backgroundColor = scrim;
    _toggle.layer.cornerRadius = 7;
    _toggle.titleLabel.font = [UIFont monospacedDigitSystemFontOfSize:14 weight:UIFontWeightSemibold];
    [_toggle setTitleColor:perf_color() forState:UIControlStateNormal];
    _toggle.accessibilityLabel = @"Performance monitor";
    _toggle.accessibilityHint = @"Double-tap to expand or collapse. Use the Pause Performance Sampling action to turn it off.";
    _toggle.accessibilityCustomActions = @[[[UIAccessibilityCustomAction alloc] initWithName:@"Pause Performance Sampling"
        target:self selector:@selector(accessibilityPause:)]];
    [_toggle addTarget:self action:@selector(togglePanel) forControlEvents:UIControlEventTouchUpInside];
    [_toggle addGestureRecognizer:[[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(longPress:)]];
    [parent addSubview:_toggle];

    _timing = [self labelWithSize:12];
    _graph = [X2FrameGraph new];
    _graph.backgroundColor = [UIColor colorWithWhite:1 alpha:.045];
    _graph.opaque = NO;
    _graph.isAccessibilityElement = NO;
    _details = [self labelWithSize:11];
    _panel = [[UIStackView alloc] initWithArrangedSubviews:@[_timing, _graph, _details]];
    _panel.axis = UILayoutConstraintAxisVertical;
    _panel.spacing = 6;
    _panel.layoutMargins = UIEdgeInsetsMake(10, 10, 10, 10);
    _panel.layoutMarginsRelativeArrangement = YES;
    _panel.backgroundColor = scrim;
    _panel.layer.cornerRadius = 7;
    _panel.translatesAutoresizingMaskIntoConstraints = NO;
    _panel.userInteractionEnabled = NO;
    _panel.hidden = !expanded;
    [parent addSubview:_panel];
    UILayoutGuide *safe = parent.safeAreaLayoutGuide;
    NSLayoutXAxisAnchor *panelRight = _toggle.trailingAnchor;
    if (touchPad) {
        /* Keep the expanded readings clear of the right-hand pad buttons. */
        UILayoutGuide *padSpace = [UILayoutGuide new];
        [parent addLayoutGuide:padSpace];
        [NSLayoutConstraint activateConstraints:@[
            [padSpace.leadingAnchor constraintEqualToAnchor:parent.leadingAnchor],
            [padSpace.widthAnchor constraintEqualToAnchor:parent.widthAnchor multiplier:.775],
            [padSpace.topAnchor constraintEqualToAnchor:parent.topAnchor],
            [padSpace.heightAnchor constraintEqualToConstant:0],
        ]];
        panelRight = padSpace.trailingAnchor;
    }
    NSLayoutConstraint *width = [_panel.widthAnchor constraintEqualToConstant:356];
    width.priority = UILayoutPriorityDefaultHigh;
    [NSLayoutConstraint activateConstraints:@[
        [_toggle.topAnchor constraintEqualToAnchor:safe.topAnchor constant:6],
        [_toggle.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-10],
        [_toggle.widthAnchor constraintEqualToConstant:88],
        [_toggle.heightAnchor constraintEqualToConstant:44],
        [_panel.topAnchor constraintEqualToAnchor:_toggle.bottomAnchor constant:4],
        [_panel.trailingAnchor constraintEqualToAnchor:panelRight],
        [_panel.leadingAnchor constraintGreaterThanOrEqualToAnchor:safe.leadingAnchor constant:10],
        width, [_graph.heightAnchor constraintEqualToConstant:38],
    ]];
    [_toggle setTitle:@"FPS --" forState:UIControlStateNormal];
    _toggle.accessibilityValue = expanded ? @"Expanded" : @"Collapsed";
    _timing.text = @"FRAME  Waiting for Present";
    return self;
}
- (void)setMode:(enum x2_perf_mode)mode
{
    _mode = mode;
    _panel.hidden = mode != X2_PERF_FULL;
    _toggle.accessibilityValue = mode == X2_PERF_OFF ? @"Paused" : _panel.hidden ? @"Collapsed" : @"Expanded";
    if (mode == X2_PERF_OFF) [_toggle setTitle:@"PERF" forState:UIControlStateNormal];
    else if ([_toggle.currentTitle isEqualToString:@"PERF"]) [_toggle setTitle:@"FPS --" forState:UIControlStateNormal];
    _change(mode);
}
- (void)togglePanel
{
    [self setMode:_mode == X2_PERF_FPS ? X2_PERF_FULL : X2_PERF_FPS];
}
- (void)longPress:(UILongPressGestureRecognizer *)gesture
{
    if (gesture.state == UIGestureRecognizerStateBegan) [self setMode:X2_PERF_OFF];
}
- (BOOL)accessibilityPause:(UIAccessibilityCustomAction *)action
{
    [self setMode:X2_PERF_OFF];
    return YES;
}
- (void)showTitle:(NSString *)title timing:(NSString *)timing details:(NSString *)details
            graph:(const x2_perf_snapshot *)stats
{
    if (_mode == X2_PERF_OFF) return;
    if (![_toggle.currentTitle isEqualToString:title]) [_toggle setTitle:title forState:UIControlStateNormal];
    if (_panel.hidden || !timing) return;
    _timing.text = timing;
    _details.text = details;
    [_graph showFrames:stats];
}
@end

static NSString *details_text(x2_perf_snapshot s)
{
    double mib = 1048576.0;
    return [NSString stringWithFormat:
        @"CPU %.2f cores   GPU %.1f ms/frame\n"
         "Draw %.0f   Skip %.0f   Replay %.1f ms\n"
         "Footprint %.0f MiB   Headroom %.0f MiB\n"
         "Metal %.0f MiB   Staging %.1f MiB   Queue %llu\n"
         "Lists %.1f MiB   Maps %.1f MiB   COM %zu\n"
         "Upload %.1f ms   MiB/frame  buffer / texture\n"
         "Init %.2f/%.2f  Update %.2f/%.2f\n"
         "Discard %.2f/%.2f  NoOverwrite %.2f/%.2f\n"
         "Other map %.2f/%.2f\n"
         "Commits/frame   Present %.1f   Query %.1f/%.1f\n"
         "Upload %.1f   Readback %.1f\n"
         "CPU wait ms   Drawable %.1f   Queue %.1f\n"
         "Upload %.1f   Readback %.1f",
        s.cpu_cores, s.gpu_ms, s.draws, s.skipped, s.replay_ms,
        s.footprint_bytes / mib, s.available_bytes / mib,
        s.metal_bytes / mib, s.metal_staging_bytes / mib, (unsigned long long)s.pending_buffers,
        s.memory[X2_PERF_LIST_BYTES] / mib, s.memory[X2_PERF_MAP_BYTES] / mib, s.com_interfaces, s.upload_ms,
        s.uploads_mib[X2_UPLOAD_INIT][0], s.uploads_mib[X2_UPLOAD_INIT][1],
        s.uploads_mib[X2_UPLOAD_UPDATE][0], s.uploads_mib[X2_UPLOAD_UPDATE][1],
        s.uploads_mib[X2_UPLOAD_DISCARD][0], s.uploads_mib[X2_UPLOAD_DISCARD][1],
        s.uploads_mib[X2_UPLOAD_NO_OVERWRITE][0], s.uploads_mib[X2_UPLOAD_NO_OVERWRITE][1],
        s.uploads_mib[X2_UPLOAD_OTHER_MAP][0], s.uploads_mib[X2_UPLOAD_OTHER_MAP][1],
        s.submits[X2_SYNC_PRESENT], s.submits[X2_SYNC_QUERY_END], s.submits[X2_SYNC_QUERY_READ],
        s.submits[X2_SYNC_UPLOAD], s.submits[X2_SYNC_READBACK],
        s.wait_ms[X2_SYNC_DRAWABLE], s.wait_ms[X2_SYNC_FRAME_QUEUE],
        s.wait_ms[X2_SYNC_UPLOAD], s.wait_ms[X2_SYNC_READBACK]];
}

static void sample_process(uint64_t now, uint64_t *lastTime, double *lastCPU)
{
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) return;
    struct rusage usage;
    double cores = 0;
    if (!getrusage(RUSAGE_SELF, &usage)) {
        double total = usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
            (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1e-6;
        if (*lastTime && now > *lastTime) cores = (total - *lastCPU) * 1e9 / (now - *lastTime);
        *lastCPU = total;
        *lastTime = now;
    }
    x2_perf_set_process(info.phys_footprint, os_proc_available_memory(), cores);
    x2_perf_set_thermal((int)[NSProcessInfo processInfo].thermalState);
}

@interface X2PerfMonitor : NSObject
- (instancetype)initInView:(UIView *)view show:(BOOL)show expanded:(BOOL)expanded touchPad:(BOOL)touchPad record:(BOOL)record;
@end

@implementation X2PerfMonitor {
    NSCondition *_state;
    X2PerfOverlay *_overlay;
    enum x2_perf_mode _requested, _effective;
    BOOL _record, _background;
    unsigned _revision;
    _Atomic BOOL _updateQueued;
}
- (void)updateMode
{
    _effective = _background ? X2_PERF_OFF : _record ? X2_PERF_FULL : _requested;
    x2_perf_set_mode(_effective);
    ++_revision;
    [_state signal];
}
- (void)setOverlayMode:(enum x2_perf_mode)mode
{
    [_state lock];
    _requested = mode;
    [self updateMode];
    [_state unlock];
}
- (void)backgroundChanged:(NSNotification *)note
{
    [_state lock];
    _background = [note.name isEqualToString:UIApplicationDidEnterBackgroundNotification];
    [self updateMode];
    [_state unlock];
}
- (instancetype)initInView:(UIView *)view show:(BOOL)show expanded:(BOOL)expanded touchPad:(BOOL)touchPad record:(BOOL)record
{
    if (!(self = [super init])) return nil;
    _state = [NSCondition new];
    _record = record;
    _requested = show ? expanded ? X2_PERF_FULL : X2_PERF_FPS : X2_PERF_OFF;
    if (show) {
        __weak X2PerfMonitor *monitor = self;
        _overlay = [[X2PerfOverlay alloc] initInView:view expanded:expanded touchPad:touchPad
            change:^(enum x2_perf_mode mode) { [monitor setOverlayMode:mode]; }];
    }
    [self updateMode];
    NSNotificationCenter *events = NSNotificationCenter.defaultCenter;
    [events addObserver:self selector:@selector(backgroundChanged:) name:UIApplicationDidEnterBackgroundNotification object:nil];
    [events addObserver:self selector:@selector(backgroundChanged:) name:UIApplicationWillEnterForegroundNotification object:nil];
    NSThread *thread = [[NSThread alloc] initWithTarget:self selector:@selector(monitorMain:) object:nil];
    thread.name = @"X2 Performance Monitor";
    thread.qualityOfService = NSQualityOfServiceUtility;
    [thread start];
    return self;
}
- (void)publish:(enum x2_perf_mode)mode revision:(unsigned)revision
{
    if (atomic_exchange_explicit(&_updateQueued, YES, memory_order_relaxed)) return;
    x2_perf_snapshot s = {0};
    double fps;
    uint64_t last;
    if (mode == X2_PERF_FULL) {
        x2_perf_read(&s);
        fps = s.fps;
        last = s.last_present_ns;
    } else fps = x2_perf_read_fps(&last);
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    BOOL active = fps > 0 && now - last < UINT64_C(2000000000);
    NSString *title = active ? [NSString stringWithFormat:@"%.1f FPS", fps] : @"FPS --";
    NSString *timing = nil, *details = nil;
    if (mode == X2_PERF_FULL) {
        timing = active ? [NSString stringWithFormat:@"FRAME  P50 %.1f ms  P95 %.1f ms  (%u)", s.p50_ms, s.p95_ms, s.count]
                        : @"FRAME  Waiting for Present";
        details = details_text(s);
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->_revision == revision) [self->_overlay showTitle:title timing:timing details:details graph:&s];
        atomic_store_explicit(&self->_updateQueued, NO, memory_order_relaxed);
    });
}
- (void)monitorMain:(id)unused
{
    uint64_t lastTime = 0, nextProcess = 0;
    double lastCPU = 0;
    for (;;) @autoreleasepool {
        [_state lock];
        if (_effective == X2_PERF_OFF) {
            [_state unlock];
            if (_record) x2_perf_drain_capture();
            [_state lock];
            while (_effective == X2_PERF_OFF) [_state wait];
            lastTime = nextProcess = 0;
        }
        enum x2_perf_mode mode = _effective, visible = _requested;
        unsigned revision = _revision;
        [_state unlock];

        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (mode == X2_PERF_FULL && now >= nextProcess) {
            sample_process(now, &lastTime, &lastCPU);
            nextProcess = now + UINT64_C(1000000000);
        } else if (mode == X2_PERF_FPS) lastTime = nextProcess = 0;
        if (_record) x2_perf_drain_capture();
        if (visible != X2_PERF_OFF) [self publish:visible revision:revision];

        [_state lock];
        if (revision == _revision)
            [_state waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:visible == X2_PERF_FULL ? .25 : .5]];
        [_state unlock];
    }
}
@end

void x2_perf_overlay_start(UIView *view, NSString *documents, BOOL hasMetal, BOOL touchPad)
{
    const char *setting = getenv("X2_PERF_OVERLAY"), *capture = getenv("X2_PERF_CAPTURE");
    BOOL show = hasMetal && (!setting || strcmp(setting, "0"));
    BOOL record = capture && !strcmp(capture, "1");
    if (record && !x2_perf_capture([documents stringByAppendingPathComponent:@"x2_perf.csv"].fileSystemRepresentation)) {
        perror("x2_perf.csv");
        record = NO;
    }
    if (!show && !record) return;
    (void)[[X2PerfMonitor alloc] initInView:view show:show expanded:setting && !strcmp(setting, "1")
                                   touchPad:touchPad record:record];
}

