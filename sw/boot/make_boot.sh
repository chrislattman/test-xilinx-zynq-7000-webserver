#!/bin/sh
# Builds the two boot images from the Vitis outputs (build the FSBL and the
# app in Vitis first):
#
#   build/selector.bin  QSPI offset 0x0, programmed once
#   build/BOOT.BIN      slot image: program at 0x200000 (slot A) for the first
#                       install, or upload it through the web page
#
# Needs bootgen from Vitis 2025.2 on PATH (source <Vitis>/settings64.sh).
set -e
cd "$(dirname "$0")"
mkdir -p build
bootgen -arch zynq -image selector.bif -o build/selector.bin -w on
bootgen -arch zynq -image slot.bif -o build/BOOT.BIN -w on
ls -l build/selector.bin build/BOOT.BIN
