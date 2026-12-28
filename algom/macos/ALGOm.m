#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <IOKit/IOKitLib.h>
#import <CommonCrypto/CommonDigest.h>
#import <libproc.h>
#import <ifaddrs.h>
#import <net/if.h>
#import <signal.h>

// Live CoreGraphics Sparkline Plot (GPU & Network)
@interface AlgoSparklineView : NSView
@property (nonatomic, strong) NSMutableArray<NSNumber *> *samples;
@property (nonatomic, strong) NSColor *strokeColor;
@property (nonatomic, assign) double maxScale;
@property (nonatomic, assign) BOOL autoScale;
- (void)pushSample:(double)value;
@end

@implementation AlgoSparklineView
- (instancetype)initWithFrame:(NSRect)frame strokeColor:(NSColor *)color maxScale:(double)maxScale autoScale:(BOOL)autoScale {
    self = [super initWithFrame:frame];
    if (self) {
        _samples = [NSMutableArray array];
        for (int i = 0; i < 32; i++) [_samples addObject:@(0.0)];
        _strokeColor = color;
        _maxScale = MAX(1.0, maxScale);
        _autoScale = autoScale;
    }
    return self;
}
- (void)pushSample:(double)value {
    if (self.samples.count >= 32) [self.samples removeObjectAtIndex:0];
    [self.samples addObject:@(MAX(0.0, value))];
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    [super drawRect:dirtyRect];
    NSRect b = self.bounds;
    CGFloat w = b.size.width;
    CGFloat h = b.size.height;
    if (w <= 4 || h <= 4 || self.samples.count < 2) return;

    // Subtle baseline + mid grid line
    [[self.strokeColor colorWithAlphaComponent:0.14] setStroke];
    NSBezierPath *grid = [NSBezierPath bezierPath];
    grid.lineWidth = 0.75;
    [grid moveToPoint:NSMakePoint(0, 1)];
    [grid lineToPoint:NSMakePoint(w, 1)];
    [grid moveToPoint:NSMakePoint(0, floor(h * 0.5) + 0.5)];
    [grid lineToPoint:NSMakePoint(w, floor(h * 0.5) + 0.5)];
    [grid stroke];

    double peak = self.maxScale;
    if (self.autoScale) {
        double obs = 10.0;
        for (NSNumber *n in self.samples) {
            if (n.doubleValue > obs) obs = n.doubleValue;
        }
        peak = obs * 1.15;
    }

    NSBezierPath *line = [NSBezierPath bezierPath];
    NSBezierPath *fill = [NSBezierPath bezierPath];
    line.lineWidth = 1.8;
    line.lineJoinStyle = NSLineJoinStyleRound;
    line.lineCapStyle = NSLineCapStyleRound;

    NSUInteger count = self.samples.count;
    CGFloat stepX = w / (CGFloat)(count - 1);
    for (NSUInteger i = 0; i < count; i++) {
        double v = MIN(peak, self.samples[i].doubleValue);
        CGFloat x = (CGFloat)i * stepX;
        CGFloat y = 2.0 + (CGFloat)(v / peak) * (h - 5.0);
        if (i == 0) {
            [line moveToPoint:NSMakePoint(x, y)];
            [fill moveToPoint:NSMakePoint(x, 1.0)];
            [fill lineToPoint:NSMakePoint(x, y)];
        } else {
            [line lineToPoint:NSMakePoint(x, y)];
            [fill lineToPoint:NSMakePoint(x, y)];
        }
    }
    [fill lineToPoint:NSMakePoint(w, 1.0)];
    [fill closePath];

    [[self.strokeColor colorWithAlphaComponent:0.16] setFill];
    [fill fill];
    [self.strokeColor setStroke];
    [line stroke];
}
@end

// Segmented Context Window Utilization Bar (Input Blue + Output Emerald)
@interface AlgoContextBarView : NSView
@property (nonatomic, assign) double promptRatio;
@property (nonatomic, assign) double genRatio;
@end

@implementation AlgoContextBarView
- (void)drawRect:(NSRect)dirtyRect {
    [super drawRect:dirtyRect];
    NSRect b = self.bounds;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:3.5 yRadius:3.5];
    [[NSColor colorWithSRGBRed:226.0/255.0 green:236.0/255.0 blue:248.0/255.0 alpha:1.0] setFill];
    [bg fill];

    CGFloat pW = (CGFloat)MIN(1.0, MAX(0.0, self.promptRatio)) * b.size.width;
    CGFloat gW = (CGFloat)MIN(1.0 - MIN(1.0, MAX(0.0, self.promptRatio)), MAX(0.0, self.genRatio)) * b.size.width;
    if (pW > 0.5) {
        NSRect pRect = NSMakeRect(0, 0, pW, b.size.height);
        [[NSColor colorWithSRGBRed:5.0/255.0 green:108.0/255.0 blue:184.0/255.0 alpha:1.0] setFill];
        [[NSBezierPath bezierPathWithRoundedRect:pRect xRadius:3.5 yRadius:3.5] fill];
    }
    if (gW > 0.5) {
        NSRect gRect = NSMakeRect(pW, 0, gW, b.size.height);
        [[NSColor colorWithSRGBRed:21.0/255.0 green:128.0/255.0 blue:61.0/255.0 alpha:1.0] setFill];
        [[NSBezierPath bezierPathWithRoundedRect:gRect xRadius:3.5 yRadius:3.5] fill];
    }
}
@end

// Stacked Agentic Token Map Plot (last 16 turns: Prompt Blue + Output Emerald)
@interface AlgoTokenMapView : NSView
@property (nonatomic, strong) NSArray<NSDictionary *> *turns;
@end

