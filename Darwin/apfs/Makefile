OUT := $(abspath ../../build/macosx/darwin-apfs)
CC := xcrun --sdk macosx clang -target arm64-apple-macos14.0
CFLAGS := -std=gnu2x -O2 -g -fno-common -Wall -Wextra -Werror -fsanitize=undefined,address -I.. -MMD -MP
SOURCES := $(wildcard *.c tests/*.c)
OBJECTS := $(addprefix $(OUT)/,$(subst /,-,$(SOURCES:.c=.o)))
TEST := $(OUT)/apfs_test

.PHONY: all test clean
all: $(TEST)

test: $(TEST)
	@$(TEST)

clean:
	@rm -rf $(OUT)

define compile
$(OUT)/$(subst /,-,$(1:.c=.o)): $(1) Makefile
	@mkdir -p $$(@D)
	@$$(CC) $$(CFLAGS) -c $$< -o $$@
endef
$(foreach source,$(SOURCES),$(eval $(call compile,$(source))))

$(TEST): $(OBJECTS)
	@$(CC) $(CFLAGS) $^ -o $@

-include $(OBJECTS:.o=.d)
