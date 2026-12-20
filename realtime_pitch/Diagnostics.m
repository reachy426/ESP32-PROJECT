#import "Diagnostics.h"
#include <sys/stat.h>

typedef struct {
    unsigned seq;
    char mode;
    int gain, reason;
    double mic, peak, output, outPeak, noise, corr, limit, cut, frequency;
    unsigned clips, pops, limited, cancellation, trips, rx, tx, late, worst;
    int volume;
    unsigned repaired, drops, underruns;
} Health;

typedef struct { double hz, gain, thd; } Band;

static NSString *number(double v) {
    return isfinite(v) ? [NSString stringWithFormat:@"%.1f", v] : @"—";
}
static NSTextField *label(NSView *parent, CGFloat x, CGFloat y, CGFloat w, CGFloat size, BOOL bold) {
    NSTextField *field = [NSTextField labelWithString:@""];
    field.frame = NSMakeRect(x,y,w,size + 7);
    field.font = [NSFont monospacedDigitSystemFontOfSize:size weight:bold ? NSFontWeightSemibold : NSFontWeightRegular];
    field.textColor = [NSColor colorWithSRGBRed:0.10 green:0.19 blue:0.28 alpha:1];
    [parent addSubview:field];
    return field;
}

@implementation Diagnostics {
    FILE *pitch, *health, *tests;
    NSURL *folder;
    BOOL failed, connected;
    Health h;
    Band bands[12];
    int count;
    unsigned lastSeq, gaps;
    double peak, maxRMS, calibration, gbf, reference, noiseSum, quietMin, quietMax, snr, since;
    int noiseFrames, noiseCount, noiseIndex;
    double ambient[60];
    NSString *previousSweep;
    NSTextField *mode, *level, *status, *readings[10], *results[12], *note, *margin;
    NSButton *mute, *test, *quiet, *calibrate, *a, *b, *down, *up, *open;
    NSSegmentedControl *source;
    NSSlider *volume;
    NSTextField *percent;
    double changedVolume, changedMode;
}

- (BOOL)musicSelected { return source.selectedSegment == 0; }
- (double)outputLevel { return h.output; }
- (double)outputPeak { return h.outPeak; }
- (unsigned)musicDrops { return h.drops; }
- (unsigned)underruns { return h.underruns; }

