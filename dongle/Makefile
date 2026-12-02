# nbtmirrord: the dongle daemon. Plain C11, no dependencies beyond libc and
# the kernel's USB headers (package linux-libc-dev on Debian).
#
#   make            build build/nbtmirrord
#   make static     build a static binary (copy it to any board of the same architecture)
#
# Raspberry Pi Zero W (ARMv6): build on the board itself (deploy/install.sh does).
# Debian's arm-linux-gnueabihf cross compiler targets ARMv7 and its binaries
# do not run there; a cross build needs at least
#   CC=arm-linux-gnueabihf-gcc CFLAGS="-O2 -march=armv6zk -mfpu=vfp -mfloat-abi=hard -marm"
# and the static libc it links must itself be built for ARMv6.
#   make test       build and run the unit tests
#   make tools      build the test tools (stream feeder, NBD server)

CC      ?= gcc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes -pthread
LDFLAGS += -pthread

BUILD := build

CORE_SRC := src/log.c src/h264.c src/livefile.c src/vdisk.c src/bot.c src/net.c \
            src/standby.c src/app.c
USB_SRC  := src/ffs.c src/gadget.c src/main.c

CORE_OBJ := $(CORE_SRC:src/%.c=$(BUILD)/%.o)
USB_OBJ  := $(USB_SRC:src/%.c=$(BUILD)/%.o)

TESTS := $(BUILD)/test_h264 $(BUILD)/test_vdisk $(BUILD)/test_livefile $(BUILD)/test_bot
TOOLS := $(BUILD)/nbtfeed $(BUILD)/nbd_server

.PHONY: all static test tools clean
all: $(BUILD)/nbtmirrord

$(BUILD)/nbtmirrord: $(CORE_OBJ) $(USB_OBJ)
	$(CC) $(LDFLAGS) -o $@ $^

static: LDFLAGS += -static
static: $(BUILD)/nbtmirrord

$(BUILD)/%.o: src/%.c | $(BUILD)
	$(CC) $(CFLAGS) -MMD -MP -c -o $@ $<

$(BUILD)/test_%: tests/test_%.c $(CORE_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ $^

$(BUILD)/nbtfeed: tools/nbtfeed.c $(BUILD)/h264.o | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ $^

$(BUILD)/nbd_server: tools/nbd_server.c $(CORE_OBJ) | $(BUILD)
	$(CC) $(CFLAGS) -Isrc $(LDFLAGS) -o $@ $^

tools: $(TOOLS)

test: $(TESTS)
	@set -e; for t in $(TESTS); do echo "== $$t"; $$t; done

$(BUILD):
	mkdir -p $(BUILD)

clean:
	rm -rf $(BUILD)

-include $(wildcard $(BUILD)/*.d)
