#import "MSWiFi.h"

typedef const void *WiFiManagerClientRef;
typedef const void *WiFiDeviceClientRef;
extern WiFiManagerClientRef WiFiManagerClientCreate(CFAllocatorRef allocator, int flags);
extern CFArrayRef WiFiManagerClientCopyDevices(WiFiManagerClientRef manager);
extern CFTypeRef WiFiDeviceClientCopyProperty(WiFiDeviceClientRef device, CFStringRef property);

/* Device properties are either a number or a dictionary holding it under
 * e.g. RSSI_CTL_AGR (the aggregate over all antennas). */
static BOOL property_int(WiFiDeviceClientRef device, CFStringRef property, CFStringRef key, int *out)
{
    CFTypeRef value = WiFiDeviceClientCopyProperty(device, property);
    if (!value)
        return NO;
    CFTypeRef number = value;
    if (CFGetTypeID(value) == CFDictionaryGetTypeID())
        number = key ? CFDictionaryGetValue(value, key) : NULL;
    BOOL ok = number && CFGetTypeID(number) == CFNumberGetTypeID() && CFNumberGetValue(number, kCFNumberIntType, out);
    CFRelease(value);
    return ok;
}

MSWiFiStatus MSWiFiCurrentStatus(void)
{
    static WiFiManagerClientRef manager;
    static WiFiDeviceClientRef device;
    MSWiFiStatus st = { NO, 0, 0, 0, 0 };

    if (!manager)
        manager = WiFiManagerClientCreate(kCFAllocatorDefault, 0);
    if (manager && !device) {
        CFArrayRef devices = WiFiManagerClientCopyDevices(manager);
        if (devices && CFArrayGetCount(devices) > 0)
            device = CFRetain(CFArrayGetValueAtIndex(devices, 0));
        if (devices)
            CFRelease(devices);
    }
    if (!device)
        return st;

    st.valid = property_int(device, CFSTR("RSSI"), CFSTR("RSSI_CTL_AGR"), &st.rssi);
    property_int(device, CFSTR("NOISE"), CFSTR("NOISE_CTL_AGR"), &st.noise);
    property_int(device, CFSTR("CHANNEL"), CFSTR("CHANNEL"), &st.channel);
    property_int(device, CFSTR("RATE"), NULL, &st.rate);
    return st;
}