@implementation AlgoTokenMapView
- (void)drawRect:(NSRect)dirtyRect {
    [super drawRect:dirtyRect];
    NSRect b = self.bounds;
    CGFloat w = b.size.width;
    CGFloat h = b.size.height;

    // Baseline
    [[NSColor colorWithSRGBRed:207.0/255.0 green:226.0/255.0 blue:248.0/255.0 alpha:1.0] setStroke];
    NSBezierPath *base = [NSBezierPath bezierPath];
    base.lineWidth = 1.0;
    [base moveToPoint:NSMakePoint(0, 1)];
    [base lineToPoint:NSMakePoint(w, 1)];
    [base stroke];

    NSUInteger slots = 16;
    CGFloat gap = 4.0;
    CGFloat barW = MAX(6.0, (w - gap * (slots - 1)) / (CGFloat)slots);
    double maxTotal = 256.0;
    for (NSDictionary *t in self.turns) {
        double tot = [t[@"prompt_tokens"] doubleValue] + [t[@"gen_tokens"] doubleValue];
        if (tot > maxTotal) maxTotal = tot;
    }

    NSUInteger count = self.turns.count;
    for (NSUInteger i = 0; i < slots; i++) {
        CGFloat x = (CGFloat)i * (barW + gap);
        NSBezierPath *slotBg = [NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x, 2, barW, h - 4) xRadius:3 yRadius:3];
        [[NSColor colorWithSRGBRed:236.0/255.0 green:244.0/255.0 blue:253.0/255.0 alpha:1.0] setFill];
        [slotBg fill];

        NSInteger idx = (NSInteger)i - (NSInteger)(slots - MIN(slots, count));
        if (idx >= 0 && (NSUInteger)idx < count) {
            NSDictionary *turn = self.turns[(NSUInteger)idx];
            double pTok = [turn[@"prompt_tokens"] doubleValue];
            double gTok = [turn[@"gen_tokens"] doubleValue];
            CGFloat pH = (CGFloat)(pTok / maxTotal) * (h - 5.0);
            CGFloat gH = (CGFloat)(gTok / maxTotal) * (h - 5.0);
            if (pH > 1.0) {
                [[NSColor colorWithSRGBRed:5.0/255.0 green:108.0/255.0 blue:184.0/255.0 alpha:0.9] setFill];
                [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x, 2, barW, pH) xRadius:2 yRadius:2] fill];
            }
            if (gH > 1.0) {
                [[NSColor colorWithSRGBRed:21.0/255.0 green:128.0/255.0 blue:61.0/255.0 alpha:0.92] setFill];
                [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(x, 2 + pH, barW, gH) xRadius:2 yRadius:2] fill];
            }
        }
    }
}
@end

static NSString * const QwenModelName = @"qwen2.5-coder-1.5b-instruct-q4_k_m.gguf";
static NSString * const QwenModelURL = @"https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B-Instruct-GGUF/resolve/main/qwen2.5-coder-1.5b-instruct-q4_k_m.gguf";
static NSString * const Lfm3ModelName = @"LFM3-1.7B-QAD-Q4_0.gguf";
static NSString * const Lfm3ModelURL = @"https://huggingface.co/LiquidAI/LFM3-1.7B-GGUF/resolve/main/LFM3-1.7B-QAD-Q4_0.gguf";
static NSString * const Lfm3ModelSHA = @"43a7d09a0e9cba91b63eb7052488b9564569bddfd65754d2e426465e572a7452";
static NSString * const AlgoNWebURL = @"https://algoskills.in/algo-n";

@interface Controller : NSObject <NSApplicationDelegate, NSWindowDelegate, NSURLSessionDownloadDelegate>
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) NSPopUpButton *modelSelector;
@property (nonatomic, strong) NSTextField *status;
@property (nonatomic, strong) NSTextField *detail;
@property (nonatomic, strong) NSProgressIndicator *progress;
@property (nonatomic, strong) NSTextField *ramValue;
@property (nonatomic, strong) NSTextField *cpuValue;
@property (nonatomic, strong) NSTextField *gpuValue;
@property (nonatomic, strong) NSTextField *gpuSub;
@property (nonatomic, strong) AlgoSparklineView *gpuPlot;
@property (nonatomic, strong) NSTextField *netValue;
@property (nonatomic, strong) NSTextField *netSub;
@property (nonatomic, strong) AlgoSparklineView *netPlot;
@property (nonatomic, strong) NSTextField *tokenSpeedLabel;
@property (nonatomic, strong) NSTextField *tokenCountsLabel;
@property (nonatomic, strong) NSTextField *contextLabel;
@property (nonatomic, strong) AlgoContextBarView *contextBar;
@property (nonatomic, strong) AlgoTokenMapView *tokenMapView;
@property (nonatomic, strong) NSButton *startButton;
@property (nonatomic, strong) NSButton *stopButton;
@property (nonatomic, strong) NSTask *server;
@property (nonatomic, strong) NSURLSession *session;
@property (nonatomic, strong) NSTimer *syncTimer;
@property (nonatomic, strong) NSTimer *metricsTimer;
@property pid_t externalServerPid;
@property BOOL modelReady;
@property BOOL downloading;
@property BOOL stoppingServer;
@property uint64_t lastCpuTimeNs;
@property NSTimeInterval lastMetricsTime;
@property uint64_t lastLoopbackBytes;
@property int64_t lastDownloadBytes;
@property NSTimeInterval lastDownloadTime;
@property double currentDownloadBytesPerSec;
@end

@implementation Controller

- (BOOL)isLfm3Selected { return !self.modelSelector || self.modelSelector.indexOfSelectedItem == 0; }
- (NSString *)selectedModelTag { return [self isLfm3Selected] ? @"lfm3" : @"qwen2.5-coder:1.5b"; }
- (NSString *)selectedModelName { return [self isLfm3Selected] ? Lfm3ModelName : QwenModelName; }
- (NSString *)selectedModelURL { return [self isLfm3Selected] ? Lfm3ModelURL : QwenModelURL; }
- (NSString *)selectedModelLabel { return [self isLfm3Selected] ? @"Liquid AI LFM3 1.7B" : @"Qwen 2.5 Coder 1.5B"; }
- (NSString *)modelDirectory { return [NSHomeDirectory() stringByAppendingPathComponent:@".nanos/models"]; }
- (NSString *)modelPath { return [[self modelDirectory] stringByAppendingPathComponent:[self selectedModelName]]; }

