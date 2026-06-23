RTEMS_PREFIX ?= /Users/s91684/r/opt/rtems/7
BSP ?= arm-rtems7-raspberrypi2

CC := $(RTEMS_PREFIX)/bin/arm-rtems7-gcc
OBJCOPY := $(RTEMS_PREFIX)/bin/arm-rtems7-objcopy
PKG_CONFIG := PKG_CONFIG_PATH=$(RTEMS_PREFIX)/lib/pkgconfig pkg-config

CFLAGS := $(shell $(PKG_CONFIG) --cflags $(BSP)) -O2 -g -Wall -Wextra
LDLIBS := $(shell $(PKG_CONFIG) --libs $(BSP))

.PHONY: all clean

all: kernel.img

gpio_blink.exe: gpio_blink.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

kernel.img: gpio_blink.exe
	$(OBJCOPY) -O binary --strip-all $< $@

clean:
	rm -f gpio_blink.exe kernel.img
