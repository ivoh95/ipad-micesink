#import <Foundation/Foundation.h>

/* NSLog plus a file at ~/Library/Logs/MiceSink.log, since iOS 9 has no easy
 * way to read the system log over SSH. Rotated to MiceSink.log.1 at 1 MB.
 * Thread-safe. */
void MSLog(NSString *format, ...) NS_FORMAT_FUNCTION(1, 2);