// ALGO Brand Palette
- (NSColor *)algoBlue { return [NSColor colorWithSRGBRed:5.0/255.0 green:108.0/255.0 blue:184.0/255.0 alpha:1.0]; }
- (NSColor *)algoInk { return [NSColor colorWithSRGBRed:18.0/255.0 green:19.0/255.0 blue:23.0/255.0 alpha:1.0]; }
- (NSColor *)algoSlate { return [NSColor colorWithSRGBRed:71.0/255.0 green:85.0/255.0 blue:105.0/255.0 alpha:1.0]; }
- (NSColor *)algoMuted { return [NSColor colorWithSRGBRed:100.0/255.0 green:116.0/255.0 blue:139.0/255.0 alpha:1.0]; }
- (NSColor *)algoBorder { return [NSColor colorWithSRGBRed:216.0/255.0 green:230.0/255.0 blue:246.0/255.0 alpha:1.0]; }
- (NSColor *)algoTileBg { return [NSColor colorWithSRGBRed:242.0/255.0 green:248.0/255.0 blue:255.0/255.0 alpha:1.0]; }
- (NSColor *)algoTileBorder { return [NSColor colorWithSRGBRed:207.0/255.0 green:226.0/255.0 blue:248.0/255.0 alpha:1.0]; }

- (pid_t)activeEnginePid {
    if (self.server && self.server.isRunning) {
        return self.server.processIdentifier;
    }
    if (self.externalServerPid > 0 && kill(self.externalServerPid, 0) == 0) {
        return self.externalServerPid;
    }
    return 0;
}

- (BOOL)isEngineRunning {
    return [self activeEnginePid] > 0;
}

- (pid_t)findRunningBridgePid {
    int count = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (count <= 0) return 0;
    pid_t *pids = (pid_t *)calloc((size_t)count + 16, sizeof(pid_t));
    if (!pids) return 0;
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)((count + 16) * (int)sizeof(pid_t)));
    int n = bytes / (int)sizeof(pid_t);
    pid_t found = 0;
    char nameBuf[256];
    for (int i = 0; i < n; i++) {
        if (pids[i] <= 0) continue;
        memset(nameBuf, 0, sizeof(nameBuf));
        if (proc_name(pids[i], nameBuf, sizeof(nameBuf)) > 0) {
            if (strcmp(nameBuf, "algo-nanos-bridge") == 0) {
                found = pids[i];
                break;
            }
        }
    }
    free(pids);
    return found;
}

- (NSView *)makeCardWithFrame:(NSRect)frame {
    NSView *card = [[NSView alloc] initWithFrame:frame];
    card.wantsLayer = YES;
    card.layer.cornerRadius = 10.0;
    card.layer.borderWidth = 1.0;
    card.layer.backgroundColor = [NSColor whiteColor].CGColor;
    card.layer.borderColor = [self algoBorder].CGColor;
    [self.window.contentView addSubview:card];
    return card;
}

- (NSView *)makeMetricTileIn:(NSView *)parent frame:(NSRect)frame title:(NSString *)title valueOut:(NSTextField **)valueOut subOut:(NSTextField **)subOut {
    NSView *tile = [[NSView alloc] initWithFrame:frame];
    tile.wantsLayer = YES;
    tile.layer.cornerRadius = 10.0;
    tile.layer.borderWidth = 1.0;
    tile.layer.backgroundColor = [self algoTileBg].CGColor;
    tile.layer.borderColor = [self algoTileBorder].CGColor;

    NSTextField *heading = [NSTextField labelWithString:title];
    heading.frame = NSMakeRect(11, frame.size.height - 20, frame.size.width - 22, 13);
    heading.font = [NSFont systemFontOfSize:9.5 weight:NSFontWeightBold];
    heading.textColor = [self algoBlue];
    [tile addSubview:heading];

    NSTextField *val = [NSTextField labelWithString:@"--"];
    val.frame = NSMakeRect(11, 21, frame.size.width - 22, 22);
    val.font = [NSFont monospacedDigitSystemFontOfSize:15.5 weight:NSFontWeightBold];
    val.textColor = [self algoInk];
    [tile addSubview:val];

    NSTextField *sub = [NSTextField labelWithString:@""];
    sub.frame = NSMakeRect(11, 6, frame.size.width - 22, 14);
    sub.font = [NSFont systemFontOfSize:10.5 weight:NSFontWeightMedium];
    sub.textColor = [self algoMuted];
    [tile addSubview:sub];

    [parent addSubview:tile];
    if (valueOut) *valueOut = val;
    if (subOut) *subOut = sub;
    return tile;
}

- (NSTextField *)makeLabelIn:(NSView *)parent text:(NSString *)text frame:(NSRect)frame size:(CGFloat)size weight:(NSFontWeight)weight color:(NSColor *)color {
    NSTextField *field = [NSTextField labelWithString:text];
    field.frame = frame;
    field.font = [NSFont systemFontOfSize:size weight:weight];
    field.textColor = color ?: [self algoInk];
    [parent addSubview:field];
    return field;
}

- (NSButton *)makeButton:(NSString *)title frame:(NSRect)frame action:(SEL)action primary:(BOOL)primary {
    NSButton *button = [NSButton buttonWithTitle:title target:self action:action];
    button.frame = frame;
    button.bezelStyle = NSBezelStyleRounded;
    button.controlSize = NSControlSizeLarge;
    if (primary) {
        button.bezelColor = [self algoBlue];
    }
    [self.window.contentView addSubview:button];
    return button;
}

