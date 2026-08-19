# Phase 2 — implementation notes

The QEMU device model, MMIO only. What follows is the set of decisions that
were not simply transcription of `aiacc-spec-v1.0.md`, plus what is knowingly
missing.

---

## 1. The model is split in two

`qemu/aiacc_core.c` holds every rule from §3, §4, §5, §8 and §10 and includes
no QEMU header. `qemu/aiacc.c` holds the QOM type, PCI configuration space,
the three BARs, MSI-X, the timer and migration, and forwards MMIO straight
into the core. The seam is `AiaccCoreOps`, five function pointers: send an
MSI-X message, report whether MSI-X is enabled, drive INTA#, read the clock,
arm a timer.

The reason is testability. `test/host/` links the shipping core against a stub
`AiaccCoreOps` with a hand-cranked clock and an interrupt log, and runs 61
tests in a fraction of a second with no QEMU tree and no guest. Once phase 3
starts, "the driver and the model disagree about the CQ head doorbell" becomes
a unit test instead of a boot-and-printk session.

It also keeps `aiacc.c` short enough that the QEMU-specific parts — which are
the parts most likely to need adjusting for a different QEMU version — are all
in one place.

---

## 2. Where the specification was silent, and what was chosen

### 2.1 Doorbell validation order

§5.1 tabulates `T ≥ SQ_SIZE` (fatal) above "queue not enabled" (non-fatal). The
model checks queue state **first**.

`SQ_SIZE` is cfg-locked and only meaningful while the queue is enabled; on a
disabled queue it is usually still 0, so a literal reading turns every stray
doorbell to an unconfigured queue into a fatal `ERR_BAD_TAIL`. That converts a
benign driver bug into a device halt. State first, bounds second.

### 2.2 An out-of-range `CTRL.MPS`

§4.2 says MPS "must lie within `[MPSMIN, MPSMAX]`" and does not say what
happens if it does not. The model discards the field — the old value stays —
and latches nothing. `ERR_QUEUE_STATE` would have been the closest existing
bit, but its description is specifically about queues.

The alternative, rejecting at `CTRL.EN` 0→1 time with `ERR_QUEUE_CFG`, was
rejected as too violent for what is a configuration typo.

### 2.3 No `ADMIN` interrupt when `RDY` comes up

§4.3 lists the `ADMIN` source as "soft reset done, queue enable/disable done,
quiesce complete". Device enable is not on that list, and §4.2 says only that
`RDY` follows `CTRL.EN` within `CAP.TO`. So the model raises nothing and the
driver polls, which is what §11.1 step 14 tells it to do anyway.

### 2.4 A queue base of 0 is invalid

DMA address 0 is theoretically legal. It is also the reset value of `SQ_BASE`,
so accepting it means "enabled a queue I never configured" produces silent
garbage rather than `ERR_QUEUE_CFG`. Treated as invalid.

### 2.5 Writes during `RST_ACTIVE`

§8.2 does not say. The model drops all register writes while the reset is in
progress, rather than letting them land and then be partly undone by the
completing reset. Reads work throughout, so the driver can poll `RST`.

### 2.6 The error capture registers are not cleared by clearing `ERR_STATUS`

§4.4 says `ERR_INFO`/`ERR_CID`/`ERR_ADDR` capture the first error since
`ERR_STATUS` last went to zero, and that clearing re-arms the capture. It does
not say the capture registers themselves are cleared, so they are not — they
hold the previous evidence until a new first failure overwrites it. That is how
real first-failure data capture behaves, and it means a driver that reads
`ERR_STATUS` then `ERR_INFO` in that order still gets matching data.

They *are* cleared by every reset scope, per §8.2 item 4.

### 2.7 `CTRL.STRICT` after a soft reset

§8.2 says "`CTRL` is cleared except `RST`", but `STRICT`'s reset value comes
from the `strict-default` property (§14). A reset restores the property value,
not zero — otherwise `strict-default=on` would survive exactly until the
driver's first reset, which is step 5 of initialisation.

### 2.8 "The number of vectors the host actually allocated"

§4.3 rule 4 collapses out-of-range vector indices onto vector 0, based on how
many vectors the host allocated. The device cannot observe a driver's
`pci_alloc_irq_vectors()` call. The model uses the `msix-vectors` property, the
table size, as the stand-in — so `msix-vectors=1` reproduces the driver's
fallback path.

`msix-vectors` is capped at 16 rather than the PCI maximum, because `VEC_MAP`
is a 32-bit register of 4-bit fields and cannot name a seventeenth vector.

### 2.9 A `CTRL` write while `STATUS.FATAL` is set

Rule A6 permits "`CTRL.RST`". Read as: the write is honoured for its `RST` bit
and for nothing else. Writing `CTRL = EN | RST` while fatal resets the device
and does not enable it.

### 2.10 The scratchpad after FLR

§8.1 says the contents are undefined. The model fills BAR4 with `0xff` rather
than zero, so a driver that quietly assumes zeroed SRAM fails loudly and
deterministically instead of working by accident on this model and failing on
the next one.

---

## 3. Two properties that are not in §14

| Property | Default | Why |
|---|---|---|
| `reset-latency-us` | 0 | `CTRL.RST` self-clears after this delay instead of instantly |
| `enable-latency-us` | 0 | `STATUS.RDY` lags `CTRL.EN` by this delay |

With an instantaneous model, every "poll with a `CAP.TO`-derived timeout" loop
succeeds on its first read — and so would a driver that omitted the timeout
entirely, or that inverted the sense of the poll. These make the loop real.
`aiacc_core_init()` refuses a latency at or above `CAP.TO` (500 ms), so the
model can never be configured to fail a conforming driver.

