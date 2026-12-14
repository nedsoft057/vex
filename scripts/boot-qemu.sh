#!/bin/bash
# Build and boot a QNX 8.0 x86_64 target in QEMU, then copy Vex onto it.
#
# Needs: QNX SDP 8.0 installed (QNX Everywhere licence), qemu-system-x86_64,
# sshpass. Works without KVM (software emulation), which is how Vex was
# developed and measured.
#
#   QNX_SDP=~/qnx800 ./scripts/boot-qemu.sh
set -euo pipefail

QNX_SDP=${QNX_SDP:-$HOME/qnx800}
VM_DIR=${VM_DIR:-$HOME/vex-vm}
REPO=$(cd "$(dirname "$0")/.." && pwd)

# shellcheck disable=SC1091
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null

# 1. Build Vex with the QNX toolchain.
make -C "$REPO" ARCH=x86_64

# 2. Build a stock QNX 8.0 QEMU image with mkqnximage.
mkdir -p "$VM_DIR"
cd "$VM_DIR"
if [ ! -f output/ifs.bin ]; then
    mkqnximage --type=qemu --arch=x86_64 --noprompt --build
fi

# 3. Boot it headless. -cpu max matters without KVM: QEMU's default CPU model
#    is missing features QNX 8.0 expects, and the kernel never reaches the
#    serial console. SSH is forwarded to localhost:2222.
if [ -f output/qemu.pid ] && kill -0 "$(cat output/qemu.pid)" 2>/dev/null; then
    echo "QEMU already running"
else
    accel=""
    [ -w /dev/kvm ] && accel="-enable-kvm"
    qemu-system-x86_64 $accel -cpu max -smp 2 -m 1G \
        -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
        -netdev user,id=net0,hostfwd=tcp::2222-:22 \
        -device virtio-net-pci,netdev=net0 \
        -object rng-random,filename=/dev/urandom,id=rng0 \
        -device virtio-rng-pci,rng=rng0 \
        -kernel output/ifs.bin -display none \
        -serial file:output/qemu.out -monitor none \
        -pidfile output/qemu.pid -daemonize
    echo "Waiting for QNX to boot..."
    until grep -q "Startup complete" output/qemu.out 2>/dev/null; do sleep 2; done
fi

# 4. Copy the binaries to the target (default mkqnximage login: root/root).
SSH_OPTS=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
          -o PreferredAuthentications=keyboard-interactive -o LogLevel=ERROR)
sshpass -p root ssh "${SSH_OPTS[@]}" -p 2222 root@localhost 'mkdir -p /data/home/root/vex'
sshpass -p root scp "${SSH_OPTS[@]}" -P 2222 \
    "$REPO"/build/x86_64/{vex,actuator,controller,pumpd,pumpctl} "$REPO"/tests/run_tests.sh \
    root@localhost:/data/home/root/vex/

echo
echo "Ready. Run Vex on the target:"
echo "  sshpass -p root ssh -p 2222 root@localhost"
echo "  cd /data/home/root/vex"
echo "  ./vex matrix -s ./actuator -c './controller -n 8'"
echo "  sh run_tests.sh            # the full test suite"
