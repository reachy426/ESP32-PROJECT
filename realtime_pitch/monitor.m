#import <Cocoa/Cocoa.h>
#import "Diagnostics.h"
#import "Music.h"
#include <IOKit/serial/ioss.h>
#include <zlib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

enum { Seconds = 6, Frames = 50 * Seconds };
enum { LogCapacity = 1500 };
typedef struct {
    float hz[2];
    int block, delay, filter, yin, correct, shift, io, tx;
    double acquired, received, boardMs, linkMs, uncertainty;
} Pair;

static double uptime(void) { return NSProcessInfo.processInfo.systemUptime; }
static NSString *ms(double value) {
    return isfinite(value) && value >= 0 ? [NSString stringWithFormat:@"%.2f ms", value] : @"—";
}
static double audioMs(Pair p) {
    if (!p.block || p.tx < 0) return NAN;
    return (p.block + p.delay + p.filter + p.yin + p.correct + p.shift + p.io + p.tx) / 1000.0;
}

static NSColor *color(unsigned rgb) {
    return [NSColor colorWithSRGBRed:(rgb >> 16) / 255.0 green:((rgb >> 8) & 255) / 255.0
                               blue:(rgb & 255) / 255.0 alpha:1];
}

static void text(NSString *str, CGFloat x, CGFloat y, CGFloat size, unsigned rgb, BOOL bold) {
    NSFont *font = [NSFont monospacedDigitSystemFontOfSize:size weight:bold ? NSFontWeightSemibold : NSFontWeightRegular];
    [str drawAtPoint:NSMakePoint(x, y) withAttributes:@{NSFontAttributeName:font, NSForegroundColorAttributeName:color(rgb)}];
}

static CGFloat midi(float hz) { return 69 + 12 * log2(hz / 440.0); }
static NSString *note(int n) {
    NSArray *names = @[@"C", @"C♯", @"D", @"D♯", @"E", @"F", @"F♯", @"G", @"G♯", @"A", @"A♯", @"B"];
    return [NSString stringWithFormat:@"%@%d", names[n % 12], n / 12 - 1];
}

static NSString *pitchLabel(float hz) {
    if (!hz) return @"—";
    double m = midi(hz);
    int n = (int)lround(m);
    return [NSString stringWithFormat:@"%@  %.1f Hz  (%+.0f 音分)", note(n), hz, 100 * (m - n)];
}

@interface Scope : NSView <NSWindowDelegate, NSTableViewDataSource, NSTableViewDelegate> {
    int fd;
    char line[256];
    Music *music;
    BOOL streaming, capturing;
    uint8_t packetId;
    uint8_t outgoing[sizeof(MusicPacket) + 256];
    size_t pending;
    size_t used;
    unsigned seq;
    Pair live[Frames], frozen[Frames];
    NSTimeInterval last, retry;
    NSString *status;
    NSButton *pause;
    BOOL paused, online;
    unsigned char probe;
    double probeAt, offset, uncertainty, syncedAt, frozenAt;
    NSSegmentedControl *tabs;
    NSScrollView *scroll;
    NSTableView *table;
    NSDateFormatter *clock;
    NSArray<NSString *> *rows[LogCapacity];
    NSUInteger total, shown;
    BOOL logDirty;
    Diagnostics *diagnostics;
}
@property(copy) NSString *port;
@end

