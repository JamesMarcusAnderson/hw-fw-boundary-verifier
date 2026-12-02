# seamcheck - cross-boundary hardware/firmware verification
# Pure C11, zero dependencies. Original work, written from scratch.

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -O2
BUILD   := build
BIN     := $(BUILD)/seamcheck

SRCS := src/hwfw_model.c src/hwfw_verify.c src/hwfw_main.c
OBJS := $(SRCS:src/%.c=$(BUILD)/%.o)

all: $(BIN)

$(BIN): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

$(BUILD)/%.o: src/%.c src/hwfw.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

test: $(BIN)
	./tests/run_tests.sh

asan: CFLAGS = -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined
asan: clean all test

clean:
	rm -rf $(BUILD)

.PHONY: all test asan clean