- (void)refreshStatusBadge {
    // Clean minimal UI: no status pill badge; status is shown directly in typography.
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 504)
                                              styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskFullSizeContentView)
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"";
    self.window.titlebarAppearsTransparent = YES;
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
    self.window.delegate = self;
    [self.window center];

    NSView *content = self.window.contentView;
    content.wantsLayer = YES;
    content.layer.backgroundColor = [NSColor colorWithSRGBRed:248.0/255.0 green:250.0/255.0 blue:253.0/255.0 alpha:1.0].CGColor;

    // Subtle ALGO Sky-to-White Top Gradient
    NSView *skyBanner = [[NSView alloc] initWithFrame:NSMakeRect(0, 404, 560, 100)];
    skyBanner.wantsLayer = YES;
    CAGradientLayer *grad = [CAGradientLayer layer];
    grad.frame = skyBanner.bounds;
    grad.colors = @[
        (id)[NSColor colorWithSRGBRed:248.0/255.0 green:250.0/255.0 blue:253.0/255.0 alpha:1.0].CGColor,
        (id)[NSColor colorWithSRGBRed:232.0/255.0 green:243.0/255.0 blue:255.0/255.0 alpha:1.0].CGColor,
        (id)[NSColor colorWithSRGBRed:204.0/255.0 green:228.0/255.0 blue:255.0/255.0 alpha:1.0].CGColor
    ];
    grad.locations = @[@0.0, @0.6, @1.0];
    grad.startPoint = CGPointMake(0.5, 0.0);
    grad.endPoint = CGPointMake(0.5, 1.0);
    [skyBanner.layer addSublayer:grad];
    [content addSubview:skyBanner];

    // Clean Header: Logo + ALGO(m) + Compact Start / Stop buttons (zero pill badges)
    NSImage *logo = [NSImage imageNamed:@"ALGOm"];
    if (logo) {
        NSImageView *logoView = [[NSImageView alloc] initWithFrame:NSMakeRect(22, 424, 38, 38)];
        logoView.image = logo;
        logoView.imageScaling = NSImageScaleProportionallyUpOrDown;
        [content addSubview:logoView];
    }

    [self makeLabelIn:content
                 text:@"ALGO(m)"
                frame:NSMakeRect(logo ? 70 : 22, 442, 200, 24)
                 size:19
               weight:NSFontWeightBold
                color:[self algoInk]];

    self.status = [self makeLabelIn:content
                               text:@"Checking local model..."
                              frame:NSMakeRect(logo ? 70 : 22, 424, 280, 16)
                               size:12
                             weight:NSFontWeightMedium
                              color:[self algoSlate]];

    self.startButton = [self makeButton:@"Start" frame:NSMakeRect(376, 428, 78, 30) action:@selector(primaryAction:) primary:YES];
    self.startButton.controlSize = NSControlSizeRegular;
    self.stopButton = [self makeButton:@"Stop" frame:NSMakeRect(460, 428, 78, 30) action:@selector(stopServer:) primary:NO];
    self.stopButton.controlSize = NSControlSizeRegular;

    // Inline Model Selector Row (clean native macOS bar)
    [self makeLabelIn:content text:@"Model" frame:NSMakeRect(22, 384, 52, 18) size:12 weight:NSFontWeightMedium color:[self algoSlate]];
    self.modelSelector = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(76, 379, 462, 26) pullsDown:NO];
    [self.modelSelector addItemsWithTitles:@[
        @"Liquid AI LFM3 1.7B — Fast & Recommended",
        @"Qwen 2.5 Coder 1.5B"
    ]];
    self.modelSelector.target = self;
    self.modelSelector.action = @selector(modelChanged:);
    [content addSubview:self.modelSelector];

    self.detail = [self makeLabelIn:content
                               text:@"Private on-device AI — zero cloud calls."
                              frame:NSMakeRect(22, 355, 320, 16)
                               size:11.5
                             weight:NSFontWeightRegular
                              color:[self algoMuted]];

    self.ramValue = [self makeLabelIn:content
                                 text:@"RAM 0 MB"
                                frame:NSMakeRect(350, 355, 100, 16)
                                 size:11
                               weight:NSFontWeightSemibold
                                color:[self algoSlate]];
    self.ramValue.alignment = NSTextAlignmentRight;

    self.cpuValue = [self makeLabelIn:content
                                 text:@"CPU 0.0%"
                                frame:NSMakeRect(454, 355, 84, 16)
                                 size:11
                               weight:NSFontWeightSemibold
                                color:[self algoBlue]];
    self.cpuValue.alignment = NSTextAlignmentRight;

    self.progress = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(22, 344, 516, 6)];
    self.progress.indeterminate = NO;
    self.progress.minValue = 0;
    self.progress.maxValue = 100;
    self.progress.hidden = YES;
    [content addSubview:self.progress];

    // Hardware Plots: GPU + Network side-by-side
    NSColor *emerald = [NSColor colorWithSRGBRed:21.0/255.0 green:128.0/255.0 blue:61.0/255.0 alpha:1.0];

    NSView *gpuCard = [self makeCardWithFrame:NSMakeRect(22, 198, 252, 138)];
    [self makeLabelIn:gpuCard text:@"GPU" frame:NSMakeRect(12, 114, 110, 14) size:10.5 weight:NSFontWeightSemibold color:[self algoBlue]];
    self.gpuValue = [self makeLabelIn:gpuCard text:@"0%" frame:NSMakeRect(140, 110, 100, 18) size:15 weight:NSFontWeightBold color:[self algoInk]];
    self.gpuValue.alignment = NSTextAlignmentRight;
    self.gpuSub = [self makeLabelIn:gpuCard text:@"Apple Silicon Metal" frame:NSMakeRect(12, 95, 228, 14) size:10.5 weight:NSFontWeightRegular color:[self algoMuted]];
    self.gpuPlot = [[AlgoSparklineView alloc] initWithFrame:NSMakeRect(12, 10, 228, 78) strokeColor:[self algoBlue] maxScale:100.0 autoScale:NO];
    [gpuCard addSubview:self.gpuPlot];

    NSView *netCard = [self makeCardWithFrame:NSMakeRect(286, 198, 252, 138)];
    [self makeLabelIn:netCard text:@"Network" frame:NSMakeRect(12, 114, 110, 14) size:10.5 weight:NSFontWeightSemibold color:emerald];
    self.netValue = [self makeLabelIn:netCard text:@"0 KB/s" frame:NSMakeRect(140, 110, 100, 18) size:15 weight:NSFontWeightBold color:[self algoInk]];
    self.netValue.alignment = NSTextAlignmentRight;
    self.netSub = [self makeLabelIn:netCard text:@"0 KB/s internet" frame:NSMakeRect(12, 95, 228, 14) size:10.5 weight:NSFontWeightRegular color:[self algoMuted]];
    self.netPlot = [[AlgoSparklineView alloc] initWithFrame:NSMakeRect(12, 10, 228, 78) strokeColor:emerald maxScale:64.0 autoScale:YES];
    [netCard addSubview:self.netPlot];

    // Token Usage & Agent Token Map Card
    NSView *tokenCard = [self makeCardWithFrame:NSMakeRect(22, 42, 516, 144)];
    [self makeLabelIn:tokenCard text:@"Token Usage & Map" frame:NSMakeRect(14, 118, 200, 15) size:11 weight:NSFontWeightSemibold color:[self algoInk]];
    self.tokenSpeedLabel = [self makeLabelIn:tokenCard text:@"0.0 tok/s" frame:NSMakeRect(380, 116, 122, 16) size:12.5 weight:NSFontWeightBold color:emerald];
    self.tokenSpeedLabel.alignment = NSTextAlignmentRight;

    self.tokenCountsLabel = [self makeLabelIn:tokenCard text:@"Prompt: 0  ·  Generated: 0  ·  Turns: 0" frame:NSMakeRect(14, 96, 330, 15) size:11 weight:NSFontWeightMedium color:[self algoSlate]];
    self.contextLabel = [self makeLabelIn:tokenCard text:@"0 / 4,096 ctx" frame:NSMakeRect(350, 96, 152, 15) size:11 weight:NSFontWeightMedium color:[self algoMuted]];
    self.contextLabel.alignment = NSTextAlignmentRight;

    self.contextBar = [[AlgoContextBarView alloc] initWithFrame:NSMakeRect(14, 80, 488, 7)];
    [tokenCard addSubview:self.contextBar];

    self.tokenMapView = [[AlgoTokenMapView alloc] initWithFrame:NSMakeRect(14, 12, 488, 58)];
    self.tokenMapView.turns = @[];
    [tokenCard addSubview:self.tokenMapView];

    // Minimal Footer
    [self makeLabelIn:content
                 text:@"127.0.0.1:11435  ·  On-device inference"
                frame:NSMakeRect(22, 14, 516, 16)
                 size:10.5
               weight:NSFontWeightMedium
                color:[self algoMuted]];

    self.lastMetricsTime = [NSDate timeIntervalSinceReferenceDate];
    self.lastLoopbackBytes = [self readLoopbackBytes];
    self.externalServerPid = [self findRunningBridgePid];

    [self updateButtons];
    [self refreshMetrics];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    if (self.externalServerPid > 0) {
        self.modelReady = YES;
        self.status.stringValue = @"ALGO(m) is running";
        self.detail.stringValue = [NSString stringWithFormat:@"Using %@ · Open ALGO(n) in your browser to begin.", [self selectedModelLabel]];
        [self updateButtons];
        [self refreshMetrics];
    } else {
        [self checkModel];
    }

    self.syncTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 target:self selector:@selector(syncActiveModelFromBridge) userInfo:nil repeats:YES];
    self.metricsTimer = [NSTimer scheduledTimerWithTimeInterval:1.5 target:self selector:@selector(refreshMetrics) userInfo:nil repeats:YES];
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender { return YES; }

