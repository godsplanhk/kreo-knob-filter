UNAME_S := $(shell uname -s)
CFLAGS  := -Wall -Wextra -Werror -O2 -Icommon

ifeq ($(UNAME_S),Darwin)
CC      := clang
OBJCFLAGS := -Wall -Wextra -Wno-deprecated-declarations -O2 -Icommon -fobjc-arc
FRAMEWORKS := -framework Cocoa -framework ApplicationServices -framework CoreGraphics -framework CoreFoundation
SRC     := macos/kreo-knob-filter-mac.m
else
CC      := gcc
EV_CFLAGS := $(shell pkg-config --cflags libevdev)
EV_LIBS   := $(shell pkg-config --libs libevdev)
SRC     := linux/kreo-knob-filter.c
endif

.PHONY: all test install uninstall clean

all: kreo-knob-filter

kreo-knob-filter: $(SRC) common/filter.h
ifeq ($(UNAME_S),Darwin)
	$(CC) $(OBJCFLAGS) -o $@ $(SRC) $(FRAMEWORKS)
else
	$(CC) $(CFLAGS) $(EV_CFLAGS) -o $@ $(SRC) $(EV_LIBS)
endif

test_filter: tests/test_filter.c common/filter.h
	$(CC) $(CFLAGS) -o $@ tests/test_filter.c

test: test_filter
	./test_filter

install:
	./install.sh

uninstall:
	./uninstall.sh

clean:
	rm -f kreo-knob-filter test_filter
