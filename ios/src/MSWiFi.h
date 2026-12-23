#import <Foundation/Foundation.h>

typedef struct {
    BOOL valid;
    int rssi;     /* dBm */
    int noise;    /* dBm */
    int channel;
    int rate;     /* current link rate, Mbit/s */
} MSWiFiStatus;

/* Live Wi-Fi link figures from the private MobileWiFi framework (needs the
 * com.apple.wifi.manager-access entitlement). Main thread only. */
MSWiFiStatus MSWiFiCurrentStatus(void);
