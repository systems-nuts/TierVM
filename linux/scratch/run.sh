#!/bin/bash

# System configuration variables
PHYSICAL_CORES=4
THREADS=1
SMP=$((PHYSICAL_CORES * THREADS))
MEMORY="4G"           # Total memory across NUMA nodes
MEMORY_PER_NODE="2G"  # Memory per NUMA node
VM_SSH_PORT=2222
HOST_SSH_PORT=22
KERNEL_PATH="linux/arch/x86/boot/bzImage"

# NUMA node configuration
NUMA_NODES=2          # Number of NUMA nodes

# Check if OVMF firmware exists
OVMF_PATH="/usr/share/ovmf/OVMF.fd"
if [ ! -f "$OVMF_PATH" ]; then
    echo "Error: OVMF firmware not found at $OVMF_PATH"
    exit 1
fi

# Check if disk image exists
DISK_IMAGE="disk.qcow2"
if [ ! -f "$DISK_IMAGE" ]; then
    echo "Error: Disk image not found: $DISK_IMAGE"
    exit 1
fi

# Construct NUMA options
NUMA_OPTS=""
#for ((i=0; i<NUMA_NODES; i++)); do
#    NUMA_OPTS="$NUMA_OPTS -object memory-backend-ram,size=$MEMORY_PER_NODE,id=mem$i"
#    NUMA_OPTS="$NUMA_OPTS -numa node,memdev=mem$i"
#done

KERNEL_OPTS=""
if [ -f "$KERNEL_PATH" ]; then
    KERNEL_OPTS="-kernel ${KERNEL_PATH}"
fi

# Launch QEMU command
qemu-system-x86_64 \
    -machine accel=kvm,type=q35,nvdimm=on \
    -cpu host \
    -smp "$SMP",sockets=1,cores="$PHYSICAL_CORES",threads="$THREADS",maxcpus="$SMP" \
    -m "$MEMORY" \
    $NUMA_OPTS \
    -serial stdio \
    -vga virtio \
    -parallel none \
    -device virtio-net-pci,netdev=network \
    -netdev user,id=network,hostfwd=tcp::"${VM_SSH_PORT}"-:"${HOST_SSH_PORT}" \
    -object iothread,id=io \
    -device virtio-blk-pci,drive=disk,iothread=io \
    -drive if=none,id=disk,cache=none,format=qcow2,aio=threads,file="$DISK_IMAGE" \
    -bios "$OVMF_PATH" \
    $KERNEL_OPTS \
    -append "console=ttyS0 root=/dev/vda1 rw nokaslr" \
    -usbdevice tablet
