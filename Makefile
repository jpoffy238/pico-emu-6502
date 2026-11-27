CC := gcc
CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Iinclude -Icommon/include

# CPU-independent bus/device code comes from the pico-emu-common submodule;
# only cpu6502.c and this repo's own tests are specific to this CPU.
COMMON_SRC := common/src/bus.c common/src/ram_device.c
SRC := src/cpu6502.c
TEST_SRC := test/test_cpu6502.c
BUILD_DIR := build
TEST_BIN := $(BUILD_DIR)/test_cpu6502

.PHONY: test clean

test: $(TEST_BIN)
	./$(TEST_BIN)

$(TEST_BIN): $(COMMON_SRC) $(SRC) $(TEST_SRC)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -rf $(BUILD_DIR)
