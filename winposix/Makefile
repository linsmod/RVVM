# winposix - a POSIX-shaped layer on top of Win32
#
# Standalone: no RVVM sources, no MSYS, no Cygwin, no pthread. Only the
# MinGW-w64 toolchain (plus ws2_32, which comes with it).
#
#   make            build libwinposix.a and the selftest
#   make lib         build libwinposix.a only
#   make test        build and run the selftest
#   make clean

CC      ?= gcc
AR      ?= ar
CFLAGS  ?= -O2 -g
WARN    := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
BUILD   := build
LIB     := $(BUILD)/libwinposix.a
TEST    := $(BUILD)/wp_selftest.exe

INCLUDES := -I. -Iinclude

# Feature switches, see winposix.h. Empty by default: the layer promises
# MinGW's own constants and does not rename the caller's stat/socket.
# Pass e.g. CPPFLAGS=-DWP_REDIRECT_STAT=1 to turn one on.
CPPFLAGS ?=

ALL_CPPFLAGS := $(CPPFLAGS) $(INCLUDES)
ALL_CFLAGS   := $(CFLAGS) $(WARN) -std=gnu11

SRCS := winposix_util.c winposix_socket.c winposix_fs.c winposix_thread.c winposix_misc.c winposix_shim.c
OBJS := $(SRCS:%.c=$(BUILD)/obj/%.o)

.PHONY: all lib test clean

all: lib $(TEST)

lib: $(LIB)

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(ALL_CPPFLAGS) -c $< -o $@

$(LIB): $(OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

$(TEST): demo/wp_selftest.c $(LIB)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(ALL_CPPFLAGS) -DWP_SOCKET_TESTS $< -o $@ $(LIB) -lws2_32

test: $(TEST)
	./$(TEST)

clean:
	rm -rf $(BUILD)
