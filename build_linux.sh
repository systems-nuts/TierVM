#!/bin/bash

set -e

# Change to the Linux source directory
pushd ./linux

# Copy the external defconfig
cp ../defconfig .config

# Configure the kernel with the provided defconfig
make olddefconfig

make -j$(nproc)