- (void)applicationWillTerminate:(NSNotification *)notification {
    [self.syncTimer invalidate];
    [self.metricsTimer invalidate];
    [self.session invalidateAndCancel];
    if (self.server.isRunning) [self.server terminate];
}

- (void)primaryAction:(id)sender {
    if (self.modelReady) {
        [self startServer:sender];
    } else {
        [self downloadModel:sender];
    }
}

- (uint64_t)readLoopbackBytes {
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) != 0 || !ifaddr) return 0;
    uint64_t total = 0;
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_data) continue;
        if (strcmp(ifa->ifa_name, "lo0") == 0 && ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_LINK) {
            struct if_data *data = (struct if_data *)ifa->ifa_data;
            total += (uint64_t)data->ifi_ibytes + (uint64_t)data->ifi_obytes;
        }
    }
    freeifaddrs(ifaddr);
    return total;
}

- (NSString *)formatBytes:(uint64_t)bytes {
    if (bytes >= (uint64_t)1024 * 1024 * 1024) {
        return [NSString stringWithFormat:@"%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0)];
    }
    if (bytes >= (uint64_t)1024 * 1024) {
        return [NSString stringWithFormat:@"%.0f MB", (double)bytes / (1024.0 * 1024.0)];
    }
    if (bytes >= 1024) {
        return [NSString stringWithFormat:@"%.0f KB", (double)bytes / 1024.0];
    }
    return @"0 MB";
}

- (NSString *)formatRate:(double)bytesPerSec {
    if (bytesPerSec >= 1024.0 * 1024.0) {
        return [NSString stringWithFormat:@"%.1f MB/s", bytesPerSec / (1024.0 * 1024.0)];
    }
    if (bytesPerSec >= 1024.0) {
        return [NSString stringWithFormat:@"%.0f KB/s", bytesPerSec / 1024.0];
    }
    return @"0 KB/s";
}

- (double)readGpuUtilizationPercent {
    double util = 0.0;
    io_iterator_t iter = 0;
    CFMutableDictionaryRef matching = IOServiceMatching("IOAccelerator");
    if (!matching) return 0.0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) == KERN_SUCCESS) {
        io_object_t service;
        while ((service = IOIteratorNext(iter)) != 0) {
            CFMutableDictionaryRef props = NULL;
            if (IORegistryEntryCreateCFProperties(service, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
                NSDictionary *dict = (__bridge NSDictionary *)props;
                NSDictionary *perf = dict[@"PerformanceStatistics"];
                if ([perf isKindOfClass:[NSDictionary class]]) {
                    NSNumber *dev = perf[@"Device Utilization %"] ?: perf[@"Renderer Utilization %"];
                    if ([dev isKindOfClass:[NSNumber class]] && dev.doubleValue > util) {
                        util = dev.doubleValue;
                    }
                }
                CFRelease(props);
            }
            IOObjectRelease(service);
        }
        IOObjectRelease(iter);
    }
    return MIN(100.0, MAX(0.0, util));
}

