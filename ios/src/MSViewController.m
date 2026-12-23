#import "MSViewController.h"
#import "MSLog.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>

#import "MSAudioPlayer.h"
#import "MSDirect.h"
#import "MSVideoView.h"
#import "MSWiFi.h"
#include "micesink.h"

#define kMicePort 7250
static NSString *const kDirectDiscoveryKey = @"DirectDiscovery";
static NSString *const kContainerIDKey = @"ContainerID";
static NSString *const kP2PAddressKey = @"P2PAddress";

@interface MSViewController () <NSNetServiceDelegate>
@property (nonatomic, strong) MSVideoView *videoView;
@property (nonatomic, strong) MSAudioPlayer *audio;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UILabel *statsLabel;
@property (nonatomic, strong) UIView *directRow;
@property (nonatomic, strong) UISwitch *directSwitch;
@property (nonatomic, strong) UILabel *directLabel;
@property (nonatomic, strong) MSDirect *direct;
@property (nonatomic, assign) BOOL inBackground;
@property (nonatomic, strong) NSNetService *service;
@property (nonatomic, strong) NSTimer *statsTimer;
@property (nonatomic, assign) ms_sink *sink;
@property (nonatomic, assign) ms_state state;
@property (nonatomic, copy) NSString *sourceName;
@property (nonatomic, assign) ms_stats lastStats;
- (void)sinkState:(ms_state)state source:(NSString *)source;
@end

/* ---- sink callbacks (sink thread) ---- */

static void cb_log(void *ctx, const char *line)
{
    MSLog(@"%s", line);
}

static void cb_state(void *ctx, ms_state state, const char *source)
{
    MSViewController *vc = (__bridge MSViewController *)ctx;
    NSString *name = source ? [NSString stringWithUTF8String:source] : @"";
    if (state == MS_STATE_IDLE)
        [vc.audio reset];
    dispatch_async(dispatch_get_main_queue(), ^{
        [vc sinkState:state source:name];
    });
}

static void cb_video_format(void *ctx, const ms_nal *sps, const ms_nal *pps)
{
    MSViewController *vc = (__bridge MSViewController *)ctx;
    [vc.videoView setSPS:sps PPS:pps];
}

static void cb_video_au(void *ctx, const ms_nal *nals, size_t count, int64_t pts_us, int keyframe)
{
    MSViewController *vc = (__bridge MSViewController *)ctx;
    if (![vc.videoView enqueueNALs:nals count:count keyframe:keyframe])
        ms_sink_request_idr(vc.sink);
}

static void cb_audio(void *ctx, ms_audio_codec codec, const uint8_t *data, size_t len, int64_t pts_us)
{
    MSViewController *vc = (__bridge MSViewController *)ctx;
    if (codec == MS_AUDIO_AAC_ADTS)
        [vc.audio feedADTS:data length:len];
    else if (codec == MS_AUDIO_LPCM)
        [vc.audio feedLPCM:data length:len];
}

static NSString *WiFiAddress(void)
{
    struct ifaddrs *list = NULL;
    NSString *result = nil;
    if (getifaddrs(&list) != 0)
        return nil;
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && strcmp(i->ifa_name, "en0") == 0) {
            char buf[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, buf, sizeof(buf));
            result = [NSString stringWithUTF8String:buf];
            break;
        }
    }
    freeifaddrs(list);
    return result;
}

@implementation MSViewController

