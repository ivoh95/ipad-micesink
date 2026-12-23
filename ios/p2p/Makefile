# p2ptool: the app's Wi-Fi Direct discovery helper (staged by ../Makefile).
THEOS ?= $(abspath ../../tools/theos)
BIN := $(THEOS)/toolchain/linux/iphone/bin
SDK := $(THEOS)/sdks/iPhoneOS10.3.sdk
# Public libc names missing from the SDK stubs; see ios/Makefile.
UNDEF := $(foreach s,memset memcpy memcmp strchr strcmp strncmp,-Wl,-U,_$(s))

build/p2ptool: p2ptool.c entitlements.plist
	@mkdir -p build
	$(BIN)/clang -target armv7-apple-ios9.0 -isysroot $(SDK) -O1 -Wall $(UNDEF) -o $@ p2ptool.c
	$(BIN)/ldid -Sentitlements.plist $@

clean:
	rm -rf build

.PHONY: clean