- (void)fetchTokenMetrics {
    if (![self isEngineRunning]) return;
    NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:11435/api/metrics"]];
    req.timeoutInterval = 1.0;
    [[NSURLSession.sharedSession dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        if (error || !data) return;
        NSDictionary *json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if (![json isKindOfClass:[NSDictionary class]]) return;
        long long totalPrompt = [json[@"total_prompt_tokens"] longLongValue];
        long long totalGen = [json[@"total_gen_tokens"] longLongValue];
        long long lastPrompt = [json[@"last_prompt_tokens"] longLongValue];
        long long lastGen = [json[@"last_gen_tokens"] longLongValue];
        long long turnsCount = [json[@"requests_count"] longLongValue];
        long long ctxWin = MAX(1LL, [json[@"context_window"] longLongValue]);
        double tps = [json[@"last_tok_per_sec"] doubleValue];
        NSArray *recent = [json[@"recent_turns"] isKindOfClass:[NSArray class]] ? json[@"recent_turns"] : @[];
        dispatch_async(dispatch_get_main_queue(), ^{
            self.tokenSpeedLabel.stringValue = [NSString stringWithFormat:@"%.1f tok/s", tps];
            self.tokenCountsLabel.stringValue = [NSString stringWithFormat:@"Prompt: %lld  ·  Generated: %lld  ·  Turns: %lld", totalPrompt, totalGen, turnsCount];
            self.contextLabel.stringValue = [NSString stringWithFormat:@"%lld / %lld ctx", lastPrompt + lastGen, ctxWin];
            self.contextBar.promptRatio = (double)lastPrompt / (double)ctxWin;
            self.contextBar.genRatio = (double)lastGen / (double)ctxWin;
            [self.contextBar setNeedsDisplay:YES];
            self.tokenMapView.turns = recent;
            [self.tokenMapView setNeedsDisplay:YES];
        });
    }] resume];
}

- (BOOL)isWindowVisibleForPolling {
    if (!self.window) return NO;
    if (self.window.isMiniaturized) return NO;
    return (self.window.occlusionState & NSWindowOcclusionStateVisible) != 0;
}

- (void)windowDidChangeOcclusionState:(NSNotification *)notification {
    if ([self isWindowVisibleForPolling]) {
        [self refreshMetrics];
    }
}

- (void)refreshMetrics {
    if (!self.downloading && ![self isWindowVisibleForPolling]) {
        return;
    }
    NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    double dt = MAX(0.2, now - self.lastMetricsTime);
    self.lastMetricsTime = now;

    if (!self.server) {
        pid_t detected = [self findRunningBridgePid];
        if (detected != self.externalServerPid) {
            self.externalServerPid = detected;
            if (detected == 0 && self.stoppingServer) {
                self.stoppingServer = NO;
                self.status.stringValue = @"ALGO(m) stopped";
                self.detail.stringValue = @"Click Start whenever you are ready to continue.";
            }
            [self updateButtons];
        }
    }

    pid_t pid = [self activeEnginePid];
    if (pid > 0) {
        struct proc_taskinfo info;
        int ret = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info));
        if (ret == (int)sizeof(info)) {
            uint64_t rss = info.pti_resident_size;
            self.ramValue.stringValue = [NSString stringWithFormat:@"RAM %@", [self formatBytes:rss]];

            uint64_t cpuNs = info.pti_total_user + info.pti_total_system;
            double cpuPct = 0.0;
            if (self.lastCpuTimeNs > 0 && cpuNs >= self.lastCpuTimeNs) {
                double deltaSec = (double)(cpuNs - self.lastCpuTimeNs) / 1e9;
                cpuPct = (deltaSec / dt) * 100.0;
            }
            self.lastCpuTimeNs = cpuNs;
            self.cpuValue.stringValue = [NSString stringWithFormat:@"CPU %.1f%%", cpuPct];
        }
    } else {
        self.lastCpuTimeNs = 0;
        self.ramValue.stringValue = @"RAM 0 MB";
        self.cpuValue.stringValue = @"CPU 0.0%";
    }

    double gpuPct = [self readGpuUtilizationPercent];
    self.gpuValue.stringValue = [NSString stringWithFormat:@"%.0f%%", gpuPct];
    self.gpuSub.stringValue = gpuPct > 20.0 ? @"Metal inference active" : @"Apple Silicon Metal";
    [self.gpuPlot pushSample:gpuPct];

    uint64_t loNow = [self readLoopbackBytes];
    double loRate = 0.0;
    if (loNow >= self.lastLoopbackBytes) {
        loRate = (double)(loNow - self.lastLoopbackBytes) / dt;
    }
    self.lastLoopbackBytes = loNow;

    double plotNetKB = (self.downloading ? self.currentDownloadBytesPerSec : loRate) / 1024.0;
    [self.netPlot pushSample:plotNetKB];

    if (self.downloading) {
        self.netValue.stringValue = [self formatRate:self.currentDownloadBytesPerSec];
        self.netSub.stringValue = @"Downloading model";
    } else if (pid > 0) {
        self.netValue.stringValue = loRate >= 1024.0 ? [self formatRate:loRate] : @"0 KB/s";
        self.netSub.stringValue = @"Local loopback · 0 KB/s internet";
    } else {
        self.netValue.stringValue = @"Offline";
        self.netSub.stringValue = @"0 KB/s internet";
    }

    [self fetchTokenMetrics];
}