- (void)loadView
{
    UIView *root = [[UIView alloc] initWithFrame:[UIScreen mainScreen].bounds];
    root.backgroundColor = [UIColor blackColor];
    self.view = root;

    /* Only visible while streaming, so no stale frame is left behind. */
    self.videoView = [[MSVideoView alloc] initWithFrame:root.bounds];
    self.videoView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.videoView.hidden = YES;
    __weak MSViewController *weakSelf = self;
    self.videoView.touchHandler = ^(ms_touch_kind kind, const ms_touch *points, int count) {
        if (weakSelf.sink)
            ms_sink_touch(weakSelf.sink, kind, points, count);
    };
    [root addSubview:self.videoView];

    UILabel *status = [[UILabel alloc] initWithFrame:self.view.bounds];
    status.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    status.textAlignment = NSTextAlignmentCenter;
    status.numberOfLines = 0;
    status.textColor = [UIColor colorWithWhite:0.85 alpha:1];
    status.font = [UIFont systemFontOfSize:22];
    [self.view addSubview:status];
    self.statusLabel = status;

    UILabel *stats = [[UILabel alloc] initWithFrame:CGRectMake(12, 12, 1000, 66)];
    stats.numberOfLines = 3;
    stats.textColor = [UIColor greenColor];
    stats.backgroundColor = [UIColor colorWithWhite:0 alpha:0.6];
    stats.font = [UIFont fontWithName:@"Menlo" size:13] ?: [UIFont systemFontOfSize:13];
    stats.hidden = YES;
    [self.view addSubview:stats];
    self.statsLabel = stats;

    /* Wi-Fi Direct discovery switch, on the waiting screen only. */
    UIView *row = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 420, 50)];
    row.center = CGPointMake(CGRectGetMidX(root.bounds), CGRectGetMaxY(root.bounds) - 70);
    row.autoresizingMask =
        UIViewAutoresizingFlexibleLeftMargin | UIViewAutoresizingFlexibleRightMargin | UIViewAutoresizingFlexibleTopMargin;
    UISwitch *sw = [[UISwitch alloc] init];
    sw.center = CGPointMake(CGRectGetWidth(sw.bounds) / 2, 25);
    [sw addTarget:self action:@selector(directSwitched:) forControlEvents:UIControlEventValueChanged];
    [row addSubview:sw];
    CGFloat x = CGRectGetWidth(sw.bounds) + 14;
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(x, 0, 420 - x, 50)];
    label.numberOfLines = 2;
    label.textColor = [UIColor colorWithWhite:0.6 alpha:1];
    label.font = [UIFont systemFontOfSize:15];
    [row addSubview:label];
    [self.view addSubview:row];
    self.directRow = row;
    self.directSwitch = sw;
    self.directLabel = label;

    /* One- and two-finger touches go to the source (UIBC, MSVideoView). */
    UITapGestureRecognizer *threeFinger = [[UITapGestureRecognizer alloc] initWithTarget:self
                                                                                  action:@selector(toggleStats)];
    threeFinger.numberOfTouchesRequired = 3;
    [self.view addGestureRecognizer:threeFinger];
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.audio = [[MSAudioPlayer alloc] init];

    ms_config cfg = { .mice_port = kMicePort };
    ms_callbacks cb = {
        .ctx = (__bridge void *)self,
        .log = cb_log,
        .state_changed = cb_state,
        .video_format = cb_video_format,
        .video_au = cb_video_au,
        .audio_frame = cb_audio,
    };
    self.sink = ms_sink_new(&cfg, &cb);

    NSThread *thread = [[NSThread alloc] initWithTarget:self selector:@selector(runSink) object:nil];
    thread.name = @"micesink";
    thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [thread start];

    [[NSUserDefaults standardUserDefaults] registerDefaults:@{ kDirectDiscoveryKey : @YES }];
    self.directSwitch.on = [[NSUserDefaults standardUserDefaults] boolForKey:kDirectDiscoveryKey];
    self.direct = [[MSDirect alloc] init];
    __weak MSViewController *weakSelf = self;
    self.direct.changed = ^{
        [weakSelf directChanged];
    };

    [self publishService];

    self.statsTimer = [NSTimer scheduledTimerWithTimeInterval:1.0
                                                       target:self
                                                     selector:@selector(updateStats)
                                                     userInfo:nil
                                                      repeats:YES];

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(didBecomeActive)
                                                 name:UIApplicationDidBecomeActiveNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(willEnterForeground)
                                                 name:UIApplicationWillEnterForegroundNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(didEnterBackground)
                                                 name:UIApplicationDidEnterBackgroundNotification
                                               object:nil];
    [self sinkState:MS_STATE_IDLE source:@""];
}

- (void)runSink
{
    @autoreleasepool {
        if (ms_sink_run(self.sink) != 0) {
            dispatch_async(dispatch_get_main_queue(), ^{
                self.statusLabel.text = @"Could not open the network ports (7250/tcp, 15550/udp).\n"
                                        @"Is another receiver running?";
            });
        }
    }
}

