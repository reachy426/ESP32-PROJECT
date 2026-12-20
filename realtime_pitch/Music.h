#import <Foundation/Foundation.h>
#include "src/wire.h"

@interface Music : NSObject
- (NSString *)start;
- (void)stop;
// 1: MUSIC_SAMPLES mono frames, 0: not ready, -1: caller must stop capture.
- (int)read:(int16_t *)samples;
@end
