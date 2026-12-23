#import <UIKit/UIKit.h>

#include "micesink.h"

/* Hardware H.264 decode and display through AVSampleBufferDisplayLayer.
 * setSPS:PPS: and enqueueNALs: are called on the sink thread. */
@interface MSVideoView : UIView

/* Touches on the picture (main thread), positions relative to the video
 * picture; touches on the black bars land on its nearest edge. */
@property (nonatomic, copy) void (^touchHandler)(ms_touch_kind kind, const ms_touch *points, int count);

- (void)setSPS:(const ms_nal *)sps PPS:(const ms_nal *)pps;
/* Returns NO when the layer has failed (e.g. after backgrounding) and needs
 * a fresh IDR. */
- (BOOL)enqueueNALs:(const ms_nal *)nals count:(size_t)count keyframe:(BOOL)keyframe;
- (void)clear;

@end
