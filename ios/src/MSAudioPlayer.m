#import "MSAudioPlayer.h"
#import "MSLog.h"

#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#include <stdatomic.h>

/* Latency policy, in milliseconds of audio. */
#define kPrefillMs 60  /* buffered before (re)starting playback */
#define kMaxMs 200     /* a backlog above this is dropped at once ... */
#define kTargetMs 80   /* ... down to this */
#define kTrimWindowMs 1000 /* and if the buffer never fell below kTargetMs in
                              this long, the excess over kPrefillMs is dropped */

/* Ring capacity in frames; a power of two so the wrapping counters index it. */
#define kRingFrames 65536u
#define kMaxDecodedFrames 2048

/* Shared between the decode queue (writer) and the render thread (reader). */
typedef struct {
    int16_t *data;
    uint32_t channels;
    uint32_t rate;
    _Atomic uint32_t write;
    _Atomic uint32_t read;
    _Atomic uint32_t underruns;
    _Atomic uint32_t skips;
    /* render thread only */
    int priming;
    uint32_t window_frames; /* frames rendered in the current trim window */
    uint32_t window_min;    /* lowest buffer level seen in it */
} ms_ring;

static void ring_write(ms_ring *r, const int16_t *pcm, uint32_t frames)
{
    uint32_t w = atomic_load_explicit(&r->write, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read, memory_order_acquire);
    uint32_t space = kRingFrames - (w - rd);
    if (frames > space)
        frames = space; /* only when output is not running */
    for (uint32_t done = 0; done < frames;) {
        uint32_t pos = (w + done) & (kRingFrames - 1);
        uint32_t n = MIN(frames - done, kRingFrames - pos);
        memcpy(r->data + pos * r->channels, pcm + done * r->channels, n * r->channels * sizeof(int16_t));
        done += n;
    }
    atomic_store_explicit(&r->write, w + frames, memory_order_release);
}

static OSStatus RenderCallback(void *ctx, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *ts, UInt32 bus,
                               UInt32 frames, AudioBufferList *io)
{
    ms_ring *r = ctx;
    int16_t *out = io->mBuffers[0].mData;
    uint32_t w = atomic_load_explicit(&r->write, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&r->read, memory_order_relaxed);
    uint32_t avail = w - rd;

    if (r->priming) {
        if (avail < r->rate * kPrefillMs / 1000) {
            memset(out, 0, frames * r->channels * sizeof(int16_t));
            *flags |= kAudioUnitRenderAction_OutputIsSilence;
            return noErr;
        }
        r->priming = 0;
    }
    if (avail > r->rate * kMaxMs / 1000) {
        /* Drop the backlog: play the newest audio, not the oldest. */
        uint32_t keep = r->rate * kTargetMs / 1000;
        rd = w - keep;
        avail = keep;
        r->window_frames = 0;
        atomic_fetch_add_explicit(&r->skips, 1, memory_order_relaxed);
    }

    /* A buffer that stays well filled is just added delay: trim it to the
     * cushion the last second actually needed. */
    if (r->window_frames == 0 || avail < r->window_min)
        r->window_min = avail;
    r->window_frames += frames;
    if (r->window_frames >= r->rate * kTrimWindowMs / 1000) {
        uint32_t cushion = r->rate * kPrefillMs / 1000;
        if (r->window_min > r->rate * kTargetMs / 1000) {
            uint32_t excess = r->window_min - cushion;
            rd += excess;
            avail -= excess;
            atomic_fetch_add_explicit(&r->skips, 1, memory_order_relaxed);
        }
        r->window_frames = 0;
    }

    uint32_t n = MIN(avail, frames);
    for (uint32_t done = 0; done < n;) {
        uint32_t pos = (rd + done) & (kRingFrames - 1);
        uint32_t chunk = MIN(n - done, kRingFrames - pos);
        memcpy(out + done * r->channels, r->data + pos * r->channels, chunk * r->channels * sizeof(int16_t));
        done += chunk;
    }
    atomic_store_explicit(&r->read, rd + n, memory_order_release);

    if (n < frames) {
        memset(out + n * r->channels, 0, (frames - n) * r->channels * sizeof(int16_t));
        r->priming = 1;
        atomic_fetch_add_explicit(&r->underruns, 1, memory_order_relaxed);
    }
    return noErr;
}

/* The one AAC packet handed to the converter per decode call. */
typedef struct {
    const void *data;
    AudioStreamPacketDescription desc;
    UInt32 channels;
    BOOL consumed;
} ms_packet;

#define kNoMoreInput 'nmin'

static OSStatus ConverterInput(AudioConverterRef converter, UInt32 *packets, AudioBufferList *io,
                               AudioStreamPacketDescription **descs, void *ctx)
{
    ms_packet *p = ctx;
    if (p->consumed) {
        *packets = 0;
        return kNoMoreInput;
    }
    io->mNumberBuffers = 1;
    io->mBuffers[0].mData = (void *)p->data;
    io->mBuffers[0].mDataByteSize = p->desc.mDataByteSize;
    io->mBuffers[0].mNumberChannels = p->channels;
    if (descs)
        *descs = &p->desc;
    *packets = 1;
    p->consumed = YES;
    return noErr;
}