---

## 4. What phase 2 deliberately does not do

- No descriptor fetch, no DMA, no completion posting (§6, §7). The queues track
  their indices and phase, and nothing consumes them. `STATUS.INFLIGHT` and
  `STATUS.BUSY` are computed from a counter that only the tests move.
- No interrupt coalescing. `IRQ_COAL` is a readable, writable register with no
  behaviour behind it; §4.3 only gives coalescing meaning for `CQ` sources.
- No watchdog. `WATCHDOG` stores a value; nothing times out because nothing is
  in flight.
- `ERR_INJECT` arms correctly and `aiacc_core_inject_take()` implements the
  skip/repeat/one-shot semantics — but nothing calls it yet, because injection
  fires "on the next descriptor".
- `aiacc.c` has **not been compiled against a real QEMU tree**. There was no
  network access to fetch one. `aiacc_core.c` is fully compiled, warning-clean
  under `-Wall -Wextra -Wshadow`, and clean under ASan and UBSan;
  `qemu/README.md` lists the six QEMU API points most likely to need adjusting.

Interrupt *delivery* was pulled forward into phase 2 even though the README
puts MSI-X in phase 4, because `INT_FORCE`, `INT_MASK` and `VEC_MAP` are
registers, and bring-up checklist step 6 is verifiable the moment the register
file exists. Phase 4 adds the `CQ` sources on top; the delivery machinery is
already there and already tested.

---

## 5. Things worth understanding from this phase

**The interrupt edge is taken on the masked value, not the raw one.**
`deliver = INT_STATUS & ~INT_MASK & IRQ_EN`, and a message goes out on any
0→1 transition of `deliver`. §4.3 rule 3 — "unmasking a source whose status bit
is already set generates a message immediately" — then falls out for free
rather than being a special case. Model it the other way, taking the edge on
`INT_STATUS` alone, and you have reintroduced the exact lost-interrupt race the
rule exists to prevent: driver polls, device sets the bit while interrupts are
masked, driver unmasks, nothing ever arrives.

**A 64-bit counter read from a 32-bit bus is not atomic, and pretending it is
hides a real bug.** §4.5's latch protocol — reading the low word snapshots the
high word into a shadow — is modelled exactly, including the stale value you
get by reading the high word first. It costs nine `uint32_t` of state and it
means the driver's sysfs code has to encapsulate the ordering in one helper,
which is what real drivers do.

**Rule A2 has to be implemented by the device, not by the bus.** The obvious
`MemoryRegionOps` has `.valid.min_access_size = 4`, which makes QEMU reject or
split malformed accesses before the device ever sees them. Then an 8-byte read
of a 32-bit register quietly becomes two 4-byte reads and returns real data
instead of all ones, and A2 is untestable from the guest. The model accepts
1..8 bytes, aligned or not, and does the dropping itself.

**"Reset" is four different scopes and they differ in what survives.** FLR
takes everything. `CTRL.RST` preserves queue base addresses, sizes and
statistics, so a driver recovering from a fatal error re-enables without
reallocating rings — a deliberate deviation from "reset means reset", recorded
in §8.2 item 5 and Appendix B item 2. A lossy D3 exit takes the queue
configuration but keeps the statistics, because `STAT_D3_ENTRIES` is what the
runtime-PM test asserts on. A per-queue reset touches one queue. Getting these
wrong is invisible until the error-recovery path runs.

**Fatal errors post no completions.** Appendix B item 1 chose this on purpose:
the driver has to time out and reclaim its own descriptors. `test_fatal_gating`
pins the behaviour down now so that phase 4 cannot quietly make the happy path
tidier at the cost of the recovery path.

---

## 6. Verification

```sh
make -C test check
```

- `test/spec_check.py` — 199 assertions that every register offset, opcode,
  status code, descriptor flag, error bit and interrupt source in the
  specification's tables has a matching definition at the same value in
  `include/aiacc_regs.h`, including that the "Fatal?" column of §4.4 agrees
  with `AIACC_ERR_FATAL_MASK`. This is the guard against quiet drift: someone
  moves a register in the header, everything still builds, and the document is
  now a lie.
- `test/host/test_core.c` — 61 tests over the model, each naming the clause it
  enforces. Clean under `-Wall -Wextra -Wshadow -Wstrict-prototypes` and under
  `-fsanitize=address,undefined`.

Two bugs were found by writing the tests rather than by reading the code:
64-bit queue-base registers were unreachable through their high-word alias at
`+0x04`, and an 8-byte read of `SQ_BASE` was truncated to 32 bits by an
`aiacc_queue_read()` that returned `uint32_t`. Both would have surfaced in
phase 3 as a driver that programmed a ring above 4 GiB and got silence.

---

## 7. Known cleanups

### 7.1 Coding style

`aiacc.c` is QEMU style (4 spaces). `aiacc_core.c`,
`aiacc_core.h` and `aiacc_regs.h` are kernel style (tabs), because
`aiacc_regs.h` is shared verbatim with the kernel driver and libaiacc and
should read like a kernel header there. QEMU's `checkpatch.pl` will reject the
tabs. The fix is a mechanical reindent of the two core files before any
upstream submission; it is deferred rather than overlooked.

### 7.2 Device and vendor id

`1b36:1ace` is provisional. Upstreaming would need an allocation recorded in
`docs/specs/pci-ids.rst`.

### 7.3 Migration

`vmstate_aiacc` covers the core scalars, the queue array and the admin timer,
and BAR4 rides along as a normal RAM region. It has not been exercised — no
`migrate` test has been run — so treat the version numbering as provisional
until phase 8 adds one.
