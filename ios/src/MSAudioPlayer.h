#import <Foundation/Foundation.h>

typedef struct {
    double buffered_ms;
    unsigned long long underruns; /* times playback ran dry and re-buffered */
    unsigned long long skips;     /* times a backlog was dropped */
} MSAudioStats;

/* Realtime audio playback. Decoded PCM goes into a small ring buffer that a
 * RemoteIO unit reads: when data is late it plays silence and re-buffers a
 * little, and when a backlog builds up the oldest audio is dropped, so the
 * output always tracks the live stream instead of catching up.
 * The feed methods may be called on any thread. */
@interface MSAudioPlayer : NSObject

- (void)feedADTS:(const uint8_t *)data length:(size_t)length;
/* Wi-Fi Display LPCM: big-endian signed 16-bit, 48 kHz stereo. */
- (void)feedLPCM:(const uint8_t *)data length:(size_t)length;
- (void)reset;
- (MSAudioStats)stats;

@end
