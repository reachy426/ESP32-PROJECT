#include "lab.h"

#include <CoreGraphics/CoreGraphics.h>
#include <CoreText/CoreText.h>
#include <ImageIO/CGImageDestination.h>
#include <stdarg.h>
#include <stdbool.h>
#include <string.h>

enum { LEFT, CENTER, RIGHT };
enum { BLUE = 0x1565c0, RED = 0xe57373, ORANGE = 0xef6c00, GRAY = 0xb0b0b0,
       GRID = 0xdddddd, LIMIT = 0xd32f2f };

static const char before[] = "修前（检测到的音高）";
static const char after[] = "修后（检测到的音高）";
static const char target[] = "目标音（12 平均律半音）";

static void fill(CGContextRef c, unsigned rgb)
{
    CGContextSetRGBFillColor(c, (rgb >> 16) / 255., ((rgb >> 8) & 255) / 255.,
                             (rgb & 255) / 255., 1);
}

static CGContextRef canvas(int width, int height)
{
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, width, height, 8, 0, space,
                                          kCGImageAlphaNoneSkipLast);
    CGColorSpaceRelease(space);
    if (!c) {
        fprintf(stderr, "Cannot create %d x %d plot\n", width, height);
        exit(EXIT_FAILURE);
    }
    fill(c, 0xffffff);
    CGContextFillRect(c, CGRectMake(0, 0, width, height));
    CGContextSetLineJoin(c, kCGLineJoinRound);
    return c;
}

static void save_png(CGContextRef c, const char *path)
{
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path,
                                                          strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    CFRelease(url);
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    if (dest && image)
        CGImageDestinationAddImage(dest, image, NULL);
    if (!dest || !image || !CGImageDestinationFinalize(dest)) {
        fprintf(stderr, "Cannot write %s\n", path);
        exit(EXIT_FAILURE);
    }
    CGImageRelease(image);
    CFRelease(dest);
}

