#import "MSVideoView.h"
#import "MSLog.h"

#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>

#define kMaxTouches 10

@implementation MSVideoView {
    CMVideoFormatDescriptionRef _format;
    /* Pointer ID = slot index, kept from touch down to up. */
    __unsafe_unretained UITouch *_touchSlots[kMaxTouches];
}

+ (Class)layerClass
{
    return [AVSampleBufferDisplayLayer class];
}

- (AVSampleBufferDisplayLayer *)displayLayer
{
    return (AVSampleBufferDisplayLayer *)self.layer;
}

- (instancetype)initWithFrame:(CGRect)frame
{
    if ((self = [super initWithFrame:frame])) {
        self.backgroundColor = [UIColor blackColor];
        self.displayLayer.videoGravity = AVLayerVideoGravityResizeAspect;
        self.multipleTouchEnabled = YES;
    }
    return self;
}

/* ---- touch input ---- */

- (CGRect)pictureRect
{
    CMVideoDimensions dim = { 0, 0 };
    @synchronized(self) {
        if (_format)
            dim = CMVideoFormatDescriptionGetDimensions(_format);
    }
    if (dim.width <= 0 || dim.height <= 0)
        return self.bounds;
    return AVMakeRectWithAspectRatioInsideRect(CGSizeMake(dim.width, dim.height), self.bounds);
}

- (ms_touch)pointFor:(UITouch *)touch slot:(int)slot inRect:(CGRect)rect
{
    CGPoint p = [touch locationInView:self];
    ms_touch t = { (uint8_t)slot, (float)((p.x - rect.origin.x) / rect.size.width),
                   (float)((p.y - rect.origin.y) / rect.size.height) };
    t.x = MIN(MAX(t.x, 0.f), 1.f);
    t.y = MIN(MAX(t.y, 0.f), 1.f);
    return t;
}

- (int)slotFor:(UITouch *)touch
{
    for (int i = 0; i < kMaxTouches; i++) {
        if (_touchSlots[i] == touch)
            return i;
    }
    return -1;
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    CGRect rect = [self pictureRect];
    ms_touch points[kMaxTouches];
    int n = 0;
    for (UITouch *touch in touches) {
        for (int i = 0; i < kMaxTouches; i++) {
            if (!_touchSlots[i]) {
                _touchSlots[i] = touch;
                points[n++] = [self pointFor:touch slot:i inRect:rect];
                break;
            }
        }
    }
    if (n && self.touchHandler)
        self.touchHandler(MS_TOUCH_DOWN, points, n);
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    CGRect rect = [self pictureRect];
    ms_touch points[kMaxTouches];
    int n = 0;
    for (int i = 0; i < kMaxTouches; i++) {
        if (_touchSlots[i])
            points[n++] = [self pointFor:_touchSlots[i] slot:i inRect:rect];
    }
    if (n && self.touchHandler)
        self.touchHandler(MS_TOUCH_MOVE, points, n);
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    CGRect rect = [self pictureRect];
    ms_touch points[kMaxTouches];
    int n = 0;
    for (UITouch *touch in touches) {
        int slot = [self slotFor:touch];
        if (slot < 0)
            continue;
        points[n++] = [self pointFor:touch slot:slot inRect:rect];
        _touchSlots[slot] = nil;
    }
    if (n && self.touchHandler)
        self.touchHandler(MS_TOUCH_UP, points, n);
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
    [self touchesEnded:touches withEvent:event];
}

- (void)dealloc
{
    if (_format)
        CFRelease(_format);
}

- (void)setSPS:(const ms_nal *)sps PPS:(const ms_nal *)pps
{
    const uint8_t *sets[2] = { sps->data, pps->data };
    size_t sizes[2] = { sps->len, pps->len };
    CMVideoFormatDescriptionRef fmt = NULL;
    OSStatus st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &fmt);
    if (st != noErr) {
        MSLog(@"CMVideoFormatDescriptionCreateFromH264ParameterSets failed: %d", (int)st);
        return;
    }
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    MSLog(@"video format %dx%d", dim.width, dim.height);

    @synchronized(self) {
        if (_format)
            CFRelease(_format);
        _format = fmt;
    }
    [self.displayLayer flush];
}

- (BOOL)enqueueNALs:(const ms_nal *)nals count:(size_t)count keyframe:(BOOL)keyframe
{
    AVSampleBufferDisplayLayer *layer = self.displayLayer;
    if (layer.status == AVQueuedSampleBufferRenderingStatusFailed) {
        MSLog(@"display layer failed: %@", layer.error);
        [layer flush];
        return NO;
    }
    if (!layer.isReadyForMoreMediaData) {
        /* The decoder fell behind. Showing the backlog would only add delay,
         * so drop it and continue from the next keyframe. */
        MSLog(@"decoder backlog, skipping to the next keyframe");
        [layer flush];
        return NO;
    }

    CMVideoFormatDescriptionRef fmt;
    @synchronized(self) {
        fmt = _format;
        if (fmt)
            CFRetain(fmt);
    }
    if (!fmt)
        return NO;

    /* Annex B NAL units -> AVCC (4-byte big-endian length prefixes). */
    size_t total = 0;
    for (size_t i = 0; i < count; i++)
        total += 4 + nals[i].len;

    CMBlockBufferRef block = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, total, kCFAllocatorDefault, NULL, 0,
                                                     total, kCMBlockBufferAssureMemoryNowFlag, &block);
    if (st != noErr) {
        CFRelease(fmt);
        return YES;
    }
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        uint32_t be = CFSwapInt32HostToBig((uint32_t)nals[i].len);
        CMBlockBufferReplaceDataBytes(&be, block, off, 4);
        CMBlockBufferReplaceDataBytes(nals[i].data, block, off + 4, nals[i].len);
        off += 4 + nals[i].len;
    }

    CMSampleBufferRef sample = NULL;
    st = CMSampleBufferCreate(kCFAllocatorDefault, block, true, NULL, NULL, fmt, 1, 0, NULL, 1, &total, &sample);
    CFRelease(block);
    CFRelease(fmt);
    if (st != noErr)
        return YES;

    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
    CFDictionarySetValue(dict, kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
    if (!keyframe)
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);

    [layer enqueueSampleBuffer:sample];
    CFRelease(sample);
    return YES;
}

- (void)clear
{
    [self.displayLayer flushAndRemoveImage];
    memset(_touchSlots, 0, sizeof(_touchSlots));
}

@end
