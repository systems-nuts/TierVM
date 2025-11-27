#!/bin/bash

set -e

# Only configure if build directory doesn't exist
if [ ! -d "qemu/build" ]; then
  echo "Configuring QEMU build..."
  mkdir -p qemu/build
  pushd qemu/build
  ../configure --target-list=x86_64-softmmu \
               --enable-kvm \
               --disable-werror \
               --disable-docs
  popd
fi

# Build QEMU
echo "Building QEMU..."
pushd qemu/build
make -j$(nproc)
popd

echo "QEMU build completed successfully!"
