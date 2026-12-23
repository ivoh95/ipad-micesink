#import "MSDirect.h"
#import "MSLog.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

@interface MSDirect ()
@property (nonatomic, readwrite, copy) NSString *status;
@property (nonatomic, readwrite, copy) NSString *address;
@end

@implementation MSDirect {
    pid_t _pid;
    int _in;   /* helper's stdin; closing it makes the helper revert and exit */
    dispatch_source_t _out;
    NSMutableData *_pending;
    NSString *_sent;   /* last command, so repeated calls cost nothing */
    NSString *_queued; /* sent once a quitting helper has finished */
    BOOL _quitting;
}

- (instancetype)init
{
    if ((self = [super init])) {
        _in = -1;
        _pending = [NSMutableData data];
    }
    return self;
}

- (void)dealloc
{
    [self quit];
}

- (BOOL)spawn
{
    if (_pid > 0)
        return YES;
    NSString *path = [[NSBundle mainBundle].bundlePath stringByAppendingPathComponent:@"p2ptool"];
    int in[2], out[2];
    if (pipe(in) != 0)
        return NO;
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return NO;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, out[1], STDERR_FILENO);
    /* Nothing else, in particular not our listening sockets. */
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
    char *argv[] = { "p2ptool", "serve", NULL };
    int err = posix_spawn(&_pid, path.fileSystemRepresentation, &actions, &attr, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    close(in[0]);
    close(out[1]);
    if (err != 0) {
        MSLog(@"p2p: cannot start helper: %s", strerror(err));
        close(in[1]);
        close(out[0]);
        _pid = 0;
        [self setStatusLine:@"Unavailable"];
        return NO;
    }
    _in = in[1];
    fcntl(_in, F_SETFD, FD_CLOEXEC);
    int fd = out[0];
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    fcntl(fd, F_SETFL, O_NONBLOCK);
    _out = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, fd, 0, dispatch_get_main_queue());
    __weak MSDirect *weakSelf = self;
    dispatch_source_set_event_handler(_out, ^{
        [weakSelf readFrom:fd];
    });
    dispatch_source_set_cancel_handler(_out, ^{
        close(fd);
    });
    dispatch_resume(_out);
    return YES;
}

- (void)readFrom:(int)fd
{
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EAGAIN)
        return;
    if (n <= 0) {
        [self reap];
        return;
    }
    [_pending appendBytes:buf length:(NSUInteger)n];
    const char *bytes = _pending.bytes;
    const char *nl;
    while ((nl = memchr(bytes, '\n', _pending.length))) {
        NSString *line = [[NSString alloc] initWithBytes:bytes length:(NSUInteger)(nl - bytes)
                                                encoding:NSUTF8StringEncoding];
        [_pending replaceBytesInRange:NSMakeRange(0, (NSUInteger)(nl - bytes) + 1) withBytes:NULL length:0];
        bytes = _pending.bytes;
        if (!line)
            continue;
        MSLog(@"p2p: %@", line);
        if ([line hasPrefix:@"status: "]) {
            [self setStatusLine:[line substringFromIndex:8]];
        } else if ([line hasPrefix:@"address: "]) {
            self.address = [line substringFromIndex:9];
            if (self.changed)
                self.changed();
        }
    }
}

/* The helper exited (or quit was called and it finished reverting). */
- (void)reap
{
    if (_out) {
        dispatch_source_cancel(_out);
        _out = nil;
    }
    if (_in >= 0) {
        close(_in);
        _in = -1;
    }
    int st = 0;
    if (_pid > 0 && waitpid(_pid, &st, 0) == _pid && !(WIFEXITED(st) && WEXITSTATUS(st) == 0))
        MSLog(@"p2p: helper ended with status 0x%x", st);
    _pid = 0;
    _sent = nil;
    [_pending setLength:0];
    [self setStatusLine:_quitting ? nil : @"Unavailable"];
    _quitting = NO;
    if (_queued) {
        NSString *command = _queued;
        _queued = nil;
        [self send:command];
    }
}

- (void)setStatusLine:(NSString *)status
{
    self.status = status;
    if (self.changed)
        self.changed();
}

- (void)send:(NSString *)command
{
    if (_pid > 0 && _in < 0) {
        _queued = command; /* still reverting after quit */
        return;
    }
    if ([command isEqualToString:_sent] || ![self spawn])
        return;
    NSData *data = [[command stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding];
    if (write(_in, data.bytes, data.length) != (ssize_t)data.length) {
        MSLog(@"p2p: helper not listening (%s)", strerror(errno));
        return; /* its output closing reaps it */
    }
    _sent = command;
}

- (void)startWithName:(NSString *)name
{
    NSString *oneLine = [[name componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]
        componentsJoinedByString:@" "];
    [self send:[@"start " stringByAppendingString:oneLine]];
}

- (void)pause
{
    _queued = nil;
    if (_in >= 0)
        [self send:@"stop"];
}

- (void)quit
{
    _queued = nil;
    if (_in >= 0) {
        close(_in);
        _in = -1;
        _sent = nil;
        _quitting = YES;
    }
}

@end