static void label(CGContextRef c, double x, double y, int align, double size,
                  int bold, unsigned color, const char *fmt, ...)
{
    char text[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    CFStringRef s = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
    CTFontRef font = CTFontCreateWithName(bold ? CFSTR("PingFangSC-Semibold") :
                                                CFSTR("PingFangSC-Regular"), size, NULL);
    const void *keys[] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName };
    const void *values[] = { font, kCFBooleanTrue };
    CFDictionaryRef attrs = CFDictionaryCreate(NULL, keys, values, 2,
                                              &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFAttributedStringRef str = CFAttributedStringCreate(NULL, s, attrs);
    CTLineRef line = CTLineCreateWithAttributedString(str);
    CGFloat ascent, descent;
    double width = CTLineGetTypographicBounds(line, &ascent, &descent, NULL);
    if (align == CENTER) x -= width / 2;
    if (align == RIGHT) x -= width;
    fill(c, color);
    CGContextSetTextMatrix(c, CGAffineTransformIdentity);
    CGContextSetTextPosition(c, x, y - (ascent - descent) / 2);
    CTLineDraw(line, c);
    CFRelease(line);
    CFRelease(str);
    CFRelease(attrs);
    CFRelease(font);
    CFRelease(s);
}

static void vertical_label(CGContextRef c, double x, double y, double size, const char *text)
{
    CGContextSaveGState(c);
    CGContextTranslateCTM(c, x, y);
    CGContextRotateCTM(c, acos(0));
    label(c, 0, 0, CENTER, size, 0, 0, "%s", text);
    CGContextRestoreGState(c);
}

static void stroke(CGContextRef c, unsigned rgb, double width, double dash)
{
    CGContextSetRGBStrokeColor(c, (rgb >> 16) / 255., ((rgb >> 8) & 255) / 255.,
                               (rgb & 255) / 255., 1);
    CGContextSetLineWidth(c, width);
    CGFloat pattern[] = { dash, dash < 3 ? 3 : dash * .5 };
    CGContextSetLineDash(c, 0, dash > 0 ? pattern : NULL, dash > 0 ? 2 : 0);
    CGContextStrokePath(c);
}

static void line(CGContextRef c, double x, double y, double x2, double y2,
                 unsigned rgb, double width, double dash)
{
    CGContextMoveToPoint(c, x, y);
    CGContextAddLineToPoint(c, x2, y2);
    stroke(c, rgb, width, dash);
}

static void legend_box(CGContextRef c, double x, double y, double w, double h)
{
    CGRect box = CGRectMake(x, y, w, h);
    fill(c, 0xffffff);
    CGContextFillRect(c, box);
    CGContextAddRect(c, box);
    stroke(c, 0xcccccc, 1.5, 0);
}

static void note_label(CGContextRef c, double x, double y, int midi, int heading, double size)
{
    static const char *const names[] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
    label(c, x, y, heading ? CENTER : RIGHT, size, heading, heading ? 0xb45309 : 0,
          "%s%d", names[midi % 12], midi / 12 - 1);
}

// Store paths in seconds and MIDI so each trace can be used at both resolutions.
static CGPathRef trace(const Track *track, int steps)
{
    CGMutablePathRef path = CGPathCreateMutable();
    const double *v = steps ? track->target : track->f0;
    for (int i = 0; i < track->n; ++i) {
        if (v[i] <= 0) continue;
        double t = .010 + i * .002;
        double m = steps ? v[i] : 69 + 12 * log2(v[i] / 440);
        if (!i || v[i - 1] <= 0) {
            CGPathMoveToPoint(path, NULL, t, m);
        } else if (!steps) {
            CGPathAddLineToPoint(path, NULL, t, m);
        } else {
            if (v[i - 1] != m) {
                CGPathAddLineToPoint(path, NULL, t - .001, v[i - 1]);
                CGPathAddLineToPoint(path, NULL, t - .001, m);
            }
            if (i + 1 == track->n || v[i + 1] <= 0)
                CGPathAddLineToPoint(path, NULL, t, m);
        }
    }
    return path;
}

static void curve(CGContextRef c, CGPathRef path, CGAffineTransform map,
                  unsigned color, double width, double dash)
{
    // Transform the path, not the pen or the dash lengths.
    CGContextSaveGState(c);
    CGContextConcatCTM(c, map);
    CGContextAddPath(c, path);
    CGContextRestoreGState(c);
    stroke(c, color, width, dash);
}

static const struct { const char *name; double start, end; } noise[] = {
    { "气声s", .04, .19 }, { "吸气", .25, .54 }, { "呼气", 6.70, 7.00 }
};

static void pitch_panel(CGContextRef c, const Result *r, CGPathRef pre, CGPathRef post,
                        CGPathRef goal, int overview)
{
    double w = overview ? 1900 : 1326, h = overview ? 322 : 420;
    int breath = overview && !strcmp(r->name, "breath");
    CGRect bounds = CGPathGetBoundingBox(goal);
    int lo = CGRectIsNull(bounds) ? 47 : (int)CGRectGetMinY(bounds) - 1;
    int hi = CGRectIsNull(bounds) ? 56 : (int)CGRectGetMaxY(bounds) + 1;
    bounds = CGRectUnion(bounds, CGPathGetBoundingBox(pre));
    bounds = CGRectUnion(bounds, CGPathGetBoundingBox(post));
    double start = CGRectGetMinX(bounds), end = CGRectGetMaxX(bounds);
    if (overview) {
        for (int k = 0; k < r->count; ++k) {
            start = fmin(start, r->notes[k].start);
            end = fmax(end, r->notes[k].end);
        }
    }
    if (breath) {
        start = fmin(start, noise[0].start);
        end = fmax(end, noise[2].end);
    }
    if (!(end > start)) {
        start = 0;
        end = fmax(1, r->pre.n * .002);
    }
    double margin = (end - start) * .05;
    start -= margin;
    end += margin;
    double ymin = lo - (overview ? .5 : .4), ymax = hi + (overview ? .75 : .4);
    double sx = w / (end - start), sy = h / (ymax - ymin);
    CGAffineTransform map = CGAffineTransformMake(sx, 0, 0, sy, -start * sx, -ymin * sy);

    if (overview) {
        for (int k = 0; k < r->count; ++k) {
            const Note *note = &r->notes[k];
            double x = (note->start - start) * sx, span = (note->end - note->start) * sx;
            if (k % 2 == 0) {
                fill(c, 0xf6f8f9);
                CGContextFillRect(c, CGRectMake(x, 0, span, h));
            }
            line(c, x, 0, x, h, 0xbac8ce, 1.4, 1.5);
            int m = nearest_scale_note(note->midi + note->offset / 100);
            note_label(c, x + span / 2, h - 11, m, 1, 16);
        }
    }
    for (int m = lo; m <= hi; ++m) {
        double y = (m - ymin) * sy;
        line(c, 0, y, w, y, GRID, 1, 0);
        line(c, -6, y, 0, y, 0, 1.5, 0);
        note_label(c, -13, y, m, 0, overview ? 17 : 13);
    }
    for (int t = (int)ceil(start); t <= end; ++t) {
        double x = (t - start) * sx;
        if (!overview) line(c, x, 0, x, h, GRID, 1, 0);
        line(c, x, -6, x, 0, 0, 1.5, 0);
        label(c, x, -20, CENTER, overview ? 20 : 18, 0, 0, "%d", t);
    }
    vertical_label(c, overview ? -69 : -57, h / 2, overview ? 21 : 18, "音高（音名）");
    if (!overview || breath)
        label(c, w / 2, -49, CENTER, overview ? 21 : 18, 0, 0, "时间 (s)");

    CGContextSaveGState(c);
    CGContextClipToRect(c, CGRectMake(0, 0, w, h));
    if (overview) {
        CGContextSetAlpha(c, .28);
        curve(c, goal, map, 0xff9800, 11.5, 0);
        CGContextSetAlpha(c, 1);
        curve(c, goal, map, ORANGE, 4, 14);
        CGContextSetAlpha(c, .9);
        curve(c, pre, map, RED, 3.1, 0);
        CGContextSetAlpha(c, 1);
        curve(c, post, map, BLUE, 4.6, 0);
    } else {
        curve(c, pre, map, 0xa6a6a6, 1.8, 0);
        curve(c, goal, map, 0xff7f0e, 2.7, 10);
        curve(c, post, map, 0x1f77b4, 2.4, 0);
    }
    if (breath) {
        for (int i = 0; i < 3; ++i) {
            double x = (noise[i].start - start) * sx, span = (noise[i].end - noise[i].start) * sx;
            fill(c, 0x2e7d32);
            CGContextSetAlpha(c, .16);
            CGContextFillRect(c, CGRectMake(x, 0, span, h));
            CGContextSetAlpha(c, 1);
            label(c, x + span / 2, .8 * sy + 9, CENTER, 17, 1, 0x1b5e20, "%s", noise[i].name);
        }
    }
    CGContextRestoreGState(c);
    CGContextAddRect(c, CGRectMake(0, 0, w, h));
    stroke(c, 0, 1.5, 0);
    if (!overview) {
        label(c, w / 2, h + 21, CENTER, 22, 0, 0, "%s.wav — 修音前后音高对比", r->name);
        legend_box(c, w - 228, h - 81, 220, 73);
        line(c, w - 221, h - 21, w - 190, h - 21, 0xa6a6a6, 1.8, 0);
        line(c, w - 221, h - 45, w - 190, h - 45, 0xff7f0e, 2.7, 10);
        line(c, w - 221, h - 68, w - 190, h - 68, 0x1f77b4, 2.4, 0);
        label(c, w - 179, h - 21, LEFT, 14.5, 0, 0, "%s", before);
        label(c, w - 179, h - 45, LEFT, 14.5, 0, 0, "%s", target);
        label(c, w - 179, h - 68, LEFT, 14.5, 0, 0, "%s", after);
    }
}

static void summary_panel(CGContextRef c, const Result results[4], int maximum)
{
    double w = 908, h = 514, peak = 10;
    for (int i = 0; i < 4; ++i) {
        const double *v = maximum ? results[i].max : results[i].mean;
        peak = fmax(peak, fmax(v[0], v[1]));
    }
    double top = peak * 1.28, scale = h / top;
    double tick = top > 40 ? 10 : top > 20 ? 5 : 2;
    for (double t = 0; t <= top; t += tick) {
        double y = t * scale;
        line(c, 0, y, w, y, GRID, 1, 0);
        line(c, -6, y, 0, y, 0, 1.5, 0);
        label(c, -13, y, RIGHT, 20, 0, 0, "%.0f", t);
    }
    vertical_label(c, -62, h / 2, 21, maximum ? "稳态最大残差（cents，越小越好）" :
                                                "稳态平均残差（cents，越小越好）");
    label(c, w / 2, h + 25, CENTER, 26, 1, 0, "修音前后%s残差对比", maximum ? "最大" : "平均");
    double step = w / 4.092, bw = .36 * step;
    for (int i = 0; i < 4; ++i) {
        const Result *r = &results[i];
        const double *v = maximum ? r->max : r->mean;
        double x = w / 2 + (i - 1.5) * step;
        line(c, x, -6, x, 0, 0, 1.5, 0);
        label(c, x, -23, CENTER, 21, 0, 0, "%s.wav", r->name);
        for (int j = 0; j < 2; ++j) {
            double left = x + (j - 1) * bw;
            double height = isfinite(v[j]) ? v[j] * scale : 0;
            fill(c, j ? BLUE : GRAY);
            CGContextFillRect(c, CGRectMake(left, 0, bw, height));
            label(c, left + bw / 2, height + 16, CENTER, 18, 0, 0, "%.1f", v[j]);
        }
        if (isfinite(v[0]) && isfinite(v[1])) {
            double reduction = v[0] > 0 ? (1 - v[1] / v[0]) * 100 : 0;
            double y = fmax(v[0], v[1]) * scale + .07 * h + 8;
            if (reduction > 20 && v[0] - v[1] > 5)
                label(c, x, y, CENTER, 19, 1, 0x2e7d32, "↓%.0f%%", reduction);
            else
                label(c, x, y, CENTER, 19, 1, 0x666666, "基本不变");
        }
    }
    line(c, 0, 10 * scale, w, 10 * scale, LIMIT, 2.7, 10);
    CGContextAddRect(c, CGRectMake(0, 0, w, h));
    stroke(c, 0, 1.5, 0);
    legend_box(c, w - 207, h - 100, 198, 91);
    line(c, w - 199, h - 26, w - 164, h - 26, LIMIT, 2.7, 10);
    label(c, w - 151, h - 26, LEFT, 18, 0, 0, "验收线 10 cents");
    for (int j = 0; j < 2; ++j) {
        double y = h - 54 - j * 28;
        fill(c, j ? BLUE : GRAY);
        CGContextFillRect(c, CGRectMake(w - 199, y - 7, 35, 14));
        label(c, w - 151, y, LEFT, 18, 0, 0, "%s", j ? "修后" : "修前");
    }
}

void plots(const Result results[4])
{
    static const char *const tags[] = { "（原本唱准）", "（轻度跑调 20–35 音分）",
                                        "（严重跑调 60–90 音分）", "（clean + 呼吸/气声/底噪）" };
    CGContextRef overview = canvas(2010, 1835);
    label(overview, 1005, 1805, CENTER, 30, 1, 0,
          "修音前后音高对比总览 V2（12 平均律：相对下方半音 >50 音分向上修，<50 音分向下修）");
    line(overview, 520, 1767, 565, 1767, ORANGE, 4, 14);
    label(overview, 580, 1767, LEFT, 22, 0, 0, "%s", target);
    line(overview, 880, 1767, 925, 1767, RED, 3.1, 0);
    label(overview, 940, 1767, LEFT, 22, 0, 0, "%s", before);
    line(overview, 1200, 1767, 1245, 1767, BLUE, 4.6, 0);
    label(overview, 1260, 1767, LEFT, 22, 0, 0, "%s", after);

    for (int i = 0; i < 4; ++i) {
        const Result *r = &results[i];
        CGPathRef pre = trace(&r->pre, 0), post = trace(&r->post, 0), goal = trace(&r->pre, 1);
        CGContextRef single = canvas(1430, 546);
        CGContextTranslateCTM(single, 85, 77);
        pitch_panel(single, r, pre, post, goal, 0);
        char path[128];
        snprintf(path, sizeof path, "out/%s_pitch.png", r->name);
        save_png(single, path);

        CGContextSaveGState(overview);
        CGContextTranslateCTM(overview, 95, 1321 - i * 413);
        label(overview, 0, 345, LEFT, 24, 1, 0,
              "%s.wav %s     稳态残差：修前 %.1f cents → 修后 %.1f cents（修后最大 %.1f）",
              r->name, tags[i], r->mean[0], r->mean[1], r->max[1]);
        pitch_panel(overview, r, pre, post, goal, 1);
        CGContextRestoreGState(overview);
        CGPathRelease(pre);
        CGPathRelease(post);
        CGPathRelease(goal);
    }
    save_png(overview, "out/v2_before_after_pitch.png");

    CGContextRef summary = canvas(2025, 720);
    label(summary, 1012, 691, CENTER, 29, 1, 0, "修音前后对比 V2（12 平均律 50 音分规则）");
    for (int i = 0; i < 2; ++i) {
        CGContextSaveGState(summary);
        CGContextTranslateCTM(summary, 93 + 1001 * i, 59);
        summary_panel(summary, results, i);
        CGContextRestoreGState(summary);
    }
    save_png(summary, "out/v2_before_after_summary.png");
}