- (void)startLog {
    NSDateFormatter *fmt = [NSDateFormatter new];
    fmt.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    fmt.dateFormat = @"yyyy-MM-dd_HH-mm-ss-SSS";
    NSURL *root = [NSURL fileURLWithPath:NSFileManager.defaultManager.currentDirectoryPath isDirectory:YES];
    NSURL *logs = [root.URLByDeletingLastPathComponent URLByStandardizingPath];
    logs = [logs URLByAppendingPathComponent:@"log" isDirectory:YES];
    NSString *run = [NSString stringWithFormat:@"%@_%d", [fmt stringFromDate:NSDate.date], NSProcessInfo.processInfo.processIdentifier];
    folder = [logs URLByAppendingPathComponent:run isDirectory:YES];
    failed = ![NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES
             attributes:@{NSFilePosixPermissions:@0700} error:NULL];
    if (failed) return;
    pitch = fopen([folder URLByAppendingPathComponent:@"pitch.csv"].fileSystemRepresentation, "wx");
    health = fopen([folder URLByAppendingPathComponent:@"health.csv"].fileSystemRepresentation, "wx");
    tests = fopen([folder URLByAppendingPathComponent:@"tests.csv"].fileSystemRepresentation, "wx");
    failed = !pitch || !health || !tests;
    if (failed) return;
    fprintf(pitch,"unix_s,seq,mode,gain_db,in_note,in_hz,out_note,out_hz,change_cents,audio_ms,input_to_receive_ms,gaps,block_us,delay_us,filter_us,yin_us,decision_us,shift_us,io_us,tx_us,board_ms,serial_ms,sync_error_ms\n");
    fprintf(health,"unix_s,seq,mode,gain_db,mute_reason,in_rms_dbfs,in_peak_dbfs,out_rms_dbfs,out_peak_dbfs,dsp_noise_dbfs,correlation,limit_db,feedback_cut_db,feedback_hz,clip_samples,pop_candidates,limited_blocks,cancel_blocks,trips,rx_overflows,tx_overflows,late_blocks,worst_us,volume_percent,repaired_samples,music_drops,music_underruns,missing_frames,quiet_dbfs,snr_db,max_rms_spl_db,max_peak_dbfs,cal_offset_db,effective_noise_dbfs\n");
    fprintf(tests,"unix_s,event,hz,transfer_db,thd_h2_h3_percent,gbf_safe_db,reference_db\n");
    [self flush];
}
// Keep the last complete sweep visible across monitor restarts, never as live data.
- (void)loadSweep {
    NSURL *root = folder.URLByDeletingLastPathComponent;
    NSArray *runs = [NSFileManager.defaultManager contentsOfDirectoryAtPath:root.path error:NULL];
    for (NSString *run in [runs sortedArrayUsingSelector:@selector(compare:)].reverseObjectEnumerator) {
        if (run.length < 23 || [run isEqual:folder.lastPathComponent] || [run hasPrefix:@"."]) continue;
        NSURL *url = [[root URLByAppendingPathComponent:run] URLByAppendingPathComponent:@"tests.csv"];
        FILE *file = fopen(url.fileSystemRepresentation,"r");
        if (!file) continue;
        char line[192];
        Band saved[12];
        int n = 0;
        double safe;
        while (fgets(line,sizeof line,file)) {
            Band item;
            if (sscanf(line,"%*f,band,%lf,%lf,%lf,%lf",&item.hz,&item.gain,&item.thd,&safe)!=4) continue;
            if (item.hz==120) n = 0;
            if (n<12) saved[n++]=item;
            if (n==12 && item.hz==7200) {
                memcpy(bands,saved,sizeof saved);
                gbf=safe;
                count=n;
            }
        }
        fclose(file);
        if (count) {
            previousSweep = [NSString stringWithFormat:@"上次测试 %@（-- 为无效）",[run substringToIndex:19]];
            [self renderBands];
            return;
        }
    }
}
- (void)flush {
    if (!failed && (fflush(pitch) || fflush(health) || fflush(tests) || ferror(pitch) || ferror(health) || ferror(tests))) {
        failed = YES;
        open.title = @"日志写入失败";
    }
}
- (void)finish {
    if (pitch) fclose(pitch);
    if (health) fclose(health);
    if (tests) fclose(tests);
    pitch = health = tests = NULL;
}
- (void)record:(unsigned)seq mode:(char)route gain:(int)gain input:(float)input output:(float)output names:(NSArray<NSString *> *)names
         audio:(double)audio receipt:(double)receipt stages:(NSString *)stages {
    if (lastSeq && seq > lastSeq) gaps += seq - lastSeq - 1;
    lastSeq = seq;
    if (failed) return;
    fprintf(pitch,"%.3f,%u,%c,%d,%s,%.2f,%s,%.2f,%.2f,%.3f,%.3f,%u,%s\n",
            NSDate.date.timeIntervalSince1970,seq,route,gain,names[0].UTF8String,input,
            names[1].UTF8String,output,input && output ? 1200*log2(output/input) : NAN,
            audio,receipt,gaps,stages.UTF8String);
    if (seq % 10 == 0) [self flush];
}
- (NSButton *)button:(NSString *)title on:(NSView *)view x:(CGFloat)x y:(CGFloat)y width:(CGFloat)w tag:(NSInteger)tag {
    NSButton *button = [NSButton buttonWithTitle:title target:self action:@selector(action:)];
    button.frame = NSMakeRect(x,y,w,32);
    button.tag = tag;
    [view addSubview:button];
    return button;
}
- (BOOL)isFlipped { return YES; }
- (instancetype)initWithFrame:(NSRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    calibration = reference = snr = gbf = NAN;
    maxRMS = peak = -140;
    [self startLog];
    CGFloat width = frame.size.width;
    _transport = [[NSView alloc] initWithFrame:NSMakeRect(0,0,width,64)];
    _transport.autoresizingMask = NSViewWidthSizable;
    source = [NSSegmentedControl segmentedControlWithLabels:@[@"听歌模式", @"修音模式"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(selectMode:)];
    source.controlSize = NSControlSizeLarge;
    source.font = [NSFont systemFontOfSize:15 weight:NSFontWeightSemibold];
    source.frame = NSMakeRect(22,11,278,42);
    source.selectedSegment = 1;
    source.selectedSegmentBezelColor = NSColor.systemBlueColor;
    [source setImage:[NSImage imageWithSystemSymbolName:@"headphones" accessibilityDescription:nil] forSegment:0];
    [source setImage:[NSImage imageWithSystemSymbolName:@"mic.fill" accessibilityDescription:nil] forSegment:1];
    [_transport addSubview:source];
    label(_transport,330,21,66,14,YES).stringValue = @"输出音量";
    volume = [NSSlider sliderWithValue:0 minValue:0 maxValue:100 target:self action:@selector(setOutput:)];
    volume.frame = NSMakeRect(403,20,196,24);
    volume.continuous = YES;
    volume.accessibilityLabel = @"输出音量百分比";
    volume.toolTip = @"仅调整扬声器输出，不改变麦克风增益。声学测试使用固定电平。";
    [_transport addSubview:volume];
    percent = label(_transport,608,21,52,14,YES);
    mute = [self button:@"紧急静音  Esc" on:_transport x:width-167 y:12 width:146 tag:'M'];
    mute.controlSize = NSControlSizeLarge;
    mute.frame = NSMakeRect(width-167,12,146,40);
    mute.autoresizingMask = NSViewMinXMargin;
    _controls = [[NSView alloc] initWithFrame:NSMakeRect(0,0,width,42)];
    _controls.autoresizingMask = NSViewWidthSizable;
    a = [self button:@"A  旁路" on:_controls x:21 y:5 width:80 tag:'A'];
    b = [self button:@"B  修音" on:_controls x:102 y:5 width:80 tag:'B'];
    down = [self button:@"−" on:_controls x:203 y:5 width:32 tag:'-'];
    level = label(_controls,240,10,124,13,YES);
    up = [self button:@"+" on:_controls x:355 y:5 width:32 tag:'+'];
    mode = label(_controls,410,10,341,13,YES);
    open = [self button:failed ? @"日志写入失败" : @"打开日志" on:_controls x:width-237 y:5 width:108 tag:'L'];
    open.autoresizingMask = NSViewMinXMargin;
    mute.bezelColor = NSColor.systemRedColor;
    mute.keyEquivalent = @"\033";
    label(self,24,2,445,16,YES).stringValue = @"信号与保护   /   100 ms 统计";
    label(self,500,2,450,16,YES).stringValue = @"开环测试   /   扬声器 → 房间 → 麦克风";
    for (int i=0;i<10;i++) readings[i] = label(self,24,32 + 23*i,468,13,NO);
    quiet = [self button:@"测底噪 3 秒" on:self x:20 y:265 width:120 tag:'N'];
    calibrate = [self button:@"校准声压" on:self x:143 y:265 width:106 tag:'C'];
    test = [self button:@"播放低电平测试音…" on:self x:496 y:28 width:183 tag:'T'];
    note = label(self,687,35,252,12,NO);
    label(self,500,65,445,13,YES).stringValue = @"频率             相对 1 kHz          传递增益           THD (H2+H3)";
    for (int i=0;i<12;i++) {
        results[i] = label(self,500,88+17*i,450,12,NO);
        results[i].font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    }
    margin = label(self,500,299,460,13,YES);
    status = label(self,24,328,922,12,NO);
    status.stringValue = @"A/B 共用增益、防啸叫和峰值保护。测试前请静音。若失控，立即断开功放电源或 USB。";
    if (!failed) [self loadSweep];
    [self connected:NO];
    return self;
}
- (void)connected:(BOOL)value {
    connected = value;
    if (!connected && noiseFrames) {
        noiseFrames = 0;
        status.stringValue = @"测量中断，请重新连接开发板。";
    }
    BOOL current = connected && h.mode && uptimeNow() - since < 0.65;
    BOOL silent = current && h.mode == 'M';
    BOOL running = current && (h.mode == 'A' || h.mode == 'B');
    if (current && uptimeNow() - changedMode > 0.4) {
        if (h.mode == 'P') source.selectedSegment = 0;
        else if (running) source.selectedSegment = 1;
    }
    BOOL music = self.musicSelected;
    source.enabled = current && h.mode != 'T' && !noiseFrames && uptimeNow() - changedMode > 0.3;
    volume.enabled = current && h.mode != 'T';
    if (!current) percent.stringValue = @"—";
    else if (uptimeNow() - changedVolume > 0.35) {
        volume.intValue = h.volume;
        percent.stringValue = [NSString stringWithFormat:@"%d%%",h.volume];
    }
    a.enabled = b.enabled = running && !music;
    a.bezelColor = running && h.mode == 'A' ? NSColor.systemBlueColor : nil;
    b.bezelColor = running && h.mode == 'B' ? NSColor.systemBlueColor : nil;
    up.enabled = !music && (running || silent) && h.gain < (h.reason > 1 ? 3 : 9);
    down.enabled = !music && (running || silent) && h.gain > 0;
    test.enabled = quiet.enabled = calibrate.enabled = silent && !music && !noiseFrames;
    mute.enabled = connected;
    mute.title = silent ? (music ? @"开始听歌" : @"恢复修音") : @"紧急静音  Esc";
    mute.keyEquivalent = silent ? @"" : @"\033";
    mute.bezelColor = silent ? NSColor.systemBlueColor : NSColor.systemRedColor;
    if (!current) {
        if (!self.hidden) {
            for (int i = 0; i < 10; i++) readings[i].stringValue = @"";
            readings[0].stringValue = @"等待测量数据";
        }
        mode.stringValue = value ? @"等待板端状态" : @"已断开 · 状态未知";
        level.stringValue = @"增益 —";
        return;
    }
    level.stringValue = music ? @"麦克风已关闭" : [NSString stringWithFormat:@"麦克风 +%d dB",h.gain];
    if (music) {
        mode.stringValue = silent ? @"已静音 · 点「开始听歌」播放 Mac 声音" :
            h.mode == 'P' ? @"Mac 系统音频  →  ESP32-S3" : @"正在切换音源";
        return;
    }
    NSArray *causes = @[@"静音",@"已静音 · 点击右上角「恢复修音」",@"反馈保护 · 已静音，低增益恢复",@"过载保护 · 已静音，低增益恢复",@"处理超时 · 已静音，低增益恢复"];
    mode.stringValue = silent ? causes[MIN(MAX(h.reason,0),4)] : h.mode == 'T' ? @"开环测试中 · 麦克风已旁路断开" :
        [NSString stringWithFormat:@"%c  %@  ·  %@", h.mode, h.mode=='A' ? @"等延时旁路" : @"修音 / 回声抑制 / 降噪", h.cut>0 ? @"抑制中" : @"保护开启"];
}
static double uptimeNow(void) { return NSProcessInfo.processInfo.systemUptime; }
- (void)setOutput:(NSSlider *)sender {
    int value = (int)lround(sender.doubleValue);
    if (value == h.volume && uptimeNow() - changedVolume > 0.35) return;
    if (!self.sendVolume(value)) {
        percent.stringValue = @"未发送";
        return;
    }
    changedVolume = uptimeNow();
    percent.stringValue = [NSString stringWithFormat:@"%d%%",value];
}
- (void)selectMode:(NSSegmentedControl *)sender {
    BOOL music = self.musicSelected;
    changedMode = uptimeNow();
    if (h.mode == 'M') {
        if (!music) self.send('D');
    } else if (music != (h.mode == 'P')) {
        if (!self.send(music ? 'P' : 'R')) sender.selectedSegment = !sender.selectedSegment;
    }
    [self connected:connected];
    self.superview.needsDisplay = YES;
}
- (void)action:(NSButton *)button {
    int cmd = (int)button.tag;
    if (cmd == 'L') { [NSWorkspace.sharedWorkspace openURL:folder]; return; }
    if (cmd == 'N') {
        noiseFrames = 30;
        noiseSum = 0;
        quietMin = 0;
        quietMax = -140;
        status.stringValue = @"正在测量底噪，请保持安静 3 秒。";
        [self connected:connected];
        return;
    }
    if (cmd == 'C') {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"输入同位置参考声级计读数（dB SPL）";
        alert.informativeText = @"使用稳定的校准音和不加权声级计，确认时读取当前 100 ms 麦克风 RMS。没有参考仪器请取消，不能用 dBFS 代替声压。";
        NSTextField *field = [[NSTextField alloc] initWithFrame:NSMakeRect(0,0,200,26)];
        alert.accessoryView = field;
        [alert addButtonWithTitle:@"取消"]; [alert addButtonWithTitle:@"按此读数校准"];
        [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result){
            if (result != NSAlertSecondButtonReturn) return;
            double ref = field.doubleValue;
            if (!self->connected || self->h.mode!='M' || ref<40 || ref>125 || self->h.mic < -85 || self->h.peak >= -0.1) {
                self->status.stringValue = @"校准失败：需静音、稳定且未削波的信号，参考值 40–125 dB SPL。"; return;
            }
            self->calibration = ref-self->h.mic;
            self->maxRMS = self->h.mic;
            if (!self->failed) fprintf(self->tests,"%.3f,calibration,,,,,%.2f\n",NSDate.date.timeIntervalSince1970,ref);
            self->status.stringValue = @"已按参考值校准。最大声压从本次校准开始统计。";
        }];
        return;
    }
    if (cmd == 'T') {
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"播放 9.6 秒分频测试音？";
        alert.informativeText = @"先调低功放音量，远离耳朵，保持周围安静。测试时关闭麦克风回放，完成后仍静音。Esc 可中止。测量包含房间影响，离散频点无法排除窄带啸叫。";
        [alert addButtonWithTitle:@"取消"]; [alert addButtonWithTitle:@"开始测试"];
        [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse result){
            if (result == NSAlertSecondButtonReturn && self->connected && self->h.mode=='M') {
                self->count = 0; self->gbf = NAN;
                self->previousSweep = nil;
                [self renderBands];
                if (!self.send('T')) self->status.stringValue = @"测试指令发送失败";
            }
        }];
        return;
    }
    if (cmd == 'M' && h.mode == 'M' && connected && uptimeNow() - since < 0.65) {
        cmd = self.musicSelected ? 'P' : 'R';
        changedMode = uptimeNow();
    }
    if (cmd == '+' || cmd == '-') cmd = '0' + h.gain + (cmd == '+' ? 1 : -1);
    if (!self.send(cmd)) status.stringValue = @"串口指令失败。紧急情况请直接断开功放电源。";
}
- (void)renderBands {
    double base = NAN;
    for(int i=0;i<count;i++) if (bands[i].hz==1000) base=bands[i].gain;
    for(int i=0;i<12;i++) {
        if (i>=count) { results[i].stringValue=@""; continue; }
        Band v = bands[i];
        char relative[32]="--", gain[32]="--", thd[32]="--";
        if (isfinite(v.gain-base)) snprintf(relative,sizeof relative,"%+.1f dB",v.gain-base);
        if (isfinite(v.gain)) snprintf(gain,sizeof gain,"%+.1f dB",v.gain);
        if (isfinite(v.thd)) snprintf(thd,sizeof thd,"%.2f %%",v.thd);
        results[i].stringValue = [NSString stringWithFormat:@"%4.0f Hz      %-14s %-14s %s",v.hz,relative,gain,thd];
    }
    margin.stringValue = isfinite(gbf) ? [NSString stringWithFormat:@"估计反馈前增益 %.1f dB（已留 6 dB，非保证）",gbf] : @"反馈前增益 —   有效频点不足或尚未测量";
}
- (void)consume:(const char *)line {
    if (!strncmp(line,"BAND,",5)) {
        int i,n; Band v; double safe;
        if (sscanf(line,"BAND,%d,%d,%lf,%lf,%lf,%lf",&i,&n,&v.hz,&v.gain,&v.thd,&safe)!=6 || i<0 || i>=n || n>12) return;
        if (!i) { count=0; previousSweep=nil; }
        if (i!=count) { status.stringValue=@"测试数据丢失，请重测"; return; }
        bands[count++] = v;
        gbf = count==n ? safe : NAN;
        if (!failed) fprintf(tests,"%.3f,band,%.1f,%.2f,%.3f,%.2f,\n",NSDate.date.timeIntervalSince1970,v.hz,v.gain,v.thd,safe);
        [self flush]; [self renderBands];
        return;
    }
    Health v;
    if (sscanf(line,"Q,%u,%c,%d,%d,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%lf,%u,%u,%u,%u,%u,%u,%u,%u,%u,%d,%u,%u,%u",
               &v.seq,&v.mode,&v.gain,&v.reason,&v.mic,&v.peak,&v.output,&v.outPeak,&v.noise,&v.corr,
               &v.limit,&v.cut,&v.frequency,&v.clips,&v.pops,&v.limited,&v.cancellation,&v.trips,&v.rx,&v.tx,&v.late,&v.worst,
               &v.volume,&v.repaired,&v.drops,&v.underruns)!=26) return;
    if (h.seq && v.seq < h.seq) {
        reference = calibration = NAN;
        noiseCount = noiseIndex = 0;
        maxRMS = peak = -140;
        noiseFrames = 0;
    }
    h=v;
    since=uptimeNow();
    peak=fmax(peak,h.peak); maxRMS=fmax(maxRMS,h.mic);
    if (noiseFrames && h.mode!='M') { noiseFrames=0; status.stringValue=@"底噪测量中止，请先静音。"; }
    if (noiseFrames) {
        noiseSum += pow(10,h.mic/10);
        quietMin = fmin(quietMin,h.mic);
        quietMax = fmax(quietMax,h.mic);
        if (--noiseFrames==0) {
            double measured=10*log10(noiseSum/30);
            BOOL stable=quietMax-quietMin<=10 && measured > -130;
            if (stable) {
                reference=measured;
                status.stringValue=[NSString stringWithFormat:@"安静段基准 %.1f dBFS，信噪比按扣除底噪功率估计。",reference];
            } else {
                status.stringValue=@"底噪样本波动超过 10 dB 或无信号，未更新基准。请在安静时重测。";
            }
            if (!failed) fprintf(tests,"%.3f,%s,,,,,%.2f\n",NSDate.date.timeIntervalSince1970,
                                 stable ? "noise" : "noise_rejected",measured);
        }
    }
    // Firmware suspends its noise tracker while muted. Use the quietest
    // decile of recent mic levels rather than interpreting digital zero as noise.
    if (h.mode != 'T' && h.mode != 'P' && h.mic > -139) {
        ambient[noiseIndex] = h.mic;
        noiseIndex = (noiseIndex + 1) % 60;
        if (noiseCount < 60) noiseCount++;
    }
    BOOL useAmbient = h.mode=='M' || h.mode=='T' || h.noise <= -139;
    double floor = useAmbient ? NAN : h.noise;
    if (isfinite(reference)) floor = reference;
    else if (useAmbient && noiseCount >= 20) {
        double levels[60];
        memcpy(levels,ambient,noiseCount*sizeof(double));
        qsort_b(levels,noiseCount,sizeof(double),^int(const void *left,const void *right) {
            double x=*(const double *)left,y=*(const double *)right;
            return (x>y)-(x<y);
        });
        floor = levels[noiseCount / 10];
    }
    double ratio = pow(10,(h.mic-floor)/10)-1;
    snr = ratio>0 && floor > -139 ? 10*log10(ratio) : NAN;
    if (!failed) {
        fprintf(health,"%.3f,%s,%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",NSDate.date.timeIntervalSince1970,line+2,gaps,reference,snr,maxRMS+calibration,peak,calibration,floor);
        [self flush];
    }
    [self connected:connected];
    if (self.hidden) return;
    readings[0].stringValue=[NSString stringWithFormat:@"输入 RMS %.1f   /   峰值 %.1f   /   历史峰值 %.1f dBFS",h.mic,h.peak,peak];
    readings[1].stringValue=h.outPeak<=-139 ? @"输出静音   ·   上限 −24.1 dBFS" :
        [NSString stringWithFormat:@"输出 RMS %.1f   /   峰值 %.1f dBFS   ·   上限 −24.1 dBFS",h.output,h.outPeak];
    readings[2].stringValue=[NSString stringWithFormat:@"底噪 %@ dBFS（%@）   ·   信噪比 ≈ %@ dB",number(floor),isfinite(reference)?@"安静段":useAmbient?@"低分位估算":@"估算",number(snr)];
    readings[3].stringValue=isfinite(calibration)?[NSString stringWithFormat:@"声压 %.1f   /   最大 %.1f dB SPL（100 ms RMS）",h.mic+calibration,maxRMS+calibration]:@"最大声压 —   未校准，需参考声级计";
    readings[4].stringValue=[NSString stringWithFormat:@"反馈抑制 %.1f dB   /   %.0f Hz   ·   限幅衰减 %.1f dB",h.cut,h.frequency,h.limit];
    readings[5].stringValue=[NSString stringWithFormat:@"输入削波 %u 点   ·   疑似爆音 %u 块   ·   限幅 %u 块",h.clips,h.pops,h.limited];
    readings[6].stringValue=[NSString stringWithFormat:@"输入输出相关 %@   ·   叠加相消 > 6 dB：%u 块",number(h.corr),h.cancellation];
    readings[7].stringValue=[NSString stringWithFormat:@"I²S 接收 / 发送溢出 %u / %u   ·   串口缺帧 %u",h.rx,h.tx,gaps];
    readings[8].stringValue=[NSString stringWithFormat:@"最慢 %.3f ms / 2 ms   ·   超时 %u 块   ·   保护静音 %u 次",h.worst/1000.,h.late,h.trips];
    readings[9].stringValue=[NSString stringWithFormat:@"尖峰修复 %u 点   ·   音乐丢包 %u   /   欠载 %u 次",h.repaired,h.drops,h.underruns];
    if (h.mode=='P') {
        readings[0].stringValue=@"听歌模式 · 麦克风不参与播放";
        for (int i=2; i<=6; i++) readings[i].stringValue=@"";
    }
    note.stringValue=h.mode=='T'?@"测试中，按 Esc 停止":previousSweep ?: (h.mode=='M'?@"已静音；-- 表示信号不足":@"先静音再测；-- 表示信号不足");
    if (!count) [self renderBands];
}
@end
