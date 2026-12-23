#import "MSAppDelegate.h"

#import <AVFoundation/AVFoundation.h>
#include <signal.h>

#import "MSViewController.h"

@implementation MSAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions
{
    signal(SIGPIPE, SIG_IGN);

    AVAudioSession *session = [AVAudioSession sharedInstance];
    [session setCategory:AVAudioSessionCategoryPlayback error:nil];
    /* Small hardware buffers keep output latency low; the stream is 48 kHz. */
    [session setPreferredSampleRate:48000 error:nil];
    [session setPreferredIOBufferDuration:0.01 error:nil];
    [session setActive:YES error:nil];

    application.idleTimerDisabled = YES;

    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.rootViewController = [[MSViewController alloc] init];
    [self.window makeKeyAndVisible];
    return YES;
}

@end