- (void)updateButtons {
    BOOL running = [self isEngineRunning];
    self.modelSelector.enabled = !self.downloading;
    if (!self.modelReady && !running) {
        self.startButton.title = self.downloading ? @"Downloading..." : @"Download Model";
        self.startButton.enabled = !self.downloading;
    } else {
        self.startButton.title = @"Start";
        self.startButton.enabled = self.modelReady && !running && !self.downloading;
    }
    self.stopButton.title = @"Stop";
    self.stopButton.enabled = running;
    self.startButton.bezelColor = self.startButton.enabled ? [self algoBlue] : nil;
    [self refreshStatusBadge];
}

- (void)syncActiveModelFromBridge {
    if (self.downloading) return;
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:11435/api/tags"]];
    request.timeoutInterval = 1;
    [[NSURLSession.sharedSession dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        if (error || !data) return;
        NSDictionary *json = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
        if (![json isKindOfClass:[NSDictionary class]]) return;
        NSString *active = json[@"active_model"];
        if (![active isKindOfClass:[NSString class]]) return;
        NSInteger targetIndex = [active isEqualToString:@"lfm3"] ? 0 : 1;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (self.downloading) return;
            if (self.modelSelector.indexOfSelectedItem != targetIndex) {
                [self.modelSelector selectItemAtIndex:targetIndex];
                if ([self isEngineRunning]) {
                    self.detail.stringValue = [NSString stringWithFormat:@"Active model synced: %@ · Ready for ALGO(n)", [self selectedModelLabel]];
                } else {
                    [self checkModel];
                }
            }
        });
    }] resume];
}

- (void)pushSelectedModelToBridge {
    NSString *tag = [self selectedModelTag];
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:11435/api/model"]];
    request.HTTPMethod = @"POST";
    request.timeoutInterval = 2;
    [request setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    request.HTTPBody = [NSJSONSerialization dataWithJSONObject:@{@"model": tag} options:0 error:nil];
    [[NSURLSession.sharedSession dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        NSHTTPURLResponse *http = (NSHTTPURLResponse *)response;
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!error && http.statusCode == 200) {
                self.status.stringValue = @"ALGO(m) is running";
                self.detail.stringValue = [NSString stringWithFormat:@"Using %@ · Ready for ALGO(n)", [self selectedModelLabel]];
            } else {
                self.detail.stringValue = [NSString stringWithFormat:@"%@ is not downloaded yet. Click Stop to download it.", [self selectedModelLabel]];
            }
        });
    }] resume];
}

- (void)modelChanged:(id)sender {
    if (self.downloading) return;
    if ([self isEngineRunning]) {
        [self pushSelectedModelToBridge];
        return;
    }
    [self checkModel];
}

- (BOOL)verifyModel:(NSString *)path isLfm3:(BOOL)isLfm3 {
    NSInputStream *stream = [NSInputStream inputStreamWithFileAtPath:path];
    [stream open];
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    uint8_t buffer[64 * 1024];
    NSInteger size;
    while ((size = [stream read:buffer maxLength:sizeof(buffer)]) > 0) CC_SHA256_Update(&ctx, buffer, (CC_LONG)size);
    [stream close];
    if (size < 0) return NO;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &ctx);
    NSMutableString *hex = [NSMutableString string];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) [hex appendFormat:@"%02x", digest[i]];
    if (isLfm3) return [hex isEqualToString:Lfm3ModelSHA];
    return [hex isEqualToString:@"cc324af070c2ecbfd324a30884d2f951a7ff756aba85cb811a6ec436933bb046"] || [hex isEqualToString:@"29d8c98fa6b098e200069bfb88b9508dc3e85586d20cba59f8dda9a808165104"];
}

- (void)checkModel {
    self.modelReady = NO;
    [self updateButtons];
    BOOL isLfm3 = [self isLfm3Selected];
    NSString *label = [self selectedModelLabel];
    NSString *path = [self modelPath];
    if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
        self.status.stringValue = @"Model not downloaded";
        self.detail.stringValue = [NSString stringWithFormat:@"Click Download Model once to install %@ locally.", label];
        [self updateButtons];
        return;
    }
    self.status.stringValue = @"Checking local model...";
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        BOOL verified = [self verifyModel:path isLfm3:isLfm3];
        dispatch_async(dispatch_get_main_queue(), ^{
            self.modelReady = verified;
            self.status.stringValue = verified ? @"Ready to start" : @"Model verification failed";
            self.detail.stringValue = verified
                ? [NSString stringWithFormat:@"%@ is installed and ready on this device.", label]
                : @"The saved model file looks incomplete. Remove it and download again.";
            [self updateButtons];
        });
    });
}

- (void)downloadFailed:(NSError *)error {
    self.downloading = NO;
    self.currentDownloadBytesPerSec = 0;
    self.progress.hidden = YES;
    self.status.stringValue = @"Model download failed";
    self.detail.stringValue = error.localizedDescription ?: @"Please check your internet connection and try again.";
    [self updateButtons];
    [self refreshMetrics];
}

