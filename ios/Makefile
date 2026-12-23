# iPad mini 1 (A5, armv7), iOS 9.3.5. Theos, toolchain and SDK live in ../tools.
# Theos' 9.3 SDK has incomplete link stubs, so link against 10.3 and let
# -Wunguarded-availability flag anything newer than the iOS 9.0 target.
THEOS ?= $(abspath ../tools/theos)
TARGET := iphone:clang:10.3:9.0
ARCHS := armv7
# Old dpkg on iOS 9 is happiest with gzip.
THEOS_PLATFORM_DEB_COMPRESSION_TYPE := gzip
INSTALL_TARGET_PROCESSES = MiceSink

include $(THEOS)/makefiles/common.mk

APPLICATION_NAME = MiceSink
MiceSink_FILES = $(wildcard src/*.m) $(wildcard core/*.c)
MiceSink_FRAMEWORKS = UIKit Foundation CoreGraphics QuartzCore CoreMedia VideoToolbox AVFoundation AudioToolbox
MiceSink_PRIVATE_FRAMEWORKS = MobileWiFi
MiceSink_CODESIGN_FLAGS = -Sentitlements.plist
MiceSink_CFLAGS = -Icore -Wall -Wno-unused-parameter -Wunguarded-availability
MiceSink_OBJCFLAGS = -fobjc-arc
# The SDK stubs only list the _platform_* variants of these libc functions;
# the device exports the public names, so bind them at load time instead.
PLATFORM_SYMBOLS = memccpy memchr memcmp memmove memcpy memset memset_pattern4 memset_pattern8 memset_pattern16 \
	strchr strcmp strncmp bzero bcmp
MiceSink_LDFLAGS = $(foreach s,$(PLATFORM_SYMBOLS),-Wl,-U,_$(s))

include $(THEOS_MAKE_PATH)/application.mk

# Wi-Fi Direct discovery helper (p2p/p2ptool serve): the firmware passthrough
# needs root, so it goes next to the app binary setuid root (the package is
# built as root:wheel).
before-all::
	$(ECHO_NOTHING)$(MAKE) -s -C p2p$(ECHO_END)

internal-stage::
	$(ECHO_NOTHING)install -m 4755 p2p/build/p2ptool "$(THEOS_STAGING_DIR)/Applications/MiceSink.app/p2ptool"$(ECHO_END)
	$(ECHO_NOTHING)chmod -R go-w "$(THEOS_STAGING_DIR)"$(ECHO_END)
