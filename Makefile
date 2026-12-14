# Vex: build with the QNX SDP 8.0 toolchain.
#   source ~/qnx800/qnxsdp-env.sh && make            (x86_64, for QEMU)
#   make ARCH=aarch64le                               (Raspberry Pi 4/5)

ARCH    ?= x86_64
CC      := qcc -Vgcc_nto$(ARCH)
CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -Isrc
OUT     := build/$(ARCH)
BINS    := vex actuator supervisor controller

all: $(addprefix $(OUT)/,$(BINS))

$(OUT)/%: src/%.c src/libvex.c src/vex.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< src/libvex.c

$(OUT):
	mkdir -p $@

clean:
	rm -rf build

.PHONY: all clean
