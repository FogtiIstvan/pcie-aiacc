# AIACC — PCIe Fixed-Point Vector Accelerator
## Hardware Interface Specification, Revision 1.0

| | |
|---|---|
| Document status | Draft, pre-implementation |
| Interface version | 1.0.0 |
| Endianness | Little-endian, all registers and in-memory structures |
| Target platform | aarch64 guest under QEMU (`virt` machine, PCIe host bridge) |

---

## 0. Scope and design intent

AIACC is a synthetic PCI Express endpoint that performs fixed-point (INT8) vector
operations on buffers in host memory. It is modelled in QEMU and driven by a Linux
kernel driver.

**The compute is deliberately trivial.** Every operation is a single pass over an
INT8 array. The purpose of the device is to be a realistic vehicle for the parts of
a driver that are genuinely hard: enumeration, BAR mapping, descriptor rings in
coherent DMA memory, streaming DMA of payload buffers, MSI-X vectoring, completion
ordering under a weak memory model, reset, error recovery and runtime power
management.

### 0.1 Non-goals for revision 1.0

- Scatter-gather lists. All buffers are physically contiguous in DMA address space.
  (Field reserved; see §12.)
- SR-IOV, multiple physical functions, P2PDMA, ATS/PRI.
- Floating point of any kind.
- Command arbitration beyond simple round-robin across queues.
- Doorbell-less (polled) submission.

### 0.2 Compatibility rule

`VERSION` is `major.minor.patch`.

- **major** change = incompatible register or descriptor layout. A driver MUST refuse
  to bind if `VERSION.major` differs from the value it was built against.
- **minor** change = backwards-compatible additions (new opcodes, new capability bits,
  registers in previously-reserved space). A driver built for a lower minor MUST still
  work.
- **patch** = behavioural fixes only.

Reserved register bits read as zero and MUST be written as zero. Reserved descriptor
fields MUST be written as zero; see `CTRL.STRICT` (§4.2) for enforcement.

---

## 1. Workload model

The device operates on arrays of `int8_t` in host memory.

Every job is described by one 64-byte **submission descriptor** naming up to two
source buffers, one destination buffer, an element count, and an opcode. The device
DMA-reads the sources, computes, DMA-writes the destination, and posts a 16-byte
**completion entry**.

Arithmetic rules:

- Intermediate accumulation is `int32_t`.
- Elementwise results are right-shifted by `desc.shift` (0–31) and then narrowed to
  `int8_t`.
- Narrowing saturates to `[-128, 127]` if `FLAG_SATURATE` is set, otherwise it
  truncates (takes the low 8 bits). Saturation that actually clamps at least one
  element sets `SC_SATURATED` in the completion status — a warning, not an error;
  the destination is still fully written.
- Reduction opcodes (`DOT`, `SUM`, `ARGMAX`) do not narrow. They write a single
  little-endian 32-bit value to `dst_addr` and also return it in the completion
  entry's `result` field.

---

## 2. PCI configuration space

### 2.1 Header (type 0)

| Offset | Field | Value | Notes |
|---|---|---|---|
| 0x00 | Vendor ID | `0x1B36` | Red Hat / QEMU |
| 0x02 | Device ID | `0x1ACE` | Provisional. Upstreaming would require an allocation in `docs/specs/pci-ids.rst`. |
| 0x08 | Revision ID | `0x01` | |
| 0x09 | Class code | `0x12` `0x00` `0x00` | Base class 0x12 = *Processing Accelerators*, subclass 0x00, prog-IF 0x00 |
| 0x2C | Subsystem Vendor ID | `0x1B36` | |
| 0x2E | Subsystem ID | `0x0001` | Bumped for board variants |
| 0x3D | Interrupt Pin | `0x01` (INTA) | Legacy fallback only |

`lspci` should render the device as `Processing accelerators: Red Hat, Inc. Device 1ace`.

### 2.2 Capabilities

| Cap | ID | Contents |
|---|---|---|
| Power Management | 0x01 | D0, D3hot. `No_Soft_Reset = 1` by default (see §10). PME not supported. |
| MSI-X | 0x11 | 8 vectors. Table BIR = 2, offset 0x000. PBA BIR = 2, offset 0x800. Per-vector masking. |
| PCI Express | 0x10 | Endpoint, device/port type 0. Device Capabilities advertises **Function Level Reset**. `MaxPayloadSize` and `MaxReadRequestSize` are honoured by the model only as a reported value. |
| AER (extended) | 0x0001 | Present so the driver can exercise `pci_enable_pcie_error_reporting()` and an `err_handler` callback set. |
| Device Serial Number (extended) | 0x0003 | 64-bit DSN, settable by QEMU property; exposed in sysfs by the driver. |