- (void)downloadModel:(id)sender {
    if (self.downloading || [self isEngineRunning]) return;
    NSError *error = nil;
    if (![[NSFileManager defaultManager] createDirectoryAtPath:[self modelDirectory] withIntermediateDirectories:YES attributes:nil error:&error]) {
        [self downloadFailed:error];
        return;
    }
    if ([[NSFileManager defaultManager] fileExistsAtPath:[self modelPath]]) {
        [self checkModel];
        return;
    }
    self.downloading = YES;
    self.lastDownloadBytes = 0;
    self.lastDownloadTime = [NSDate timeIntervalSinceReferenceDate];
    self.currentDownloadBytesPerSec = 0;
    self.progress.doubleValue = 0;
    self.progress.hidden = NO;
    self.status.stringValue = @"Downloading AI model...";
    self.detail.stringValue = [NSString stringWithFormat:@"Downloading %@ (~1.1 GB, one-time setup).", [self selectedModelLabel]];
    [self updateButtons];
    [self refreshMetrics];
    self.session = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.defaultSessionConfiguration delegate:self delegateQueue:nil];
    [[self.session downloadTaskWithURL:[NSURL URLWithString:[self selectedModelURL]]] resume];
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didWriteData:(int64_t)bytesWritten totalBytesWritten:(int64_t)written totalBytesExpectedToWrite:(int64_t)expected {
    if (expected <= 0) return;
    double percent = (double)written * 100.0 / (double)expected;
    NSTimeInterval now = [NSDate timeIntervalSinceReferenceDate];
    double dt = now - self.lastDownloadTime;
    if (dt >= 0.4) {
        self.currentDownloadBytesPerSec = (double)(written - self.lastDownloadBytes) / dt;
        self.lastDownloadBytes = written;
        self.lastDownloadTime = now;
    }
    double mbWritten = (double)written / (1024.0 * 1024.0);
    double mbTotal = (double)expected / (1024.0 * 1024.0);
    dispatch_async(dispatch_get_main_queue(), ^{
        self.progress.doubleValue = percent;
        self.detail.stringValue = [NSString stringWithFormat:@"Downloaded %.0f%% (%.0f / %.0f MB)", percent, mbWritten, mbTotal];
    });
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didFinishDownloadingToURL:(NSURL *)location {
    NSString *temporary = [[self modelDirectory] stringByAppendingPathComponent:[NSString stringWithFormat:@".download-%@.part", NSUUID.UUID.UUIDString]];
    NSError *error = nil;
    NSHTTPURLResponse *response = (NSHTTPURLResponse *)task.response;
    if (response.statusCode != 200) error = [NSError errorWithDomain:@"ALGOm" code:1 userInfo:@{NSLocalizedDescriptionKey:@"Model download failed."}];
    else if (![[NSFileManager defaultManager] moveItemAtPath:location.path toPath:temporary error:&error]) {}
    if (!error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.status.stringValue = @"Verifying downloaded model...";
            self.detail.stringValue = @"Checking file integrity before starting.";
            self.progress.hidden = YES;
        });
        if (![self verifyModel:temporary isLfm3:[self isLfm3Selected]]) error = [NSError errorWithDomain:@"ALGOm" code:2 userInfo:@{NSLocalizedDescriptionKey:@"The model file did not pass verification."}];
        else [[NSFileManager defaultManager] moveItemAtPath:temporary toPath:[self modelPath] error:&error];
    }
    if (error) {
        [[NSFileManager defaultManager] removeItemAtPath:temporary error:nil];
        dispatch_async(dispatch_get_main_queue(), ^{ [self downloadFailed:error]; });
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.downloading = NO;
            self.currentDownloadBytesPerSec = 0;
            [self checkModel];
            [self refreshMetrics];
        });
    }
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    if (error) dispatch_async(dispatch_get_main_queue(), ^{ [self downloadFailed:error]; });
}

- (void)startServer:(id)sender {
    if (!self.modelReady || [self isEngineRunning]) return;
    self.startButton.enabled = NO;
    self.status.stringValue = @"Starting ALGO(m)...";
    self.detail.stringValue = @"Preparing local AI engine on port 11435.";
    NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:[NSURL URLWithString:@"http://127.0.0.1:11435/api/tags"]];
    request.timeoutInterval = 1;
    [[NSURLSession.sharedSession dataTaskWithRequest:request completionHandler:^(NSData *data, NSURLResponse *response, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (response) {
                self.externalServerPid = [self findRunningBridgePid];
                self.status.stringValue = @"ALGO(m) is running";
                self.detail.stringValue = [NSString stringWithFormat:@"Connected to active local engine · Ready for ALGO(n)."];
                [self updateButtons];
                [self refreshMetrics];
                return;
            }
            NSTask *process = [[NSTask alloc] init];
            process.executableURL = [[NSBundle mainBundle] URLForResource:@"algo-nanos-bridge" withExtension:nil];
            process.arguments = @[[self modelPath]];
            process.standardOutput = [NSFileHandle fileHandleWithNullDevice];
            process.standardError = [NSFileHandle fileHandleWithNullDevice];
            __weak Controller *weakSelf = self;
            process.terminationHandler = ^(NSTask *ended) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    Controller *strongSelf = weakSelf;
                    if (!strongSelf || strongSelf.server != ended) return;
                    strongSelf.server = nil;
                    BOOL expected = strongSelf.stoppingServer || ended.terminationStatus == 0;
                    strongSelf.stoppingServer = NO;
                    strongSelf.status.stringValue = expected ? @"ALGO(m) stopped" : @"ALGO(m) stopped unexpectedly";
                    strongSelf.detail.stringValue = @"Click Start ALGO(m) whenever you are ready to continue.";
                    [strongSelf updateButtons];
                    [strongSelf refreshMetrics];
                });
            };
            NSError *launchError = nil;
            if ([process launchAndReturnError:&launchError]) {
                self.server = process;
                self.externalServerPid = 0;
                self.lastCpuTimeNs = 0;
                self.status.stringValue = @"ALGO(m) is running";
                self.detail.stringValue = [NSString stringWithFormat:@"Using %@ · Open ALGO(n) in your browser to begin.", [self selectedModelLabel]];
            } else {
                self.status.stringValue = @"Could not start ALGO(m)";
                self.detail.stringValue = launchError.localizedDescription;
            }
            [self updateButtons];
            [self refreshMetrics];
        });
    }] resume];
}

- (void)stopServer:(id)sender {
    if (![self isEngineRunning]) return;
    self.stoppingServer = YES;
    self.status.stringValue = @"Stopping ALGO(m)...";
    self.stopButton.enabled = NO;
    if (self.server && self.server.isRunning) {
        [self.server terminate];
    } else if (self.externalServerPid > 0) {
        kill(self.externalServerPid, SIGTERM);
    }
}

@end

int main(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        __attribute__((objc_precise_lifetime)) Controller *controller = [[Controller alloc] init];
        app.delegate = controller;
        [app run];
    }
    return 0;
}
