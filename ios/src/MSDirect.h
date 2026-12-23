#import <Foundation/Foundation.h>

/* Wi-Fi Direct discovery: Windows finds Miracast displays with Wi-Fi Direct
 * searches. The root helper next to the app binary (p2ptool serve) makes the
 * Wi-Fi firmware answer them with this display's name and network address
 * (MS-MICE), so the source then connects over the network as usual. The
 * helper turns this off again when stopped or when the app goes away. */
@interface MSDirect : NSObject

/* Last status line from the helper, e.g. "Answering searches on channel 6
 * (2.4 GHz)", or "Unavailable" if it failed; nil while not running or
 * before it reported one. */
@property (nonatomic, readonly, copy) NSString *status;
/* Wi-Fi Direct device address the firmware answers with, once reported
 * ("xx:xx:xx:xx:xx:xx"); fixed for the device. */
@property (nonatomic, readonly, copy) NSString *address;
/* Called on the main queue when status or address changes. */
@property (nonatomic, copy) void (^changed)(void);

- (void)startWithName:(NSString *)name; /* starts the helper if needed */
- (void)pause;                          /* helper keeps running, idle */
- (void)quit;                           /* helper turns discovery off and exits */

@end