@interface MSAudioPlayer ()
- (void)streamReady;
- (void)decodePackets:(UInt32)count data:(const void *)data descriptions:(AudioStreamPacketDescription *)descs;
@end

static void PropertyListener(void *ctx, AudioFileStreamID stream, AudioFileStreamPropertyID prop,
                             AudioFileStreamPropertyFlags *flags)
{
    if (prop == kAudioFileStreamProperty_ReadyToProducePackets)
        [(__bridge MSAudioPlayer *)ctx streamReady];
}

static void PacketsProc(void *ctx, UInt32 bytes, UInt32 packets, const void *data, AudioStreamPacketDescription *descs)
{
    [(__bridge MSAudioPlayer *)ctx decodePackets:packets data:data descriptions:descs];
}

@implementation MSAudioPlayer {
    dispatch_queue_t _work; /* everything below is only touched on it */
    AudioFileStreamID _stream;
    AudioConverterRef _converter;
    UInt32 _channels;
    AudioUnit _unit;
    ms_ring *_ring;
    int16_t _pcm[kMaxDecodedFrames * 8];
    BOOL _loggedDecodeError;
}

- (instancetype)init
{
    if ((self = [super init])) {
        _work = dispatch_queue_create("micesink.audio", DISPATCH_QUEUE_SERIAL);
        NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
        [nc addObserver:self
               selector:@selector(interrupted:)
                   name:AVAudioSessionInterruptionNotification
                 object:nil];
        [nc addObserver:self
               selector:@selector(mediaServicesReset:)
                   name:AVAudioSessionMediaServicesWereResetNotification
                 object:nil];
    }
    return self;
}

- (void)dealloc
{
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [self teardown];
}

- (void)feedADTS:(const uint8_t *)data length:(size_t)length
{
    NSData *frame = [NSData dataWithBytes:data length:length];
    dispatch_async(_work, ^{
        if (!_stream &&
            AudioFileStreamOpen((__bridge void *)self, PropertyListener, PacketsProc, kAudioFileAAC_ADTSType,
                                &_stream) != noErr) {
            _stream = NULL;
            return;
        }
        AudioFileStreamParseBytes(_stream, (UInt32)frame.length, frame.bytes, 0);
    });
}

- (void)feedLPCM:(const uint8_t *)data length:(size_t)length
{
    NSData *block = [NSData dataWithBytes:data length:length];
    dispatch_async(_work, ^{
        if (![self startOutputWithRate:48000 channels:2])
            return;
        const uint8_t *in = block.bytes;
        uint32_t frames = (uint32_t)MIN(block.length / 4, (NSUInteger)kMaxDecodedFrames * 4);
        for (uint32_t i = 0; i < frames * 2; i++)
            _pcm[i] = (int16_t)(in[2 * i] << 8 | in[2 * i + 1]);
        ring_write(_ring, _pcm, frames);
    });
}

- (void)reset
{
    dispatch_async(_work, ^{
        [self teardown];
    });
}

- (MSAudioStats)stats
{
    __block MSAudioStats st = { 0 };
    dispatch_sync(_work, ^{
        if (!_ring)
            return;
        uint32_t avail = atomic_load(&_ring->write) - atomic_load(&_ring->read);
        st.buffered_ms = avail * 1000.0 / _ring->rate;
        st.underruns = atomic_load(&_ring->underruns);
        st.skips = atomic_load(&_ring->skips);
    });
    return st;
}

/* ---- decode queue ---- */

- (void)streamReady
{
    AudioStreamBasicDescription in;
    UInt32 size = sizeof(in);
    if (AudioFileStreamGetProperty(_stream, kAudioFileStreamProperty_DataFormat, &size, &in) != noErr)
        return;

    AudioStreamBasicDescription out = { 0 };
    out.mSampleRate = in.mSampleRate;
    out.mFormatID = kAudioFormatLinearPCM;
    out.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    out.mChannelsPerFrame = in.mChannelsPerFrame;
    out.mBitsPerChannel = 16;
    out.mFramesPerPacket = 1;
    out.mBytesPerFrame = out.mBytesPerPacket = 2 * in.mChannelsPerFrame;

    if (_converter) {
        AudioConverterDispose(_converter);
        _converter = NULL;
    }
    OSStatus st = AudioConverterNew(&in, &out, &_converter);
    if (st != noErr || in.mChannelsPerFrame == 0 || in.mChannelsPerFrame > 8) {
        MSLog(@"AAC decoder setup failed: %d", (int)st);
        _converter = NULL;
        return;
    }
    UInt32 cookieSize = 0;
    Boolean writable = false;
    if (AudioFileStreamGetPropertyInfo(_stream, kAudioFileStreamProperty_MagicCookieData, &cookieSize, &writable) ==
            noErr &&
        cookieSize > 0) {
        void *cookie = malloc(cookieSize);
        if (AudioFileStreamGetProperty(_stream, kAudioFileStreamProperty_MagicCookieData, &cookieSize, cookie) == noErr)
            AudioConverterSetProperty(_converter, kAudioConverterDecompressionMagicCookie, cookieSize, cookie);
        free(cookie);
    }
    _channels = in.mChannelsPerFrame;
    _loggedDecodeError = NO;
    MSLog(@"audio: AAC %.0f Hz, %u channels", in.mSampleRate, (unsigned)_channels);
    [self startOutputWithRate:in.mSampleRate channels:_channels];
}