MSI is deliberately **not** implemented, so the driver's fallback chain is
MSI-X → INTx. This keeps the legacy shared-interrupt path (with its "is this
interrupt mine?" check) exercised rather than dead code.

### 2.3 Base Address Registers

| BAR | Type | Size | Purpose |
|---|---|---|---|
| BAR0/1 | 64-bit MMIO, non-prefetchable | 64 KiB | Register file (§3) |
| BAR2/3 | 64-bit MMIO, non-prefetchable | 4 KiB | MSI-X table + PBA |
| BAR4/5 | 64-bit MMIO, **prefetchable** | 1 MiB | Device-local scratchpad SRAM (§9) |

Rationale for three BARs rather than one: it forces the driver to handle 64-bit BAR
pairs, a dedicated MSI-X BIR, and a prefetchable region that may legitimately be
mapped write-combining — three things a single-BAR toy device never teaches.

---

## 3. BAR0 register file layout

```
0x0000 ┌──────────────────────────────┐
       │ Identity / capability   (RO) │  §4.1
0x0100 ├──────────────────────────────┤
       │ Global control & status      │  §4.2
0x0200 ├──────────────────────────────┤
       │ Interrupt control            │  §4.3
0x0300 ├──────────────────────────────┤
       │ Error status & injection     │  §4.4
0x0400 ├──────────────────────────────┤
       │ Statistics counters     (RO) │  §4.5
0x0500 ├──────────────────────────────┤
       │ Reserved                     │
0x1000 ├──────────────────────────────┤
       │ Per-queue configuration      │  §4.6   4 queues × 0x40
0x1100 ├──────────────────────────────┤
       │ Reserved                     │
0x2000 ├──────────────────────────────┤
       │ Doorbell page           (WO) │  §5     own 4 KiB page
0x3000 ├──────────────────────────────┤
       │ Reserved                     │
0xFFFF └──────────────────────────────┘
```

The doorbell region occupies its own 4 KiB page so a future revision can `mmap()` it
into an unprivileged process for userspace submission without also exposing the
control registers. Register-file design should anticipate the page granularity of the
smallest MMU the device will ever sit behind.

### 3.1 Access rules (global)

| Rule | Statement |
|---|---|
| A1 | Accesses MUST be naturally aligned. 32-bit registers accept 4-byte accesses; 64-bit registers accept 4- or 8-byte accesses. |
| A2 | A misaligned or wrong-size access is dropped (writes) and returns `0xFFFFFFFF` (reads). No error is latched — this mirrors real hardware and keeps `hexdump` of the BAR harmless. |
| A3 | Reads have no side effects **except** the 64-bit counter latch (§4.5) and are safe to repeat. |
| A4 | Writes to RO registers and to reserved offsets are silently discarded. |
| A5 | Registers marked *cfg-locked* are writable only while the owning queue is disabled (`Q_CTRL.ENABLE = 0`). Writes while enabled are discarded and set `ERR_QUEUE_STATE`. |
| A6 | While `STATUS.FATAL = 1`, all writes except `CTRL.RST`, `ERR_STATUS` (RW1C) and `INT_ACK` are discarded. |
| A7 | While the device is in D3hot, MMIO to any BAR is undefined and MUST NOT be performed by the driver. |

Access-type notation: **RO** read-only · **RW** read/write · **WO** write-only, reads
return 0 · **RW1C** write 1 to clear · **RW1S** write 1 to set, self-clearing ·
**RSVD** reserved.

---

## 4. Register map

### 4.1 Identity block — 0x0000

| Offset | Name | Width | Access | Reset | Description |
|---|---|---|---|---|---|
| 0x0000 | `MAGIC` | 32 | RO | `0x41494143` | ASCII `"AIAC"`. First register a driver reads; a mismatch means the BAR mapping is wrong. |
| 0x0004 | `VERSION` | 32 | RO | `0x01000000` | `[31:24]` major, `[23:16]` minor, `[15:0]` patch |
| 0x0008 | `CAP` | 64 | RO | see below | Capability vector |
| 0x0010 | `BUILD_ID` | 64 | RO | varies | QEMU model build hash, informational |
| 0x0018–0x00FF | RSVD | | | 0 | |

**`CAP` bit assignments**

| Bits | Name | Default | Meaning |
|---|---|---|---|
| 15:0 | `MQES` | 1023 | Max queue entries, 0-based (1024 entries) |
| 19:16 | `NUMQ` | 3 | Number of queues, 0-based (4 queues) |
| 23:20 | `DSTRD` | 2 | Doorbell stride = `4 << DSTRD` = 16 bytes |
| 27:24 | `SQES` | 6 | log2 of submission entry size = 64 bytes |
| 31:28 | `CQES` | 4 | log2 of completion entry size = 16 bytes |
| 39:32 | `OPSET` | 0x0F | Supported opcode groups: b0 elementwise, b1 reductions, b2 move/fill, b3 control |
| 47:40 | `TO` | 5 | Enable/reset timeout in units of 100 ms (500 ms) |
| 51:48 | `MPSMIN` | 0 | Min host page size = 2^(12+MPSMIN) = 4 KiB |
| 55:52 | `MPSMAX` | 4 | Max host page size = 64 KiB |
| 56 | `DMA64` | 1 | Device can address the full 64-bit space |
| 57 | `INTX` | 1 | Legacy INTx fallback supported |
| 58 | `COAL` | 1 | Interrupt coalescing supported |
| 59 | `FLR` | 1 | Function Level Reset supported |
| 63:60 | RSVD | 0 | |

`CAP` is 64-bit but MUST be readable as two 32-bit accesses in either order — it is
constant, so no latch applies.

### 4.2 Global control block — 0x0100

| Offset | Name | Width | Access | Reset | Description |
|---|---|---|---|---|---|
| 0x0100 | `CTRL` | 32 | RW | 0 | Global control |
| 0x0104 | `STATUS` | 32 | RO | 0 | Global status |
| 0x0108 | `WATCHDOG` | 32 | RW | 0 | Descriptor timeout in milliseconds; 0 disables. *cfg-locked to `CTRL.EN`* |
| 0x010C | `MAX_XFER` | 32 | RO | `0x01000000` | Max elements per descriptor (16 Mi) |
| 0x0110–0x01FF | RSVD | | | 0 | |

**`CTRL`**

| Bits | Name | Access | Description |
|---|---|---|---|
| 0 | `EN` | RW | 1 = enable command processing. 0→1 requires all wanted queues configured. 1→0 begins a graceful quiesce (§8.3). |
| 1 | `RST` | RW1S | Write 1 to trigger a soft reset (§8.2). Self-clears. Reads as 1 while the reset is in progress. |
| 2 | `IRQ_EN` | RW | Global interrupt enable. 0 = device never generates MSI-X/INTx; `INT_STATUS` still accumulates. |
| 3 | `STRICT` | RW | 1 = reject descriptors with non-zero reserved fields (`SC_RSVD_SET`). 0 = ignore them. Default 0 for forward compatibility; the driver's own test suite should set it to 1. |
| 7:4 | `MPS` | RW | Host page size = 2^(12+MPS). Must lie within `[MPSMIN, MPSMAX]`. *cfg-locked to `EN`* |
| 8 | `ARB_RR` | RW | 1 = round-robin across queues (only supported mode in 1.0) |
| 31:9 | RSVD | | |

**`STATUS`**

| Bits | Name | Description |
|---|---|---|
| 0 | `RDY` | Device is enabled and accepting doorbells. Follows `CTRL.EN` within `CAP.TO`. |
| 1 | `BUSY` | At least one descriptor is in flight. The driver's runtime-PM idle check reads this. |
| 2 | `FATAL` | An unrecoverable error is latched. Only a reset clears it. |
| 3 | `RST_ACTIVE` | A reset is in progress |
| 4 | `QUIESCING` | `EN` was cleared and in-flight work is draining |
| 11:8 | `PSTATE` | Power state the device believes it is in: 0 = D0, 3 = D3hot |
| 19:12 | `INFLIGHT` | Number of descriptors currently in flight, saturating at 255 |
| 31:20 | RSVD | |

### 4.3 Interrupt block — 0x0200

| Offset | Name | Width | Access | Reset | Description |
|---|---|---|---|---|---|
| 0x0200 | `INT_STATUS` | 32 | RO | 0 | Raw (pre-mask) interrupt status, one bit per source |
| 0x0204 | `INT_MASK` | 32 | RW | `0xFFFFFFFF` | 1 = source masked. Reset value masks everything. |
| 0x0208 | `INT_ACK` | 32 | RW1C | 0 | Write 1s to clear the corresponding `INT_STATUS` bits |
| 0x020C | `INT_FORCE` | 32 | WO | – | Write 1s to set `INT_STATUS` bits artificially. Test hook. |
| 0x0210 | `VEC_MAP` | 32 | RW | `0x76543210` | 4 bits per source: MSI-X vector index for source *n* is `VEC_MAP[4n+3:4n]` |
| 0x0214 | `IRQ_COAL` | 32 | RW | 0 | `[15:0]` time threshold µs, `[23:16]` count threshold, `[24]` enable |
| 0x0218–0x02FF | RSVD | | | 0 | |

**Interrupt sources**

| Bit | Source | Raised when |
|---|---|---|
| 0 | `CQ0` | Completion queue 0 transitions from empty to non-empty, or the coalescing threshold is met |
| 1 | `CQ1` | as above, queue 1 |
| 2 | `CQ2` | as above, queue 2 |
| 3 | `CQ3` | as above, queue 3 |
| 4 | `ERR` | A bit was set in `ERR_STATUS` that is not masked in `ERR_MASK` |
| 5 | `ADMIN` | A control operation completed: soft reset done, queue enable/disable done, quiesce complete |
| 6 | `PM` | Device acknowledged a power-state transition |
| 7 | `DBG` | Set only by `INT_FORCE` / `SELF_TEST` |
| 31:8 | RSVD | |

**Delivery rules**

1. A source's bit in `INT_STATUS` is set by the device and cleared only by a write of 1
   to the matching `INT_ACK` bit, or by reset. It is *latched*, not level-following.
2. An interrupt message is generated on the 0→1 edge of
   `INT_STATUS[n] & ~INT_MASK[n] & CTRL.IRQ_EN`.
3. Unmasking a source whose `INT_STATUS` bit is already set generates a message
   immediately. (This prevents the classic lost-interrupt race when the driver
   re-enables interrupts after a poll loop.)
4. The MSI-X vector used is `VEC_MAP[n]`, modulo the number of vectors the host actually
   allocated. If the host allocated fewer vectors than 8, all sources whose mapped index
   is out of range collapse onto vector 0.
5. If MSI-X is disabled in config space, the device asserts INTA# while any unmasked
   source is set, and deasserts it when all are cleared — i.e. INTx is level-triggered
   and shared, MSI-X is edge-triggered and not.
6. `CQ*` sources are re-armable: after the driver acks the bit, the device sets it again
   only when a *new* completion is posted, or when the CQ is non-empty and the driver
   writes the CQ head doorbell to a value that still leaves entries outstanding.

**Default vector assignment** (`VEC_MAP` reset value `0x76543210`): source *n* → vector
*n*. Driver policy: request 8 vectors, fall back to 1. With 1 vector, write
`VEC_MAP = 0x00000000`.

### 4.4 Error block — 0x0300

| Offset | Name | Width | Access | Reset | Description |
|---|---|---|---|---|---|
| 0x0300 | `ERR_STATUS` | 32 | RW1C | 0 | Sticky error bits |
| 0x0304 | `ERR_MASK` | 32 | RW | 0 | 1 = do not raise `INT_STATUS.ERR` for this bit (the bit still latches) |
| 0x0308 | `ERR_INFO` | 32 | RO | 0 | First-failure capture: `[3:0]` qid, `[19:4]` descriptor index, `[23:20]` reserved, `[31:24]` low byte of the offending opcode |
| 0x030C | `ERR_CID` | 32 | RO | 0 | `cid` of the offending descriptor |
| 0x0310 | `ERR_ADDR` | 64 | RO | 0 | Offending DMA address, if applicable |
| 0x0318 | `ERR_INJECT` | 32 | WO | – | Fault injection (see below) |
| 0x031C–0x03FF | RSVD | | | 0 | |

`ERR_INFO`, `ERR_CID` and `ERR_ADDR` capture the **first** error since the last time
`ERR_STATUS` went from non-zero to zero. Subsequent errors set bits but do not overwrite
the capture registers. This is standard first-failure-data-capture behaviour and gives
the driver something meaningful to print.

**`ERR_STATUS` bits**

| Bit | Name | Fatal? | Meaning |
|---|---|---|---|
| 0 | `BAD_OPCODE` | no | Opcode not in `CAP.OPSET` |
| 1 | `BAD_LEN` | no | `len` is 0 or greater than `MAX_XFER` |
| 2 | `MISALIGNED` | no | A buffer address violates the alignment rules of §6.3 |
| 3 | `DMA_RD` | no | Guest-memory read failed (unmapped address) |
| 4 | `DMA_WR` | no | Guest-memory write failed |
| 5 | `RSVD_SET` | no | Reserved descriptor field non-zero while `CTRL.STRICT = 1` |
| 6 | `WATCHDOG` | no | Descriptor exceeded `WATCHDOG` ms |
| 7 | `BAD_ADDR` | no | Address above the device's addressing capability |
| 8 | `QUEUE_STATE` | no | Doorbell or cfg-locked write to a queue in the wrong state |
| 9 | `BAD_TAIL` | **yes** | SQ tail doorbell value ≥ `SQ_SIZE` |
| 10 | `BAD_HEAD` | **yes** | CQ head doorbell value ≥ `CQ_SIZE`, or advanced past the device's CQ tail |
| 11 | `CQ_OVERFLOW` | **yes** | Device needed to post a completion but the CQ was full |
| 12 | `QUEUE_CFG` | **yes** | Queue enabled with an invalid base/size (unaligned, size not a power of two, size > `CAP.MQES`+1) |
| 13 | `INTERNAL` | **yes** | Model bug or injected fatal fault |
| 31:14 | RSVD | | |

Non-fatal errors are reported *per descriptor* in the completion entry's status field
and also latch a bit here. Fatal errors halt the device: `STATUS.FATAL` is set, `RDY`
is cleared, no further descriptors are fetched, and recovery requires a soft reset or
FLR. Fatal errors do **not** post completions for outstanding descriptors — the driver
must time out and reclaim them itself, which is exactly the recovery path worth
writing and testing.

**`ERR_INJECT`**

| Bits | Meaning |
|---|---|
| 7:0 | Error bit index to inject on the next descriptor |
| 15:8 | Number of descriptors to skip before injecting |
| 16 | Inject once (0) or repeatedly (1) |
| 31:24 | Key `0xF1` — writes without this key are ignored |

This exists so CI can drive every error path deterministically without needing to
construct genuinely broken descriptors.

### 4.5 Statistics block — 0x0400

All counters are 64-bit, RO, and reset to zero on any reset and on a keyed write to
`STAT_CTRL`.

| Offset | Name | Description |
|---|---|---|
| 0x0400 | `STAT_SUBMITTED` | Descriptors fetched from submission queues |
| 0x0408 | `STAT_COMPLETED` | Completions posted with `SC_SUCCESS` |
| 0x0410 | `STAT_ERRORED` | Completions posted with a non-success status |
| 0x0418 | `STAT_BYTES_RD` | Bytes DMA-read from host memory |
| 0x0420 | `STAT_BYTES_WR` | Bytes DMA-written to host memory |
| 0x0428 | `STAT_IRQS` | Interrupt messages generated |
| 0x0430 | `STAT_DOORBELLS` | Doorbell writes accepted |
| 0x0438 | `STAT_BUSY_NS` | Nanoseconds with at least one descriptor in flight |
| 0x0440 | `STAT_D3_ENTRIES` | D3hot transitions |
| 0x0448–0x04F7 | RSVD | |
| 0x04F8 | `STAT_CTRL` (32) | WO. Write `0x5747_0000` to zero all counters. |

**64-bit read protocol.** For 8-byte accesses the value is returned atomically. For
4-byte accesses, reading the **low** word atomically latches the high word into a
per-counter shadow; the subsequent read of the high word returns the shadow. Reading
the high word without first reading the low word returns the last latched value, which
may be stale. Drivers MUST read low-then-high. This is real hardware behaviour and the
driver's sysfs code should encapsulate it in one helper.

### 4.6 Per-queue configuration — 0x1000

Queue *q* (0 ≤ *q* ≤ `CAP.NUMQ`) occupies `0x1000 + q * 0x40`.

| Offset | Name | Width | Access | Reset | Description |
|---|---|---|---|---|---|
| +0x00 | `SQ_BASE` | 64 | RW, cfg-locked | 0 | DMA address of the submission ring. 4 KiB aligned. |
| +0x08 | `CQ_BASE` | 64 | RW, cfg-locked | 0 | DMA address of the completion ring. 4 KiB aligned. |
| +0x10 | `SQ_SIZE` | 32 | RW, cfg-locked | 0 | `[15:0]` entries. Power of two, 16 … `CAP.MQES`+1. |
| +0x14 | `CQ_SIZE` | 32 | RW, cfg-locked | 0 | `[15:0]` entries. Power of two, 16 … `CAP.MQES`+1. |
| +0x18 | `Q_CTRL` | 32 | RW | 0 | see below |
| +0x1C | `Q_STATUS` | 32 | RO | 0 | see below |
| +0x20 | `SQ_HEAD` | 32 | RO | 0 | Device's SQ consumer index. Debug visibility only; the authoritative copy reaches the driver in each completion entry. |
| +0x24 | `CQ_TAIL` | 32 | RO | 0 | Device's CQ producer index. Debug visibility only; the driver must use the phase bit. |
| +0x28 | `Q_IV` | 32 | RW | *q* | `[3:0]` MSI-X vector for this queue's completion source. Overrides `VEC_MAP` for `CQ`*q*. |
| +0x2C–0x3F | RSVD | | | 0 | |

**`Q_CTRL`**

| Bits | Name | Access | Description |
|---|---|---|---|
| 0 | `ENABLE` | RW | 0→1 validates the configuration and brings the queue up. 1→0 quiesces it (in-flight descriptors complete first). |
| 1 | `RESET` | RW1S | Per-queue reset (§8.4). Self-clears. |
| 2 | `IRQ_EN` | RW | Per-queue completion interrupt enable |
| 7:4 | `WEIGHT` | RW | Round-robin weight, 1–15. 0 is treated as 1. |
| 31:8 | RSVD | | |

**`Q_STATUS`**

| Bits | Name | Description |
|---|---|---|
| 0 | `ENABLED` | Queue is up |
| 1 | `SQ_EMPTY` | Device-visible SQ head == tail |
| 2 | `CQ_FULL` | Posting one more completion would overrun the driver's head |
| 3 | `ERROR` | This queue hit an error since the last per-queue reset |
| 4 | `QUIESCING` | `ENABLE` cleared, draining |
| 31:16 | `INFLIGHT` | Descriptors in flight on this queue |

---

## 5. Doorbell page — 0x2000

Stride is `4 << CAP.DSTRD` = 16 bytes per queue.

| Offset | Name | Width | Access |
|---|---|---|---|
| `0x2000 + q*0x10 + 0x00` | `SQ`*q*`_TAIL_DB` | 32 | WO |
| `0x2000 + q*0x10 + 0x08` | `CQ`*q*`_HEAD_DB` | 32 | WO |

Reads of the doorbell page return `0x00000000` and have no side effect.

### 5.1 Submission doorbell semantics

Writing value *T* to `SQ`*q*`_TAIL_DB` declares that submission entries with indices
`[SQ_HEAD, T)` (modulo `SQ_SIZE`) are valid and owned by the device.

| Condition | Behaviour |
|---|---|
| `T == SQ_HEAD` | No-op. Not an error. |
| `T ≥ SQ_SIZE` | `ERR_BAD_TAIL`, fatal. |
| Queue not enabled, or `STATUS.RDY == 0` | `ERR_QUEUE_STATE`, write discarded, non-fatal. |
| `STATUS.FATAL == 1` | Write discarded silently. |
| Device in D3hot | Undefined. Driver must not do this. |

Doorbell writes are cumulative and idempotent in the sense that only the most recent
value matters; the driver may batch *N* descriptors and ring once. The device is
permitted (but not required) to fetch descriptors lazily, so the driver MUST NOT reuse
a submission slot until the completion entry that reports `sq_head` past that slot has
been consumed.

**Ordering requirement on the driver:** all stores to the descriptor MUST be globally
visible before the doorbell store. On arm64 this means `writel()` (which contains the
required `__iowmb()`), not `writel_relaxed()`. If `writel_relaxed()` is used for
performance, an explicit `dma_wmb()` is required first. Getting this wrong produces a
bug that is invisible on x86 and intermittent on aarch64 — which is precisely why the
project targets aarch64.

### 5.2 Completion doorbell semantics

Writing value *H* to `CQ`*q*`_HEAD_DB` declares that the driver has consumed completion
entries up to but not including index *H*, freeing those slots.

| Condition | Behaviour |
|---|---|
| `H ≥ CQ_SIZE` | `ERR_BAD_HEAD`, fatal. |
| *H* advanced past the device's `CQ_TAIL` | `ERR_BAD_HEAD`, fatal. |
| `H == CQ_TAIL` after the write | CQ is now empty; the `CQ`*q* interrupt source re-arms for the next posting. |
| `H != CQ_TAIL` after the write | Entries remain outstanding; the device re-asserts `INT_STATUS.CQ`*q* so the driver cannot lose the remainder. |

The device does not need the head doorbell to make forward progress until the CQ is
full — so a driver bug that forgets to ring it manifests as `ERR_CQ_OVERFLOW` after
`CQ_SIZE` completions, not as an immediate hang. Worth writing a test for.

---

## 6. Submission descriptor

64 bytes, little-endian, naturally aligned within the ring (the ring base is 4 KiB
aligned and the entry size is 64, so every entry is cache-line aligned).

| Offset | Size | Field | Description |
|---|---|---|---|
| 0x00 | 2 | `opcode` | See §6.1 |
| 0x02 | 1 | `flags` | See §6.2 |
| 0x03 | 1 | `shift` | Right shift applied before narrowing, 0–31. Values > 31 → `SC_BAD_LEN`. |
| 0x04 | 4 | `cid` | Command ID, opaque to the device, echoed in the completion |
| 0x08 | 8 | `src0_addr` | DMA address of source 0 |
| 0x10 | 8 | `src1_addr` | DMA address of source 1, or 0 if unused |
| 0x18 | 8 | `dst_addr` | DMA address of destination |
| 0x20 | 4 | `len` | Element count, 1 … `MAX_XFER` |
| 0x24 | 4 | `imm` | Immediate operand; low 8 bits used as `int8_t` for scalar ops |
| 0x28 | 4 | `rsvd0` | Reserved, write zero |
| 0x2C | 4 | `rsvd1` | Reserved, write zero |
| 0x30 | 8 | `rsvd2` | Reserved — earmarked for an SGL pointer in a future revision |
| 0x38 | 8 | `rsvd3` | Reserved, write zero |

Total 64 bytes. `static_assert(sizeof(struct aiacc_sqe) == 64)` in the shared header.

### 6.1 Opcodes

| Value | Name | Uses | Result |
|---|---|---|---|
| 0x0000 | `NOP` | – | Completes immediately with `SC_SUCCESS`. No DMA. The first thing to get working. |
| 0x0001 | `VEC_ADD` | src0, src1, dst | `dst[i] = narrow((src0[i] + src1[i]) >> shift)` |
| 0x0002 | `VEC_SUB` | src0, src1, dst | `dst[i] = narrow((src0[i] - src1[i]) >> shift)` |
| 0x0003 | `VEC_MUL` | src0, src1, dst | `dst[i] = narrow((src0[i] * src1[i]) >> shift)` |
| 0x0004 | `VEC_ADDS` | src0, dst, imm | `dst[i] = narrow((src0[i] + (int8_t)imm) >> shift)` |
| 0x0005 | `VEC_MULS` | src0, dst, imm | `dst[i] = narrow((src0[i] * (int8_t)imm) >> shift)` |
| 0x0006 | `RELU` | src0, dst | `dst[i] = max(src0[i], 0)` |
| 0x0010 | `DOT` | src0, src1, dst(4B) | `Σ src0[i]*src1[i]` as `int32_t` |
| 0x0011 | `SUM` | src0, dst(4B) | `Σ src0[i]` as `int32_t` |
| 0x0012 | `ARGMAX` | src0, dst(4B) | Index of the first maximum element, as `uint32_t` |
| 0x0020 | `MEMCPY` | src0, dst | Pure data movement. Use for DMA throughput measurement. |
| 0x0021 | `FILL` | dst, imm | `dst[i] = (int8_t)imm`. Writes only — no source read. |
| 0x0030 | `FENCE` | – | Completes only after every previously-submitted descriptor **on the same queue** has completed. Does not order across queues. |
| 0x0031 | `SELF_TEST` | – | Runs an internal check, sets `INT_STATUS.DBG`, completes with `SC_SUCCESS` |

Any other value → `SC_BAD_OPCODE` + `ERR_BAD_OPCODE`. `0xFFFF` is guaranteed to remain
invalid, for negative tests.

Reductions ignore `flags.SATURATE` and `shift`; those fields must still be within range.

### 6.2 Flags

| Bit | Name | Meaning |
|---|---|---|
| 0 | `FENCE_BEFORE` | Do not start this descriptor until all earlier descriptors on this queue have completed. Cheaper than a `FENCE` opcode when you need ordering around one job. |
| 1 | `IRQ` | Post the completion **and** raise the queue's interrupt immediately, bypassing coalescing. Clear this on all but the last descriptor of a batch. |
| 2 | `SATURATE` | Saturating narrow instead of truncating |
| 3 | `NO_WRITE` | Compute but discard the result. Used to isolate read bandwidth from write bandwidth in benchmarks. |
| 7:4 | RSVD | Write zero |

### 6.3 Buffer rules

| Rule | Statement |
|---|---|
| B1 | `src0_addr`, `src1_addr`, `dst_addr` MUST be 4-byte aligned. Violation → `SC_MISALIGNED`. |
| B2 | Reduction destinations MUST have 4 bytes available; elementwise destinations MUST have `len` bytes. The device cannot check this — overrunning is a driver bug that will corrupt guest memory, exactly as on real hardware. |
| B3 | Source and destination ranges MUST NOT partially overlap. Exact aliasing (`dst_addr == src0_addr` with equal length) is permitted and is processed in place. Partial overlap is undefined. |
| B4 | A single descriptor's buffers MUST be contiguous in DMA address space. With an IOMMU active this is a constraint on the IOVA, not on physical memory. |
| B5 | Addresses are DMA addresses as returned by `dma_map_*`/`dma_alloc_coherent`, not physical and not virtual. |

---

## 7. Completion entry

16 bytes, little-endian.

| Offset | Size | Field | Description |
|---|---|---|---|
| 0x00 | 4 | `cid` | Echoed from the descriptor |
| 0x04 | 4 | `result` | `int32_t`/`uint32_t` result for reductions; element count processed otherwise |
| 0x08 | 2 | `sq_head` | Device's submission-queue consumer index after this descriptor. Frees SQ slots. |
| 0x0A | 1 | `qid` | Queue that produced this entry |
| 0x0B | 1 | `rsvd` | Zero |
| 0x0C | 2 | `status` | Status code, §7.1 |
| 0x0E | 2 | `flags` | `[0]` **P**, phase bit. `[15:1]` reserved, zero. |

`static_assert(sizeof(struct aiacc_cqe) == 16)`.

### 7.1 Status codes

| Value | Name | Meaning |
|---|---|---|
| 0x0000 | `SC_SUCCESS` | |
| 0x0001 | `SC_BAD_OPCODE` | |
| 0x0002 | `SC_BAD_LEN` | `len` out of range, or `shift` > 31 |
| 0x0003 | `SC_MISALIGNED` | |
| 0x0004 | `SC_DMA_READ` | Source read failed; destination untouched |
| 0x0005 | `SC_DMA_WRITE` | Destination write failed; destination partially written |
| 0x0006 | `SC_SATURATED` | Success, but at least one element clamped |
| 0x0007 | `SC_ABORTED` | Queue was reset or quiesced while this descriptor was in flight |
| 0x0008 | `SC_TIMEOUT` | Watchdog fired |
| 0x0009 | `SC_RSVD_SET` | Reserved field non-zero with `CTRL.STRICT = 1` |
| 0x000A | `SC_BAD_ADDR` | Address beyond device addressing capability |

`SC_SATURATED` is the only non-zero status that still guarantees a correct, complete
destination buffer. Everything else means the destination is untrustworthy.

### 7.2 Phase protocol and ordering

The completion queue has no head/tail visible to the driver. Instead each entry carries
a phase bit that the device toggles each time it wraps the ring.

- After any reset, the device's internal phase is **1** and `CQ_TAIL` is 0. The driver's
  expected phase starts at **1**.
- An entry at index *i* belongs to the current pass iff `flags.P == expected_phase`.
- When the device's producer index wraps from `CQ_SIZE-1` to 0, it flips its phase.
- The driver flips its expected phase on the same wrap.

**Write-ordering guarantee.** The device guarantees that bytes 0x00–0x0D of a completion
entry are visible to the host before byte 0x0E (which carries the phase bit) becomes
visible. In the QEMU model this means the entry is written as two DMA operations
separated by a barrier, or written last-byte-last — not as one 16-byte blob.

**Corresponding driver obligation.** After reading the phase bit and finding it matches,
the driver MUST issue `dma_rmb()` before reading the rest of the entry. On x86 this is a
no-op and the bug hides; on aarch64 it is a real `dmb oshld` and omitting it will
eventually produce a completion with a stale `cid`. Reproducing that failure
deliberately, then fixing it, is one of the more valuable exercises in this project.

### 7.3 Completion ordering

Completions on a single queue are posted in submission order. Version 1.0 processes
descriptors on a queue serially, so out-of-order completion cannot occur — but the
driver MUST NOT rely on it, because it must match `cid` anyway to be robust. Ordering
between different queues is not defined.

---

## 8. Reset behaviour

Four reset scopes, from widest to narrowest.

### 8.1 Fundamental reset / FLR

Triggered by machine reset, PCIe conventional reset, or a write to the FLR bit in the
PCIe Device Control register.

Effects: every register in every BAR returns to its reset value; all queues are
destroyed; in-flight DMA is abandoned with no completions posted; MSI-X table and PBA
are cleared and MSI-X is disabled in config space; statistics counters are zeroed;
`ERR_*` capture registers are cleared; scratchpad SRAM contents are **undefined**.
Completion of FLR is signalled by the device becoming responsive to config reads within
100 ms, per spec.

### 8.2 Soft reset — `CTRL.RST`

Driver writes `CTRL.RST = 1`.

1. Device sets `STATUS.RST_ACTIVE`, clears `STATUS.RDY`.
2. In-flight descriptors are abandoned. No completions are posted.
3. All queues are disabled, their `SQ_HEAD`/`CQ_TAIL` set to 0, phase reset to 1.
4. `CTRL` is cleared except `RST`; `INT_STATUS` cleared; `INT_MASK` returns to all-ones;
   `ERR_STATUS` and capture registers cleared; `STATUS.FATAL` cleared.
5. Queue base addresses and sizes are **preserved** (they are cfg-locked, not reset), so
   a driver recovering from a fatal error may re-enable without reallocating rings. This
   is a deliberate deviation from "reset everything" and must be documented as such.
6. Statistics counters are preserved.
7. `RST_ACTIVE` clears and `RST` self-clears within `CAP.TO` × 100 ms.
   `INT_STATUS.ADMIN` is raised.

The driver must poll for `RST` reading back 0, with a timeout derived from `CAP.TO`.

### 8.3 Graceful quiesce — `CTRL.EN` 1→0

1. Device sets `STATUS.QUIESCING`, stops fetching new descriptors.
2. In-flight descriptors run to completion and post normal completion entries.
3. When `STATUS.INFLIGHT` reaches 0: `RDY` clears, `QUIESCING` clears,
   `INT_STATUS.ADMIN` is raised.
4. Doorbell writes during quiesce set `ERR_QUEUE_STATE` and are discarded.

This is the path runtime PM uses before D3hot entry.

### 8.4 Per-queue reset — `Q_CTRL.RESET`

Affects only queue *q*. In-flight descriptors on that queue are abandoned and posted as
`SC_ABORTED` **if** the CQ has room; if it does not, they are dropped silently and
`Q_STATUS.ERROR` is set. Indices go to 0, phase to 1, `Q_STATUS.ERROR` cleared last.
Base addresses and sizes are preserved. Other queues continue running throughout.

---

## 9. Scratchpad BAR (BAR4)

1 MiB of device-local memory, prefetchable, no side effects on read or write. Contents
survive `CTRL.RST` but not FLR.

Purpose in this project: it gives the driver a second, distinct `mmap()` path
(`io_remap_pfn_range()` with `pgprot_writecombine()` / `pgprot_noncached()`) alongside
the coherent-DMA-buffer `mmap()` path (`dma_mmap_coherent()`), so the userspace boundary
work covers both. Version 1.0 opcodes cannot address it — descriptor addresses are host
DMA addresses only.

---

## 10. Power management

### 10.1 States

Only D0 and D3hot. No PME, no D1/D2, no wake events. `STATUS.PSTATE` reflects the
device's own view.

### 10.2 D0 → D3hot

Preconditions the driver MUST satisfy before writing the PMCSR power state:

1. `CTRL.EN = 0` and the quiesce has finished (`STATUS.RDY == 0`, `INFLIGHT == 0`).
2. Interrupts masked (`INT_MASK` all ones) or `CTRL.IRQ_EN = 0`.

If the device is asked to enter D3hot while `STATUS.BUSY = 1`, it sets `ERR_INTERNAL`
(fatal) on the next D0 return. This is harsher than real hardware but makes the driver
bug loud instead of silent.

While in D3hot the device does not respond to MMIO and does not perform DMA. Bus
mastering is disabled by the PCI core.

### 10.3 D3hot → D0

Governed by a QEMU device property, `pm-lossy`:

| `pm-lossy` | Behaviour | PM cap `No_Soft_Reset` | Driver must |
|---|---|---|---|
| `off` (default) | Full register state preserved | 1 | Re-enable bus mastering, set `CTRL.EN`, unmask interrupts |
| `on` | Register state lost, equivalent to a soft reset | 0 | Reprogram queue bases/sizes, re-enable queues, reprogram `INT_MASK`, `VEC_MAP`, `WATCHDOG` |

Both paths must be implemented and tested in the driver's `runtime_resume()`. The
property lets CI exercise both without two device models.

`STAT_D3_ENTRIES` counts transitions, giving the runtime-PM test something to assert on:
after `autosuspend_delay_ms` of idleness the counter must increment, and after a job is
submitted it must not increment further until idle again.

### 10.4 Runtime PM contract for the driver

- `pm_runtime_get_sync()` before touching MMIO in any path reachable from userspace.
- `pm_runtime_put_autosuspend()` after the last completion of a batch is consumed.
- The interrupt handler must not call `pm_runtime_get_sync()` (it sleeps); the device
  cannot generate interrupts in D3hot anyway.
- `pm_runtime_forbid()` while a userspace `mmap()` of the doorbell page is outstanding —
  a future revision with userspace submission could otherwise ring a doorbell on a
  suspended device.

---

## 11. Programming model

### 11.1 Initialisation

```
1.  read MAGIC          → must equal 0x41494143
2.  read VERSION        → major must match; record minor
3.  read CAP            → derive NUMQ, MQES, DSTRD, TO, MPS range
4.  if STATUS.RDY:  CTRL.EN = 0 ; wait !RDY within TO
5.  CTRL.RST = 1 ;  wait RST == 0 within TO
6.  set DMA mask: dma_set_mask_and_coherent(64) if CAP.DMA64 else 32
7.  for each queue used:
      dma_alloc_coherent SQ  (SQ_SIZE * 64  bytes, 4 KiB aligned)
      dma_alloc_coherent CQ  (CQ_SIZE * 16  bytes, 4 KiB aligned)
      memset CQ to 0        (phase 0 ≠ expected phase 1 ⇒ ring reads as empty)
      write SQ_BASE, CQ_BASE, SQ_SIZE, CQ_SIZE
      write Q_IV
8.  pci_alloc_irq_vectors(8, 8, PCI_IRQ_MSIX)  → fallback (1, 1, MSIX|INTX)
9.  request_threaded_irq per vector
10. write VEC_MAP to match the vectors actually obtained
11. INT_MASK = ~(CQ0..CQn | ERR | ADMIN)
12. WATCHDOG = 1000
13. for each queue: Q_CTRL = ENABLE | IRQ_EN ; poll Q_STATUS.ENABLED
14. CTRL = EN | IRQ_EN | (MPS << 4) ; poll STATUS.RDY within TO
```

Step 7's `memset` matters: an all-zero completion ring has `P = 0`, and the driver's
expected phase starts at 1, so every slot correctly reads as "not yet written".

### 11.2 Submission

```
sqe = &sq[sq_tail];
fill sqe;  rsvd fields zeroed
sqe->flags |= IRQ  if this is the last of the batch
sq_tail = (sq_tail + 1) & (sq_size - 1);
writel(sq_tail, bar0 + SQ_DB(q));      /* implies __iowmb() on arm64 */
```

The driver owns SQ slots between `sq_tail` and the last `sq_head` it learned from a
completion. It MUST NOT overwrite a slot before then, and MUST NOT let `sq_tail` catch
up to `sq_head` (a full ring is indistinguishable from an empty one) — keep one slot
free, or track an explicit count.

### 11.3 Completion

```
hard IRQ handler (MSI-X):
    s = readl(INT_STATUS) & ~readl(INT_MASK);
    if (!s) return IRQ_NONE;              /* required for the INTx path */
    writel(s, INT_ACK);
    return IRQ_WAKE_THREAD;

threaded handler:
    for (;;) {
        cqe = &cq[cq_head];
        if (READ_ONCE(cqe->flags) & P) != expected_phase) break;
        dma_rmb();                        /* pairs with the device's write ordering */
        job = lookup(cqe->cid);
        dma_unmap_single(job->src, job->dst, ...);   /* streaming unmap here */
        complete(job, cqe->status, cqe->result);
        sq_head = cqe->sq_head;
        if (++cq_head == cq_size) { cq_head = 0; expected_phase ^= 1; }
    }
    writel(cq_head, bar0 + CQ_DB(q));
```

The split is deliberate: the hard handler does the minimum needed to stop the device
re-asserting, and everything that can sleep — DMA unmapping under an IOMMU, waking
waiters, `dma_sync_*` on streaming buffers — happens in the threaded half.

### 11.4 DMA usage split

| Buffer | API | Lifetime | Why |
|---|---|---|---|
| Submission ring | `dma_alloc_coherent` | Driver lifetime | Written by the CPU, read by the device, no explicit cache maintenance wanted |
| Completion ring | `dma_alloc_coherent` | Driver lifetime | Written by the device, polled by the CPU |
| The `mmap`-able bounce buffer | `dma_alloc_coherent` + `dma_mmap_coherent` | Open file lifetime | Shared with userspace; coherent avoids exposing cache-maintenance duties across the syscall boundary |
| Per-job payload from a userspace pointer | `dma_map_single` / `dma_map_sg` with `DMA_TO_DEVICE`, `DMA_FROM_DEVICE` or `DMA_BIDIRECTIONAL` | One descriptor | The interesting case: correct direction, correct unmap on every error path, no CPU access to the buffer while the device owns it |

The streaming path is where ownership bugs live. The rule the driver must enforce and
the test suite must check: between `dma_map_*` and `dma_unmap_*`, the CPU may touch the
buffer only via `dma_sync_single_for_cpu()` / `..._for_device()`.

---

## 12. Reserved for future revisions

| Item | Where it lands |
|---|---|
| Scatter-gather lists | `sqe.rsvd2` becomes an SGL pointer; `CAP` gains `MAXSGE` in bits 63:60 |
| Interrupt-less polled mode | `CTRL` bit 9 |
| Queue priority classes beyond round-robin | `CTRL.ARB_RR` becomes a 2-bit `ARB` field |
| A device-local scratchpad as a descriptor operand | `sqe.flags` bit 4 = "addresses are BAR4 offsets" |
| More than 4 queues | `CAP.NUMQ` widens; queue config stride stays 0x40 |

---

## 13. Bring-up checklist

Ordered so that each step is verifiable before the next depends on it.

| # | Milestone | Verified by |
|---|---|---|
| 1 | Device enumerates | `lspci -d 1b36:1ace -vvv` shows class `Processing accelerators`, three BAR regions of the right sizes, MSI-X with 8 entries, PM and AER caps, FLR supported |
| 2 | Registers readable | `MAGIC` reads `0x41494143` via `/sys/bus/pci/devices/*/resource0` from userspace before any driver exists |
| 3 | Reset works | `CTRL.RST` self-clears; `STATUS` returns to reset value |
| 4 | Doorbells counted | `STAT_DOORBELLS` increments; no other state changes |
| 5 | `NOP` completes | One completion entry with the right `cid` and phase, no DMA |
| 6 | Interrupts | `INT_FORCE` raises the mapped MSI-X vector; `/proc/interrupts` counts it |
| 7 | `MEMCPY` | Data movement correct for lengths 1, 3, 4095, 4096, 4097, 16 Mi |
| 8 | Elementwise + reductions | Compared against a C reference implementation on random data |
| 9 | Error paths | Every `ERR_STATUS` bit reachable via `ERR_INJECT` and via genuinely malformed descriptors |
| 10 | Wrap | ≥ 3 full wraps of both rings with correct phase handling |
| 11 | Multi-queue | 4 queues submitting concurrently, per-queue reset of one leaves the others running |
| 12 | PM | Runtime suspend after idle; `STAT_D3_ENTRIES` increments; both `pm-lossy` settings resume correctly |
| 13 | Leak-free | 100 × `insmod`/`rmmod` under `CONFIG_DEBUG_KMEMLEAK` and `CONFIG_DMA_API_DEBUG`, clean |

---

## 14. QEMU device properties

| Property | Type | Default | Effect |
|---|---|---|---|
| `num-queues` | uint | 4 | Sets `CAP.NUMQ` |
| `msix-vectors` | uint | 8 | MSI-X table size |
| `max-queue-entries` | uint | 1024 | Sets `CAP.MQES` |
| `pm-lossy` | bool | false | §10.3 |
| `dma-latency-us` | uint | 0 | Artificial per-descriptor delay, to make asynchrony observable and to test the watchdog |
| `serial` | uint64 | 0 | Device Serial Number capability contents |
| `strict-default` | bool | false | Reset value of `CTRL.STRICT` |
| `no-flr` | bool | false | Hides the FLR capability, to test the driver's fallback to soft reset |

---

## Appendix A — Shared header sketch

```c
/* aiacc_regs.h — included by the QEMU model, the kernel driver and libaiacc */

#define AIACC_VENDOR_ID     0x1b36
#define AIACC_DEVICE_ID     0x1ace
#define AIACC_MAGIC         0x41494143u
#define AIACC_VER_MAJOR     1

/* BAR0 offsets */
#define AIACC_REG_MAGIC     0x0000
#define AIACC_REG_VERSION   0x0004
#define AIACC_REG_CAP       0x0008
#define AIACC_REG_CTRL      0x0100
#define AIACC_REG_STATUS    0x0104
#define AIACC_REG_WATCHDOG  0x0108
#define AIACC_REG_MAX_XFER  0x010c
#define AIACC_REG_INT_STATUS 0x0200
#define AIACC_REG_INT_MASK  0x0204
#define AIACC_REG_INT_ACK   0x0208
#define AIACC_REG_INT_FORCE 0x020c
#define AIACC_REG_VEC_MAP   0x0210
#define AIACC_REG_IRQ_COAL  0x0214
#define AIACC_REG_ERR_STATUS 0x0300
#define AIACC_REG_ERR_MASK  0x0304
#define AIACC_REG_ERR_INFO  0x0308
#define AIACC_REG_ERR_CID   0x030c
#define AIACC_REG_ERR_ADDR  0x0310
#define AIACC_REG_ERR_INJECT 0x0318
#define AIACC_REG_STAT_BASE 0x0400
#define AIACC_REG_STAT_CTRL 0x04f8

#define AIACC_Q_BASE(q)     (0x1000u + (q) * 0x40u)
#define AIACC_Q_SQ_BASE(q)  (AIACC_Q_BASE(q) + 0x00)
#define AIACC_Q_CQ_BASE(q)  (AIACC_Q_BASE(q) + 0x08)
#define AIACC_Q_SQ_SIZE(q)  (AIACC_Q_BASE(q) + 0x10)
#define AIACC_Q_CQ_SIZE(q)  (AIACC_Q_BASE(q) + 0x14)
#define AIACC_Q_CTRL(q)     (AIACC_Q_BASE(q) + 0x18)
#define AIACC_Q_STATUS(q)   (AIACC_Q_BASE(q) + 0x1c)
#define AIACC_Q_SQ_HEAD(q)  (AIACC_Q_BASE(q) + 0x20)
#define AIACC_Q_CQ_TAIL(q)  (AIACC_Q_BASE(q) + 0x24)
#define AIACC_Q_IV(q)       (AIACC_Q_BASE(q) + 0x28)

#define AIACC_DB_STRIDE     16u
#define AIACC_SQ_DB(q)      (0x2000u + (q) * AIACC_DB_STRIDE + 0)
#define AIACC_CQ_DB(q)      (0x2000u + (q) * AIACC_DB_STRIDE + 8)

/* CTRL */
#define AIACC_CTRL_EN       (1u << 0)
#define AIACC_CTRL_RST      (1u << 1)
#define AIACC_CTRL_IRQ_EN   (1u << 2)
#define AIACC_CTRL_STRICT   (1u << 3)
#define AIACC_CTRL_MPS_SHIFT 4
#define AIACC_CTRL_ARB_RR   (1u << 8)

/* STATUS */
#define AIACC_STS_RDY       (1u << 0)
#define AIACC_STS_BUSY      (1u << 1)
#define AIACC_STS_FATAL     (1u << 2)
#define AIACC_STS_RST_ACTIVE (1u << 3)
#define AIACC_STS_QUIESCING (1u << 4)

/* interrupt sources */
#define AIACC_INT_CQ(q)     (1u << (q))
#define AIACC_INT_ERR       (1u << 4)
#define AIACC_INT_ADMIN     (1u << 5)
#define AIACC_INT_PM        (1u << 6)
#define AIACC_INT_DBG       (1u << 7)

struct aiacc_sqe {
    __le16 opcode;
    __u8   flags;
    __u8   shift;
    __le32 cid;
    __le64 src0_addr;
    __le64 src1_addr;
    __le64 dst_addr;
    __le32 len;
    __le32 imm;
    __le32 rsvd0;
    __le32 rsvd1;
    __le64 rsvd2;
    __le64 rsvd3;
};
static_assert(sizeof(struct aiacc_sqe) == 64, "sqe must be 64 bytes");

struct aiacc_cqe {
    __le32 cid;
    __le32 result;
    __le16 sq_head;
    __u8   qid;
    __u8   rsvd;
    __le16 status;
    __le16 flags;      /* bit 0 = phase */
};
static_assert(sizeof(struct aiacc_cqe) == 16, "cqe must be 16 bytes");

#define AIACC_CQE_PHASE     (1u << 0)

#define AIACC_OP_NOP        0x0000
#define AIACC_OP_VEC_ADD    0x0001
#define AIACC_OP_VEC_SUB    0x0002
#define AIACC_OP_VEC_MUL    0x0003
#define AIACC_OP_VEC_ADDS   0x0004
#define AIACC_OP_VEC_MULS   0x0005
#define AIACC_OP_RELU       0x0006
#define AIACC_OP_DOT        0x0010
#define AIACC_OP_SUM        0x0011
#define AIACC_OP_ARGMAX     0x0012
#define AIACC_OP_MEMCPY     0x0020
#define AIACC_OP_FILL       0x0021
#define AIACC_OP_FENCE      0x0030
#define AIACC_OP_SELF_TEST  0x0031

#define AIACC_F_FENCE_BEFORE (1u << 0)
#define AIACC_F_IRQ          (1u << 1)
#define AIACC_F_SATURATE     (1u << 2)
#define AIACC_F_NO_WRITE     (1u << 3)
```

---

## Appendix B — Open design questions

Recorded here rather than silently decided, because the reasoning is worth being able to
defend later.

1. **Should fatal errors post `SC_ABORTED` completions for in-flight descriptors?**
   Chosen: no. Real hardware often cannot, and forcing the driver to implement timeout-
   based reclaim produces better code. Cost: the happy path is less tidy.
2. **Should `CTRL.RST` preserve queue base addresses?** Chosen: yes, so error recovery
   does not require reallocation. Deviates from "reset means reset"; documented in §8.2.
3. **One interrupt source per CQ, or one shared completion source?** Chosen: one per CQ,
   so the driver can genuinely route different queues to different CPUs and the
   `VEC_MAP` indirection has a point.
4. **Separate MSI-X BAR, or MSI-X inside BAR0?** Chosen: separate (BIR = 2). Costs a BAR;
   buys exposure to the BIR field and keeps the register map contiguous.
5. **Should `len` be bytes or elements?** Chosen: elements. For INT8 they coincide, but
   naming it `len` in elements means a future INT16 revision does not silently change
   meaning.