@implementation Scope
- (BOOL)isFlipped { return YES; }
- (void)stopPlayback:(NSNotification *)notification {
    if (streaming) [self sendKind:'C' value:'M'];
    streaming = capturing = NO;
    [music stop];
}
- (void)windowWillClose:(NSNotification *)notification {
    [self stopPlayback:nil];
    if (fd >= 0) close(fd);
    [diagnostics finish];
    [NSApp terminate:nil];
}
- (void)toggle:(NSButton *)button {
    paused = !paused;
    if (paused) {
        memcpy(frozen, live, sizeof live);
        frozenAt = uptime();
    } else {
        logDirty = YES;
    }
    button.title = paused ? @"继续显示" : @"暂停显示";
    self.needsDisplay = YES;
}
- (NSInteger)numberOfRowsInTableView:(NSTableView *)view {
    return MIN(shown, LogCapacity);
}
- (NSView *)tableView:(NSTableView *)view viewForTableColumn:(NSTableColumn *)column row:(NSInteger)row {
    NSTextField *cell = [view makeViewWithIdentifier:column.identifier owner:self];
    NSInteger col = column.identifier.integerValue;
    if (!cell) {
        cell = [NSTextField labelWithString:@""];
        cell.identifier = column.identifier;
        cell.font = [NSFont monospacedDigitSystemFontOfSize:13 weight:NSFontWeightMedium];
        cell.textColor = color(col == 1 ? 0xb73b34 : col == 2 ? 0x105cc5 : 0x243950);
    }
    NSUInteger first = shown > LogCapacity ? shown - LogCapacity : 0;
    cell.stringValue = rows[(first + row) % LogCapacity][col];
    return cell;
}
- (void)refreshLog {
    if (!logDirty || scroll.hidden) return;
    BOOL follow = NSMaxY(scroll.contentView.bounds) >= table.bounds.size.height - 3;
    shown = total;
    [table reloadData];
    if (follow && shown) [table scrollRowToVisible:MIN(shown, LogCapacity) - 1];
    logDirty = NO;
}
- (void)switchTab:(id)sender {
    scroll.hidden = tabs.selectedSegment != 1;
    diagnostics.hidden = tabs.selectedSegment != 2;
    [self refreshLog];
    self.needsDisplay = YES;
}
- (void)setupLog {
    tabs = [NSSegmentedControl segmentedControlWithLabels:@[@"音高曲线", @"修音日志", @"测量与安全"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(switchTab:)];
    tabs.selectedSegment = 0;
    tabs.frame = NSMakeRect(23, 321, 312, 35);
    [self addSubview:tabs];
    clock = [NSDateFormatter new];
    clock.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    clock.dateFormat = @"HH:mm:ss.SSS";
    scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(24, 367, self.bounds.size.width - 48, self.bounds.size.height - 410)];
    scroll.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    scroll.hasVerticalScroller = YES;
    scroll.hasHorizontalScroller = YES;
    table = [[NSTableView alloc] initWithFrame:scroll.bounds];
    table.rowHeight = 25;
    table.usesAlternatingRowBackgroundColors = YES;
    table.allowsColumnReordering = NO;
    NSArray *titles = @[@"接收时间", @"原始输入 · 相对最近音", @"修正后输出 · 相对最近音", @"实测变化", @"音频延迟 ≈", @"输入至接收 ≈"];
    CGFloat widths[] = {118, 224, 224, 100, 105, 120};
    for (NSUInteger i = 0; i < titles.count; i++) {
        NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:@(i).stringValue];
        col.title = titles[i];
        col.width = widths[i];
        [table addTableColumn:col];
    }
    table.delegate = self;
    table.dataSource = self;
    scroll.documentView = table;
    scroll.hidden = YES;
    [self addSubview:scroll];
}
- (BOOL)drain {
    if (fd < 0) return NO;
    if (!pending) return YES;
    ssize_t n = write(fd, outgoing, pending);
    if (n < 0) return errno == EAGAIN || errno == EINTR;
    pending -= n;
    if (pending) memmove(outgoing,outgoing+n,pending);
    return YES;
}
- (BOOL)sendKind:(uint8_t)kind value:(uint8_t)value {
    if (fd < 0 || pending + 8 > sizeof outgoing) return NO;
    WireHeader header = {{'P','M'},kind,value};
    uint32_t crc = (uint32_t)crc32(0,(const Bytef *)&header,sizeof header);
    memcpy(outgoing+pending,&header,sizeof header);
    memcpy(outgoing+pending+sizeof header,&crc,sizeof crc);
    pending += sizeof header + sizeof crc;
    return [self drain];
}
- (void)musicError:(NSString *)message {
    streaming = capturing = NO;
    [music stop];
    [self sendKind:'C' value:'M'];
    NSAlert *alert = [NSAlert new];
    alert.messageText = @"听歌模式未启动";
    alert.informativeText = message;
    [alert beginSheetModalForWindow:self.window completionHandler:nil];
}
- (BOOL)command:(char)cmd {
    if (cmd == 'P') {
        NSString *error = [music start];
        if (error) { [self musicError:error]; return NO; }
        streaming = capturing = YES;
    } else if (cmd == 'D' || cmd == 'R') {
        // Pa_CloseStream can block longer than the board's music buffer.
        // Switch the board first, while the queued PCM is still valid.
        if (cmd == 'R' && ![self sendKind:'C' value:'R']) return NO;
        streaming = capturing = NO;
        [music stop];
        return YES;
    }
    if (cmd == 'M') streaming = NO;
    if ([self sendKind:'C' value:cmd]) return YES;
    if (cmd == 'P') [self musicError:@"串口发送失败，请重新连接开发板。"];
    return NO;
}
- (void)pumpMusic {
    if (![self drain] || pending) return;
    MusicPacket packet;
    for (int i = 0; i < 3; i++) {
        int ready = [music read:packet.pcm];
        if (ready < 0) { [self musicError:@"Mac 音频输入中断，请检查 BlackHole 2ch。"]; return; }
        if (!ready) return;
        if (!streaming) continue; // Discard audio during emergency mute.
        packet.header = (WireHeader){{'P','M'},'P',packetId++};
        packet.crc = (uint32_t)crc32(0,(const Bytef *)&packet,offsetof(MusicPacket,crc));
        memcpy(outgoing,&packet,sizeof packet);
        pending = sizeof packet;
        if (![self drain] || pending) return;
    }
}
- (void)start {
    fd = -1;
    pause = [NSButton buttonWithTitle:@"暂停显示" target:self action:@selector(toggle:)];
    pause.frame = NSMakeRect(self.bounds.size.width - 123, 283, 102, 32);
    pause.autoresizingMask = NSViewMinXMargin;
    pause.keyEquivalent = @" ";
    [self addSubview:pause];
    [self setupLog];
    music = [Music new];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(stopPlayback:)
        name:NSApplicationWillTerminateNotification object:NSApp];
    diagnostics = [[Diagnostics alloc] initWithFrame:NSMakeRect(0, 364, self.bounds.size.width, self.bounds.size.height - 364)];
    diagnostics.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    diagnostics.hidden = YES;
    __weak Scope *weakSelf = self;
    diagnostics.send = ^BOOL(char cmd) {
        return [weakSelf command:cmd];
    };
    diagnostics.sendVolume = ^BOOL(int percent) {
        return [weakSelf sendKind:'V' value:percent];
    };
    [self addSubview:diagnostics.transport];
    [self addSubview:diagnostics];
    diagnostics.controls.frameOrigin = NSMakePoint(0, 278);
    [self addSubview:diagnostics.controls];
    [self tick:nil];
    NSTimer *timer = [NSTimer timerWithTimeInterval:0.004 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:timer forMode:NSRunLoopCommonModes];
}
- (void)connect {
    fd = open(self.port.fileSystemRepresentation, O_RDWR | O_NONBLOCK | O_NOCTTY);
    struct termios tty;
    if (fd < 0) { status = @"等待连接 · 请检查 USB"; return; }
    if (flock(fd, LOCK_EX | LOCK_NB) || tcgetattr(fd, &tty)) goto failed;
    cfmakeraw(&tty);
    tty.c_cflag |= CLOCAL | CREAD;
    tty.c_cflag &= ~HUPCL;
    tty.c_cc[VMIN] = 1;
    speed_t baud = LINK_BAUD;
    if (cfsetspeed(&tty, B9600) || tcsetattr(fd, TCSANOW, &tty) || ioctl(fd,IOSSIOSPEED,&baud)) goto failed;
    pending = 0;
    int signals = TIOCM_DTR | TIOCM_RTS;
    ioctl(fd, TIOCMBIC, &signals);
    used = seq = 0;
    syncedAt = probeAt = 0;
    last = 0;
    status = @"等待板载音高数据";
    return;
failed:
    close(fd);
    fd = -1;
    status = @"串口不可用 · 请关闭其他监视器";
}
- (void)acceptLine:(NSTimeInterval)now {
    Pair p = {.received = now, .acquired = NAN, .linkMs = NAN, .uncertainty = NAN};
    unsigned id, token;
    long long end, sent, rx;
    line[used] = 0;
    if (used && line[used - 1] == '\r') line[used - 1] = 0;
    if (strncmp(line, "F0,", 3)) { [diagnostics consume:line]; return; }
    char route;
    int gain;
    if (sscanf(line, "F0,%u,%f,%f,%lld,%lld,%u,%lld,%d,%d,%d,%d,%d,%d,%d,%d,%c,%d",
        &id, &p.hz[0], &p.hz[1], &end, &sent, &token, &rx, &p.block, &p.delay,
        &p.filter, &p.yin, &p.correct, &p.shift, &p.io, &p.tx, &route, &gain) != 17) return;
    if (!last || id < seq) syncedAt = 0;
    // Bound Mac minus ESP time using both directions, removing board wait
    // and known 8N1 wire time. Retain the narrowest recent exchange.
    if (token && token == probe && probeAt && now - probeAt < 0.4) {
        double lo = probeAt + 80.0 / LINK_BAUD - rx / 1e6;
        double hi = now - (used + 1) * 10.0 / LINK_BAUD - sent / 1e6;
        double radius = (hi - lo) / 2;
        if (radius >= 0 && (!syncedAt || now - syncedAt > 5 || radius < uncertainty)) {
            offset = (hi + lo) / 2;
            uncertainty = radius;
            syncedAt = now;
        }
    }
    if (route == 'P') {
        p.delay = 0;
        p.tx = -1; // Voice-path latency is not Mac playback latency.
    }
    p.boardMs = (sent - end) / 1000.0;
    if (syncedAt && now - syncedAt < 8) {
        p.acquired = offset + (end - p.delay - 10000) / 1e6;
        p.linkMs = (now - offset - sent / 1e6) * 1000;
        p.uncertainty = uncertainty * 1000;
    }
    for (int j = 0; j < 2; j++)
        if (!(p.hz[j] >= 99 && p.hz[j] <= 1040)) p.hz[j] = 0;
    unsigned gap = id - seq;
    if (route == 'P' && !capturing && !last) [self sendKind:'C' value:'M'];
    if (diagnostics.musicSelected && route != 'P') p.hz[0] = p.hz[1] = 0;
    if (!last || gap >= Frames || (live[Frames-1].block && (live[Frames-1].delay == 0) != (route == 'P')))
        memset(live, 0, sizeof live);
    else if (gap) {
        memmove(live, live + gap, (Frames - gap) * sizeof(Pair));
        memset(live + Frames - gap, 0, (gap - 1) * sizeof(Pair));
    }
    live[Frames - 1] = p;
    [diagnostics record:id mode:route gain:gain input:p.hz[0] output:p.hz[1]
        names:@[p.hz[0] ? note(lround(midi(p.hz[0]))) : @"", p.hz[1] ? note(lround(midi(p.hz[1]))) : @""]
        audio:audioMs(p) receipt:(now - p.acquired) * 1000
        stages:[NSString stringWithFormat:@"%d,%d,%d,%d,%d,%d,%d,%d,%.3f,%.3f,%.3f",
                p.block,p.delay,p.filter,p.yin,p.correct,p.shift,p.io,p.tx,p.boardMs,p.linkMs,p.uncertainty]];
    if (!paused && (route == 'A' || route == 'B') && p.hz[0] && p.hz[1]) {
        double cents = 1200 * log2(p.hz[1] / p.hz[0]);
        rows[total++ % LogCapacity] = @[[NSString stringWithFormat:@"%c %@", route, [clock stringFromDate:NSDate.date]], pitchLabel(p.hz[0]),
            pitchLabel(p.hz[1]), [NSString stringWithFormat:@"%+.1f 音分", cents],
            ms(audioMs(p)), ms((now - p.acquired) * 1000)];
        logDirty = YES;
    }
    last = now;
    seq = id;
}
- (void)tick:(NSTimer *)timer {
    NSTimeInterval now = uptime(), previous = last;
    BOOL connected = online;
    NSString *oldStatus = status;
    if (fd < 0 && now >= retry) { [self connect]; retry = now + 1; }
    char buf[1024];
    while (fd >= 0) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
        if (n <= 0) {
            close(fd);
            fd = -1;
            status = @"连接中断 · 正在重连";
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') { [self acceptLine:uptime()]; used = 0; }
            else if (used < sizeof line - 1) line[used++] = buf[i];
        }
    }
    if (fd >= 0 && last && now - probeAt >= 0.5) {
        probe = 128 | ((probe + 1) & 127);
        probeAt = uptime();
        if (![self sendKind:'S' value:probe]) probeAt = 0;
    }
    [self refreshLog];
    online = fd >= 0 && last > 0 && now - last < 0.5;
    if (!online && last) {
        last = 0;
        if (fd >= 0) status = @"数据中断 · 检查板载固件";
    }
    if (!online && connected) [self stopPlayback:nil];
    if (online) {
        if (capturing) [self pumpMusic];
        else if (pending) [self drain];
    }
    pause.enabled = online || paused;
    if (connected != online) [diagnostics connected:online];
    if ((!paused && previous != last) || connected != online || status != oldStatus) self.needsDisplay = YES;
}
- (void)drawTiming:(Pair)p at:(double)now width:(CGFloat)width hold:(double)hold {
    const unsigned ink = 0x172b42, muted = 0x526881;
    CGFloat x = 26, mid = width * 0.54;
    [color(0xe7eef6) setFill]; NSRectFill(NSMakeRect(0, 137, width, 139));
    BOOL valid = p.block > 0;
    text([NSString stringWithFormat:@"音频路径 ≈ %@   ·   数字输入至 I²S 输出", ms(audioMs(p))], x, 148, 15, ink, YES);
    NSString *age = !valid ? @"—" : isfinite(p.acquired) ? ms((now - p.acquired) * 1000) : @"正在对时";
    text([NSString stringWithFormat:@"界面延迟 ≈ %@   ·   最新输入窗中心至绘制", age], mid, 148, 15, ink, YES);
    if (!valid) return;
    text([NSString stringWithFormat:@"采集块 %.1f   ·   固定延时线 %.1f   ·   输出排队 ≈ %@",
          p.block / 1000., p.delay / 1000., ms(p.tx / 1000.)], x, 178, 13, ink, NO);
    text([NSString stringWithFormat:@"滤波 %.3f   ·   YIN 检测 %.3f   ·   决策 %.3f ms",
          p.filter / 1000., p.yin / 1000., p.correct / 1000.], x, 201, 13, ink, NO);
    text([NSString stringWithFormat:@"移调 %.3f   ·   限幅、I/O 与调度 %.3f ms",
          p.shift / 1000., p.io / 1000.], x, 224, 13, ink, NO);
    text(@"末块计时，单位 ms。不含麦克风、功放和空气传播。", x, 248, 12, muted, NO);
    text([NSString stringWithFormat:@"对齐 %.1f   ·   半窗 10.0   ·   板端处理与复测 %@",
          p.delay / 1000., ms(p.boardMs)], mid, 178, 13, ink, NO);
    text([NSString stringWithFormat:@"串口与接收 ≈ %@   ·   接收至绘制 %@",
          ms(p.linkMs), ms((now - p.received) * 1000)], mid, 201, 13, ink, NO);
    text([NSString stringWithFormat:@"时钟对齐误差约 ± %@   ·   不含屏幕扫描", ms(p.uncertainty)], mid, 224, 13, ink, NO);
    text(hold > 0 ? [NSString stringWithFormat:@"音高读数保留 %.0f ms，当前读数距采集 ≈ %@", hold, ms((now - p.acquired) * 1000 + hold)]
                  : @"两条路径并行，不能相加。暂停时保留当时的读数。", mid, 248, 12, muted, NO);
}
- (void)drawRect:(NSRect)dirty {
    const unsigned ink = 0x172b42, muted = 0x526881, colors[] = {0xb73b34, 0x105cc5};
    CGFloat width = self.bounds.size.width, height = self.bounds.size.height;
    [color(0xf6f8fb) setFill]; NSRectFill(self.bounds);
    Pair *data = paused ? frozen : live;
    BOOL visible = online || paused;
    [NSColor.whiteColor setFill]; NSRectFill(NSMakeRect(0,0,width,62));
    [color(0xdbe4ee) setFill]; NSRectFill(NSMakeRect(0,62,width,1));
    [color(online ? 0x158361 : 0x986020) setFill];
    [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(width-338,28,8,8)] fill];
    text(online ? @"ESP32-S3 已连接" : @"开发板未连接", width-322,21,14,ink,YES);
    BOOL listening = diagnostics.musicSelected;
    NSString *tabTitle = listening ? @"播放监测" : @"音高曲线";
    if (![[tabs labelForSegment:0] isEqual:tabTitle]) [tabs setLabel:tabTitle forSegment:0];
    if (!online || paused || !diagnostics.hidden || !scroll.hidden || !total || listening)
        text(!online ? status : paused ? @"已暂停显示，仍在记录" : !diagnostics.hidden ? @"测量数据每 100 ms 更新" :
             !scroll.hidden ? @"每 20 ms 记录有音高的帧" : listening ? @"音高仅供参考，多声部音乐可能无法识别" :
             @"最近 6 秒  /  50 Hz 刷新",360,330,13,muted,NO);
    Pair latest = {0};
    // Hold one simultaneous reading through short gaps between syllables.
    if (visible && (!listening || streaming)) for (int i = Frames - 1; i >= Frames - 7; i--) {
        latest = data[i];
        if (latest.hz[0] || latest.hz[1]) break;
    }
    for (int j = 0; j < 2; j++) {
        CGFloat x = 26 + j * width * 0.345;
        float hz = latest.hz[j];
        if (listening && !j) {
            text(@"音源",x,69,14,muted,YES);
            text(@"Mac 系统音频",x,93,23,ink,YES);
            continue;
        }
        text(j ? (listening ? @"播放音高" : @"修正后输出") : @"原始输入", x, 69, 14, colors[j], YES);
        text(hz ? note(lround(midi(hz))) : @"—", x, 84, 34, colors[j], YES);
        if (hz) text([NSString stringWithFormat:@"%.1f Hz   %+.0f 音分", hz, 100 * (midi(hz) - round(midi(hz)))],
                     x + 95, 98, 16, muted, NO);
    }
    text(listening ? @"输出峰值" : @"实测变化", width * 0.72, 69, 14, muted, YES);
    BOOL both = latest.hz[0] && latest.hz[1];
    NSString *delta = both ? [NSString stringWithFormat:@"%+.0f 音分", 1200 * log2(latest.hz[1] / latest.hz[0])] : @"—";
    if (listening) delta = online && streaming && diagnostics.outputPeak > -139 ?
        [NSString stringWithFormat:@"%.1f dBFS",diagnostics.outputPeak] : @"—";
    text(delta,width * 0.72,88,26,ink,YES);

    Pair frame = visible ? data[Frames - 1] : (Pair){0};
    double hold = latest.hz[0] || latest.hz[1] ? (frame.acquired - latest.acquired) * 1000 : 0;
    if (!listening) [self drawTiming:frame at:paused ? frozenAt : uptime() width:width hold:hold];
    else {
        [color(0xe7eef6) setFill]; NSRectFill(NSMakeRect(0,137,width,139));
        text(streaming ? @"正在传输 Mac 音频" : @"听歌模式已静音",26,153,17,ink,YES);
        text(@"BlackHole 2ch   →   USB   →   ESP32-S3   /   48 kHz 单声道",26,184,14,ink,NO);
        text(@"切回修音模式或关闭窗口，恢复 Mac 原输出设备。",26,227,13,muted,NO);
        CGFloat x = width*0.55, w = width-x-28;
        text(@"实时输出电平",x,153,15,ink,YES);
        [color(0xcbd8e7) setFill]; NSRectFill(NSMakeRect(x,190,w,10));
        [color(0x166adb) setFill];
        if (streaming) NSRectFill(NSMakeRect(x,190,w*fmin(1,fmax(0,(diagnostics.outputLevel+84)/60)),10));
        text([NSString stringWithFormat:@"预缓冲 40 ms    ·    丢包 %u    ·    欠载 %u 次",
              diagnostics.musicDrops,diagnostics.underruns],x,227,13,muted,NO);
    }
    if (!diagnostics.hidden) return;
    if (!scroll.hidden) {
        text(shown ? @"保留最近 1,500 组有声音高。括号为与各自最近半音的偏差，日志时间为 Mac 接收时间。"
                   : @"等待可辨识的输入和输出音高，请持续唱一个音。", 26, height - 33, 13, muted, NO);
        return;
    }
    if (total && !listening && online && !paused) {
        NSArray *row = rows[(total - 1) % LogCapacity];
        text([NSString stringWithFormat:@"%@     %@    →    %@     %@", row[0], row[1], row[2], row[3]],
             360, 330, 12, muted, NO);
    }
    CGFloat left = 70, top = 372, w = width - left - 32, h = height - top - 50;
    [NSColor.whiteColor setFill]; NSRectFill(NSMakeRect(left, top, w, h));
    double low = 128, high = 0;
    if (visible && (!listening || streaming)) for (int i = 0; i < Frames; i++) for (int j = 0; j < 2; j++) {
        if (!data[i].hz[j]) continue;
        double m = midi(data[i].hz[j]);
        low = fmin(low, m); high = fmax(high, m);
    }
    BOOL empty = high == 0;
    if (empty) { low = 48; high = 72; }
    int span = MAX(6, (int)ceil(high - low) + 2);
    int bottom = (int)round((high + low - span) / 2);
    int stride = (int)ceil(span * 22 / h);
    for (int i = 0; i <= span; i++) {
        CGFloat y = top + h - i * h / span;
        BOOL major = (bottom + i) % stride == 0;
        [color(major ? 0xd4deea : 0xedf1f6) setFill]; NSRectFill(NSMakeRect(left, round(y), w, 1));
        if (major) text(note(bottom + i), 23, y - 9, 13, muted, NO);
    }
    for (int i = 0; i <= Seconds; i++) {
        CGFloat x = left + w * i / Seconds;
        [color(0xd4deea) setFill]; NSRectFill(NSMakeRect(round(x), top, 1, h));
        text(i == Seconds ? (paused ? @"暂停" : @"现在") : [NSString stringWithFormat:@"−%d s", Seconds - i], x - 14, top + h + 14, 13, muted, NO);
    }
    if (empty) {
        text(!visible ? @"等待开发板数据" : listening ? (streaming ? @"等待可辨识的旋律" : @"点击右上角「开始听歌」") :
             @"请对着麦克风持续唱一个音", width / 2 - 86, top + h / 2 - 12, 16, ink, YES);
        return;
    }
    for (int j = 0; j < 2; j++) {
        NSBezierPath *path = [NSBezierPath bezierPath];
        path.lineWidth = j ? 2 : 4;
        path.lineJoinStyle = NSLineJoinStyleRound;
        path.lineCapStyle = NSLineCapStyleRound;
        BOOL join = NO;
        for (int i = 0; i < Frames; i++) {
            float hz = data[i].hz[j];
            if (!hz) { join = NO; continue; }
            NSPoint pt = NSMakePoint(left + w * i / (Frames - 1), top + h - (midi(hz) - bottom) * h / span);
            if (!join || fabs(midi(hz) - midi(data[i - 1].hz[j])) > 3) [path moveToPoint:pt];
            [path lineToPoint:pt];
            join = YES;
        }
        [color(colors[j]) setStroke]; [path stroke];
    }
}
@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1060, 730)
            styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
            backing:NSBackingStoreBuffered defer:NO];
        window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameAqua];
        window.releasedWhenClosed = NO;
        window.title = @"ESP32 音频控制台";
        window.contentMinSize = NSMakeSize(1000, 720);
        Scope *scope = [[Scope alloc] initWithFrame:window.contentView.bounds];
        scope.port = argc > 1 ? @(argv[1]) : @"/dev/cu.usbserial-A5069RR4";
        window.contentView = scope;
        window.delegate = scope;
        [window center];
        [window makeKeyAndOrderFront:nil];
        [scope start];
        [NSApp activate];
        [NSApp run];
    }
    return 0;
}
