#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Install the AIACC device model into a QEMU checkout.
#
#   ./apply-to-qemu.sh /path/to/qemu            copy and patch the build files
#   ./apply-to-qemu.sh /path/to/qemu --commit   also create a git commit
#
# Why a script and not a checked-in .patch: a unified diff against
# hw/misc/Kconfig and hw/misc/meson.build only applies to the exact QEMU
# revision it was generated from, and those two files change constantly
# upstream. The script edits them idempotently instead, then lets git produce
# a patch that is correct for *your* tree:
#
#   ./apply-to-qemu.sh ~/src/qemu --commit
#   git -C ~/src/qemu format-patch -1 -o /path/to/pcie-ai-accel/qemu/patches
#
# Re-running is safe: every step checks for its own result first.

set -eu

usage() {
    echo "usage: $0 /path/to/qemu [--commit]" >&2
    exit 2
}

[ $# -ge 1 ] || usage
QEMU_TREE=$1
COMMIT=${2:-}

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
TOP=$(CDPATH= cd -- "$HERE/.." && pwd)

[ -f "$QEMU_TREE/hw/misc/meson.build" ] || {
    echo "$QEMU_TREE does not look like a QEMU source tree" >&2
    exit 1
}

DEST=$QEMU_TREE/hw/misc

# ------------------------------------------------------------------
# 1. Sources
# ------------------------------------------------------------------
# aiacc_regs.h is the single copy shared with the kernel driver and libaiacc.
# It is copied, not linked, so the QEMU tree stays self-contained; re-run this
# script after editing it.

for f in aiacc.c aiacc_core.c aiacc_core.h; do
    cp "$HERE/$f" "$DEST/$f"
    echo "  copied hw/misc/$f"
done
cp "$TOP/include/aiacc_regs.h" "$DEST/aiacc_regs.h"
echo "  copied hw/misc/aiacc_regs.h"

# ------------------------------------------------------------------
# 2. Kconfig
# ------------------------------------------------------------------

if grep -q '^config AIACC$' "$DEST/Kconfig"; then
    echo "  hw/misc/Kconfig already has AIACC"
else
    {
        echo ""
        sed '/^#/d' "$HERE/hw-misc-Kconfig.fragment"
    } >> "$DEST/Kconfig"
    echo "  patched hw/misc/Kconfig"
fi

# ------------------------------------------------------------------
# 3. meson.build
# ------------------------------------------------------------------

if grep -q "CONFIG_AIACC" "$DEST/meson.build"; then
    echo "  hw/misc/meson.build already has AIACC"
else
    sed '/^#/d;/^$/d' "$HERE/hw-misc-meson.fragment" >> "$DEST/meson.build"
    echo "  patched hw/misc/meson.build"
fi

# ------------------------------------------------------------------
# 4. Optional commit
# ------------------------------------------------------------------

if [ "$COMMIT" = "--commit" ]; then
    git -C "$QEMU_TREE" add hw/misc/aiacc.c hw/misc/aiacc_core.c \
        hw/misc/aiacc_core.h hw/misc/aiacc_regs.h \
        hw/misc/Kconfig hw/misc/meson.build
    git -C "$QEMU_TREE" commit -q -F - <<'EOF'
hw/misc: add the AIACC fixed-point vector accelerator

AIACC is a synthetic PCI Express endpoint that performs INT8 vector
operations on buffers in host memory. It exists as a target for driver
work: enumeration, 64-bit BAR pairs, a dedicated MSI-X BIR, a
prefetchable scratchpad region, descriptor rings in coherent DMA memory,
completion ordering under a weak memory model, reset, error injection and
runtime power management.

The register semantics live in aiacc_core.c, which includes no QEMU
headers and is unit-tested natively; aiacc.c is the QOM and PCI adaptor.

This commit implements configuration space, the three BARs, the BAR0
register file, doorbells, interrupt delivery, all four reset scopes and
D0/D3hot. The descriptor engine is not yet present.

Interface specification: docs/aiacc-spec-v1.0.md in the pcie-ai-accel
project.
EOF
    echo "  committed to $QEMU_TREE"
fi

cat <<EOF

Done. Next:

  cd $QEMU_TREE
  ./configure --target-list=aarch64-softmmu
  make -j\$(nproc)
  ./build/qemu-system-aarch64 -M virt -device aiacc,help
EOF
