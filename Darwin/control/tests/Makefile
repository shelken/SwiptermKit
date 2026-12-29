ROOT := $(abspath ../../..)
LIBRARIES := $(ROOT)/build/macosx
OUT := $(LIBRARIES)/control-tests
CC := xcrun --sdk macosx clang -target arm64-apple-macos14.0
CFLAGS := -std=gnu2x -O2 -g -fno-common -fblocks -fno-autolink -Wall -Wextra -Werror -I../.. -I../../include
TEST_LIBS := $(LIBRARIES)/libdarwin.a -framework CoreFoundation -larchive

.PHONY: all test libraries
all: $(OUT)/fs_volume_test

test: all
	$(OUT)/fs_volume_test

libraries:
	@$(MAKE) -C ../.. SDK=macosx all

$(OUT)/fs_volume_test: fs_volume_test.c ../../shared/fs_client.c Makefile | libraries
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) fs_volume_test.c ../../shared/fs_client.c $(TEST_LIBS) -o $@