- (void)decodePackets:(UInt32)count data:(const void *)data descriptions:(AudioStreamPacketDescription *)descs
{
    if (!_converter || !_ring || !descs)
        return;
    for (UInt32 i = 0; i < count; i++) {
        ms_packet packet = { (const uint8_t *)data + descs[i].mStartOffset, descs[i], _channels, NO };
        packet.desc.mStartOffset = 0;

        UInt32 frames = kMaxDecodedFrames;
        AudioBufferList pcm;
        pcm.mNumberBuffers = 1;
        pcm.mBuffers[0].mNumberChannels = _channels;
        pcm.mBuffers[0].mDataByteSize = frames * _channels * sizeof(int16_t);
        pcm.mBuffers[0].mData = _pcm;

        OSStatus st = AudioConverterFillComplexBuffer(_converter, ConverterInput, &packet, &frames, &pcm, NULL);
        if (st != noErr && st != kNoMoreInput && !_loggedDecodeError) {
            MSLog(@"AAC decode error %d", (int)st);
            _loggedDecodeError = YES;
        }
        if (frames > 0)
            ring_write(_ring, _pcm, frames);
    }
}

- (BOOL)startOutputWithRate:(double)rate channels:(UInt32)channels
{
    if (_unit && _ring->rate == (uint32_t)rate && _ring->channels == channels)
        return YES;
    [self stopOutput];

    _ring = calloc(1, sizeof(ms_ring));
    _ring->data = calloc(kRingFrames * channels, sizeof(int16_t));
    _ring->channels = channels;
    _ring->rate = (uint32_t)rate;
    _ring->priming = 1;

    AudioComponentDescription desc = { kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                       kAudioUnitManufacturer_Apple, 0, 0 };
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    OSStatus st = component ? AudioComponentInstanceNew(component, &_unit) : -1;
    if (st != noErr) {
        MSLog(@"RemoteIO unavailable: %d", (int)st);
        _unit = NULL;
        [self stopOutput];
        return NO;
    }

    AudioStreamBasicDescription fmt = { 0 };
    fmt.mSampleRate = rate;
    fmt.mFormatID = kAudioFormatLinearPCM;
    fmt.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked;
    fmt.mChannelsPerFrame = channels;
    fmt.mBitsPerChannel = 16;
    fmt.mFramesPerPacket = 1;
    fmt.mBytesPerFrame = fmt.mBytesPerPacket = 2 * channels;
    AURenderCallbackStruct callback = { RenderCallback, _ring };

    st = AudioUnitSetProperty(_unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof(fmt));
    if (st == noErr)
        st = AudioUnitSetProperty(_unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback,
                                  sizeof(callback));
    if (st == noErr)
        st = AudioUnitInitialize(_unit);
    if (st == noErr)
        st = AudioOutputUnitStart(_unit);
    if (st != noErr) {
        MSLog(@"audio output setup failed: %d", (int)st);
        [self stopOutput];
        return NO;
    }
    return YES;
}

- (void)stopOutput
{
    if (_unit) {
        AudioOutputUnitStop(_unit);
        AudioUnitUninitialize(_unit);
        AudioComponentInstanceDispose(_unit);
        _unit = NULL;
    }
    if (_ring) {
        free(_ring->data);
        free(_ring);
        _ring = NULL;
    }
}

- (void)teardown
{
    [self stopOutput];
    if (_converter) {
        AudioConverterDispose(_converter);
        _converter = NULL;
    }
    if (_stream) {
        AudioFileStreamClose(_stream);
        _stream = NULL;
    }
}

/* ---- audio session ---- */

- (void)interrupted:(NSNotification *)note
{
    NSUInteger type = [note.userInfo[AVAudioSessionInterruptionTypeKey] unsignedIntegerValue];
    if (type != AVAudioSessionInterruptionTypeEnded)
        return;
    dispatch_async(_work, ^{
        [[AVAudioSession sharedInstance] setActive:YES error:nil];
        if (_unit)
            AudioOutputUnitStart(_unit);
    });
}

- (void)mediaServicesReset:(NSNotification *)note
{
    /* Everything is rebuilt from the next audio frame. */
    [self reset];
}

@end
