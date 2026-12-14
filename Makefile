# Vex: build with the QNX SDP 8.0 toolchain.
#   source ~/qnx800/qnxsdp-env.sh && make            (x86_64, e.g. QEMU)
#   make ARCH=aarch64le                               (Raspberry Pi 4/5)
#
# Outputs in build/$(ARCH)/:
#   libvex.a                 link into the programs you want to test
#   vex                      the runner
#   actuator, controller     examples/brake (native message passing)
#   pumpd, pumpctl           examples/pump  (resource manager + devctl)

ARCH    ?= x86_64
CC      := qcc -Vgcc_nto$(ARCH)
AR      := nto$(ARCH)-ar
CFLAGS  := -O2 -Wall -Wextra -Werror -std=gnu11 -Iinclude
OUT     := build/$(ARCH)

all: $(OUT)/libvex.a $(OUT)/vex $(OUT)/actuator $(OUT)/controller $(OUT)/pumpd $(OUT)/pumpctl

$(OUT):
	mkdir -p $@

$(OUT)/libvex.o: src/libvex.c src/vex_internal.h include/vex.h | $(OUT)
	$(CC) $(CFLAGS) -c -o $@ $<

$(OUT)/libvex.a: $(OUT)/libvex.o
	$(AR) rcs $@ $^

$(OUT)/vex: src/vex.c $(OUT)/libvex.a
	$(CC) $(CFLAGS) -o $@ $< $(OUT)/libvex.a

$(OUT)/actuator: examples/brake/actuator.c examples/brake/brake.h $(OUT)/libvex.a
	$(CC) $(CFLAGS) -Iexamples/brake -o $@ $< $(OUT)/libvex.a

$(OUT)/controller: examples/brake/controller.c examples/brake/brake.h $(OUT)/libvex.a
	$(CC) $(CFLAGS) -Iexamples/brake -o $@ $< $(OUT)/libvex.a

$(OUT)/pumpd: examples/pump/pumpd.c examples/pump/pump.h $(OUT)/libvex.a
	$(CC) $(CFLAGS) -Iexamples/pump -o $@ $< $(OUT)/libvex.a

$(OUT)/pumpctl: examples/pump/pumpctl.c examples/pump/pump.h $(OUT)/libvex.a
	$(CC) $(CFLAGS) -Iexamples/pump -o $@ $< $(OUT)/libvex.a

clean:
	rm -rf build

.PHONY: all clean