- (void)publishService
{
    [self.service stop];
    self.service = [[NSNetService alloc] initWithDomain:@"local."
                                                   type:@"_display._tcp."
                                                   name:[UIDevice currentDevice].name
                                                   port:kMicePort];
    self.service.delegate = self;
    [self.service setTXTRecordData:[self txtRecord]];
    [self.service publish];
}

/* container_id: MS-MICE 3.1.3, a GUID that identifies this sink, kept across
 * launches. p2pMAC, while Wi-Fi Direct discovery is on: sources that find us
 * both ways (e.g. GNOME Network Displays) then list one device, not two. The
 * address comes from the helper and is stored, so the first publication after
 * launch already has it. */
- (NSData *)txtRecord
{
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *containerID = [defaults stringForKey:kContainerIDKey];
    if (!containerID) {
        containerID = [NSUUID UUID].UUIDString;
        [defaults setObject:containerID forKey:kContainerIDKey];
    }
    NSMutableDictionary *txt = [NSMutableDictionary dictionary];
    txt[@"container_id"] = [containerID dataUsingEncoding:NSUTF8StringEncoding];
    NSString *p2pAddress = [defaults stringForKey:kP2PAddressKey];
    if (self.directSwitch.on && p2pAddress)
        txt[@"p2pMAC"] = [p2pAddress dataUsingEncoding:NSUTF8StringEncoding];
    return [NSNetService dataFromTXTRecordDictionary:txt];
}

- (void)directChanged
{
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *address = self.direct.address;
    if (address && ![address isEqualToString:[defaults stringForKey:kP2PAddressKey]]) {
        [defaults setObject:address forKey:kP2PAddressKey];
        [self.service setTXTRecordData:[self txtRecord]];
    }
    [self updateDirectLabel];
}

- (void)didBecomeActive
{
    /* The display layer fails while in the background; get a fresh IDR. */
    if (self.sink && self.state == MS_STATE_STREAMING)
        ms_sink_request_idr(self.sink);
}

- (void)willEnterForeground
{
    /* iOS reclaims the sockets of suspended apps, and Wi-Fi may have changed
     * while we were away. Not done on every didBecomeActive, which also
     * follows e.g. Control Center and would interrupt a running stream. */
    if (self.sink)
        ms_sink_reopen(self.sink);
    [self publishService];
    self.inBackground = NO;
    [self updateDirect];
}

- (void)didEnterBackground
{
    /* A suspended app cannot take the connection, so stop announcing it. */
    self.inBackground = YES;
    [self updateDirect];
}

- (void)directSwitched:(UISwitch *)sender
{
    [[NSUserDefaults standardUserDefaults] setBool:sender.on forKey:kDirectDiscoveryKey];
    [self updateDirect];
    [self.service setTXTRecordData:[self txtRecord]];
}

/* Answer Wi-Fi Direct searches only while waiting for a source in the
 * foreground; during a session the radio is left alone. */
- (void)updateDirect
{
    if (!self.directSwitch.on)
        [self.direct quit];
    else if (self.state == MS_STATE_IDLE && !self.inBackground)
        [self.direct startWithName:[UIDevice currentDevice].name];
    else
        [self.direct pause];
    [self updateDirectLabel];
}

- (void)updateDirectLabel
{
    NSString *status = !self.directSwitch.on ? @"Off" : self.direct.status ?: @"Starting…";
    self.directLabel.text = [NSString stringWithFormat:@"Wi-Fi Direct discovery\n%@", status];
}

- (void)sinkState:(ms_state)state source:(NSString *)source
{
    self.state = state;
    self.sourceName = source;
    switch (state) {
    case MS_STATE_IDLE:
        self.videoView.hidden = YES;
        [self.videoView clear];
        [self updateIdleText];
        self.statusLabel.hidden = NO;
        break;
    case MS_STATE_CONNECTING:
        self.statusLabel.text = [NSString stringWithFormat:@"Connecting to %@…", source];
        self.statusLabel.hidden = NO;
        break;
    case MS_STATE_STREAMING:
        self.statusLabel.hidden = YES;
        self.videoView.hidden = NO;
        break;
    }
    self.directRow.hidden = state != MS_STATE_IDLE;
    [self updateDirect];
}

- (void)updateIdleText
{
    NSString *ip = WiFiAddress() ?: @"no Wi-Fi address";
    self.statusLabel.text = [NSString
        stringWithFormat:@"Waiting for a source\n\n\"%@\"  ·  %@\n\nMiracast over your network: choose this display\n"
                         @"in your device's screen casting menu.",
                         [UIDevice currentDevice].name, ip];
}

