# AIACC QEMU device model

Phase 2 of the project: the device exists, enumerates, and its whole register
file behaves. Nothing fetches descriptors yet — that is phase 4.

## What is here

| File | Role |
|---|---|
| `aiacc_core.c` / `.h` | The register file and admin state machine. **Includes no QEMU headers.** Spec §3, §4, §5, §8, §10. |
| `aiacc.c` | The QEMU adaptor: QOM type, PCI config space, three BARs, MSI-X, timer, migration. |
| `apply-to-qemu.sh` | Installs the above into a QEMU checkout and patches the build files. |
| `hw-misc-*.fragment` | The exact Kconfig and meson stanzas the script appends. |

### Why the split

`aiacc_core.c` reaches the outside world through five function pointers
(`AiaccCoreOps`): send an MSI-X message, ask whether MSI-X is enabled, drive
INTA#, read the clock, arm a timer. That is the entire dependency.

Consequently `test/host/` links the *shipping* core against a stub
implementation of those five and drives the whole register file natively — no
QEMU tree, no guest, no root, 61 tests in well under a second. When phase 3's
driver and this model disagree about some corner of §4, the argument gets
settled by a unit test rather than by a boot.

The cost is one indirection on the interrupt path. For a device whose compute
is deliberately trivial, that is not a cost worth caring about.

## Building

```sh
./apply-to-qemu.sh ~/src/qemu
cd ~/src/qemu
./configure --target-list=aarch64-softmmu
make -j$(nproc)
```

The script is idempotent, so re-run it after every edit here. To produce a
patch series against your own tree:

```sh
./apply-to-qemu.sh ~/src/qemu --commit
git -C ~/src/qemu format-patch -1 -o patches/
```

A checked-in `.patch` would only apply to the exact QEMU revision it was
generated from — `hw/misc/Kconfig` and `hw/misc/meson.build` change constantly
upstream — so the script edits them programmatically instead.

## Running

```sh
qemu-system-aarch64 \
    -M virt -cpu cortex-a57 -smp 2 -m 1G -nographic \
    -kernel Image -append 'console=ttyAMA0 root=/dev/vda' \
    -drive file=rootfs.ext4,if=virtio,format=raw \
    -device aiacc,id=acc0,serial=0x0123456789abcdef
```

Properties (spec §14, plus two model-only latencies):

| Property | Default | Effect |
|---|---|---|
| `num-queues` | 4 | `CAP.NUMQ` |
| `msix-vectors` | 8 | MSI-X table size |
| `max-queue-entries` | 1024 | `CAP.MQES` |
| `pm-lossy` | false | D3→D0 loses register state; clears `No_Soft_Reset` |
| `dma-latency-us` | 0 | Per-descriptor delay (phase 4) |
| `serial` | 0 | Device Serial Number capability |
| `strict-default` | false | Reset value of `CTRL.STRICT` |
| `no-flr` | false | Hide the FLR capability, to test the soft-reset fallback |
| `reset-latency-us` | 0 | **Not in the spec.** Makes `CTRL.RST` take time, so the driver's poll loop is real |
| `enable-latency-us` | 0 | **Not in the spec.** Makes `STATUS.RDY` lag `CTRL.EN` |

The two latency properties exist because with an instantaneous model every
poll-with-timeout loop succeeds on the first read, and a driver that forgot the
timeout entirely would still pass. Set `reset-latency-us=50000` in CI.

## Bring-up checks

**Step 1 — enumeration.**

```
lspci -d 1b36:1ace -vvv
```

Expect `Processing accelerators: Red Hat, Inc. Device 1ace`, three memory
regions (64 KiB, 4 KiB, 1 MiB prefetchable), `MSI-X: Enable- Count=8 Masked-`,
a Power Management capability, an Express Endpoint capability advertising
`FLReset+`, and the AER and DSN extended capabilities.

**Step 2 — registers readable before any driver exists.**

`resource0` supports `mmap()` but not `read()`, so `hexdump` will not do it:

```sh
python3 - <<'EOF'
import mmap, os, struct
fd = os.open("/sys/bus/pci/devices/0000:00:01.0/resource0", os.O_RDWR | os.O_SYNC)
m = mmap.mmap(fd, 4096)
print("MAGIC   %#010x" % struct.unpack("<I", m[0x00:0x04])[0])   # 0x41494143
print("VERSION %#010x" % struct.unpack("<I", m[0x04:0x08])[0])   # 0x01000000
print("CAP     %#018x" % struct.unpack("<Q", m[0x08:0x10])[0])
EOF
```

**Steps 3–6** (reset self-clears, doorbells counted, `INT_FORCE` raises the
mapped vector) are covered by `test/host/` and are re-checkable from the guest
with the same mmap trick.

## Version-sensitive API points

The model targets **QEMU 9.1/9.2**. It has not been compiled against a real
QEMU tree in this repository — there was no network access to fetch one — so
expect to adjust these six places, all of them in `aiacc.c`:

| # | Symbol | Note |
|---|---|---|
| 1 | `rc->phases.hold` | Gained a `ResetType` argument in 9.1. On 9.0 drop it; on 8.x use `dc->reset` with a `DeviceState *`. |
| 2 | `aiacc_class_init(ObjectClass *, void *data)` | Became `const void *data` in 10.0. |
| 3 | `static Property aiacc_properties[]` | Became `static const Property` in 10.0, and `DEFINE_PROP_END_OF_LIST()` went away. |
| 4 | `(const VMStateField[])` | The `const` is required from 9.2 and rejected before ~8.2. |
| 5 | `system_ss` in the meson fragment | Called `softmmu_ss` before 8.2. |
| 6 | `pci_pm_init()` | Added in 8.1. On older trees use `pci_add_capability(pdev, PCI_CAP_ID_PM, ...)` and set the PMC and write mask by hand. |

Run `scripts/checkpatch.pl` before proposing anything upstream; see
`docs/phase2-notes.md` §7.1 for the known coding-style split.

## Tests

```sh
make -C ../test check     # spec/header consistency + 61 register tests
make -C ../test asan      # the same, under ASan and UBSan
```
