RTEMS_PREFIX ?= /Users/s91684/r/opt/rtems/7
BSP ?= arm-rtems7-raspberrypi2

CC := $(RTEMS_PREFIX)/bin/arm-rtems7-gcc
OBJCOPY := $(RTEMS_PREFIX)/bin/arm-rtems7-objcopy
PKG_CONFIG := PKG_CONFIG_PATH=$(RTEMS_PREFIX)/lib/pkgconfig pkg-config

COMMON_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(BSP)) -O2 -g -Wall -Wextra
CFLAGS := $(COMMON_CFLAGS) -DENABLE_QEMU_BRIDGE_SIM=0
SIM_CFLAGS := $(COMMON_CFLAGS) -DENABLE_QEMU_BRIDGE_SIM=1 -DBLINK_INTERVAL_DEFAULT_MS=750
LDLIBS := $(shell $(PKG_CONFIG) --libs $(BSP))

.PHONY: all qemu-sim clean

all: kernel.img

qemu-sim: kernel_qemu_sim.img

gpio_blink.exe: gpio_blink.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

kernel.img: gpio_blink.exe
	$(OBJCOPY) -O binary --strip-all $< $@

gpio_blink_qemu_sim.exe: gpio_blink.c
	$(CC) $(SIM_CFLAGS) -o $@ $< $(LDLIBS)

kernel_qemu_sim.img: gpio_blink_qemu_sim.exe
	$(OBJCOPY) -O binary --strip-all $< $@

clean:
	rm -f gpio_blink.exe kernel.img gpio_blink_qemu_sim.exe kernel_qemu_sim.img