- (void)toggleStats
{
    self.statsLabel.hidden = !self.statsLabel.hidden;
    [self updateStats];
}

- (void)updateStats
{
    if (!self.sink)
        return;
    if (self.state == MS_STATE_IDLE)
        [self updateIdleText];  /* picks up Wi-Fi joining later */
    ms_stats st;
    ms_sink_get_stats(self.sink, &st);
    ms_stats prev = self.lastStats;
    self.lastStats = st;
    if (st.rtp_packets < prev.rtp_packets)
        prev = (ms_stats){ 0 };
    MSAudioStats audio = [self.audio stats];
    NSString *line = [NSString
        stringWithFormat:@" %ux%u  %llu fps  %.1f Mbit/s  rx %llu  lost %llu  dropped %llu  idr %llu  "
                         @"audio %.0f ms  underruns %llu  skips %llu",
                         st.width, st.height, st.video_frames - prev.video_frames,
                         (st.rtp_bytes - prev.rtp_bytes) * 8 / 1e6, st.rtp_packets, st.rtp_lost, st.video_dropped,
                         st.idr_requests, audio.buffered_ms, audio.underruns, audio.skips];
    /* The core reports per-second timing; keep the worst values of the 5 s
     * logging interval so a short burst is not missed between log lines. */
    static unsigned tick;
    static ms_stats worst;
    worst.max_gap_ms = MAX(worst.max_gap_ms, st.max_gap_ms);
    worst.frame_late_max_ms = MAX(worst.frame_late_max_ms, st.frame_late_max_ms);
    worst.frame_late_avg_ms = MAX(worst.frame_late_avg_ms, st.frame_late_avg_ms);
    worst.frame_interval_max_ms = MAX(worst.frame_interval_max_ms, st.frame_interval_max_ms);
    worst.frames_bunched += st.frames_bunched;
    BOOL log = self.state == MS_STATE_STREAMING && ++tick % 5 == 0;
    if (!log && self.statsLabel.hidden)
        return;

    /* The overlay shows the last second, the log the worst of 5 s. */
    const ms_stats *t = log ? &worst : &st;
    NSString *timing = [NSString
        stringWithFormat:@" frames late avg %u / max %u ms  longest wait %u ms  bunched %u  packet gap %u ms",
                         t->frame_late_avg_ms, t->frame_late_max_ms, t->frame_interval_max_ms, t->frames_bunched,
                         t->max_gap_ms];

    MSWiFiStatus wifi = MSWiFiCurrentStatus();
    NSString *link;
    if (wifi.valid)
        link = [NSString stringWithFormat:@" Wi-Fi %@ ch %d  %d dBm  SNR %d dB  %d Mbit/s",
                                          wifi.channel > 14 ? @"5 GHz" : @"2.4 GHz", wifi.channel, wifi.rssi,
                                          wifi.rssi - wifi.noise, wifi.rate];
    else
        link = @" Wi-Fi unavailable";

    if (!self.statsLabel.hidden)
        self.statsLabel.text = [NSString stringWithFormat:@"%@\n%@\n%@", line, timing, link];
    if (log) {
        MSLog(@"stats:%@ |%@ |%@", line, timing, link);
        worst = (ms_stats){ 0 };
    }
}

- (BOOL)prefersStatusBarHidden
{
    return YES;
}

- (UIInterfaceOrientationMask)supportedInterfaceOrientations
{
    return UIInterfaceOrientationMaskLandscape;
}

/* ---- NSNetServiceDelegate ---- */

- (void)netServiceDidPublish:(NSNetService *)sender
{
    MSLog(@"advertising \"%@\" as _display._tcp", sender.name);
}

- (void)netService:(NSNetService *)sender didNotPublish:(NSDictionary *)errorDict
{
    /* Happens when mDNSResponder restarts, e.g. after a Wi-Fi change; without
     * a retry no source can find us any more. */
    if (sender != self.service)
        return; /* an advertisement we already replaced */
    MSLog(@"Bonjour publish failed (%@), retrying in 3 s", errorDict[NSNetServicesErrorCode]);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (sender == self.service)
            [self publishService];
    });
}

@end
