CORE := ../core
SRCS := sinktest.c $(wildcard $(CORE)/*.c)
HDRS := $(wildcard $(CORE)/*.h)
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu99 -Wall -Wextra -Wno-unused-parameter -I$(CORE)

all: build/sinktest build/sinktest-asan

build/sinktest: $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) -lpthread

# AddressSanitizer + UBSan build for the automated tests.
build/sinktest-asan: $(SRCS) $(HDRS)
	@mkdir -p build
	$(CC) $(CFLAGS) -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -o $@ $(SRCS) -lpthread

clean:
	rm -rf build

.PHONY: all clean
