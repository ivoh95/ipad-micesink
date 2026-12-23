#import "MSLog.h"

#include <stdio.h>

/* Past this size the log moves to MiceSink.log.1, replacing the previous
 * one, and a new file starts: at most about twice this on disk. */
#define kMaxLogBytes (1024 * 1024)

void MSLog(NSString *format, ...)
{
    static FILE *file;
    static NSString *path;
    static dispatch_queue_t queue;
    static NSDateFormatter *stamp;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("micesink.log", DISPATCH_QUEUE_SERIAL);
        stamp = [[NSDateFormatter alloc] init];
        stamp.dateFormat = @"HH:mm:ss.SSS";
        NSString *dir = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs"];
        [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
        path = [dir stringByAppendingPathComponent:@"MiceSink.log"];
        file = fopen(path.fileSystemRepresentation, "a");
    });

    va_list ap;
    va_start(ap, format);
    NSString *line = [[NSString alloc] initWithFormat:format arguments:ap];
    va_end(ap);
    NSLog(@"%@", line);

    NSDate *now = [NSDate date];
    dispatch_async(queue, ^{
        if (!file)
            return;
        fprintf(file, "%s %s\n", [[stamp stringFromDate:now] UTF8String], [line UTF8String]);
        fflush(file);
        if (ftell(file) > kMaxLogBytes) {
            fclose(file);
            rename(path.fileSystemRepresentation, [path stringByAppendingString:@".1"].fileSystemRepresentation);
            file = fopen(path.fileSystemRepresentation, "a");
        }
    });
}
