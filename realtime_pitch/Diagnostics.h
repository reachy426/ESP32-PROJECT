#import <Cocoa/Cocoa.h>

@interface Diagnostics : NSView
@property(nonatomic, copy) BOOL (^send)(char command);
@property(nonatomic, readonly) NSView *controls;
@property(nonatomic, readonly) NSView *transport;
@property(nonatomic, copy) BOOL (^sendVolume)(int percent);
@property(nonatomic, readonly) BOOL musicSelected;
@property(nonatomic, readonly) double outputLevel;
@property(nonatomic, readonly) double outputPeak;
@property(nonatomic, readonly) unsigned musicDrops;
@property(nonatomic, readonly) unsigned underruns;
- (void)connected:(BOOL)online;
- (void)consume:(const char *)line;
- (void)record:(unsigned)seq mode:(char)mode gain:(int)gain input:(float)input output:(float)output names:(NSArray<NSString *> *)names
         audio:(double)audio receipt:(double)receipt stages:(NSString *)stages;
- (void)finish;
@end
