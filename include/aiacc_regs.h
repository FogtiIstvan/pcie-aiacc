/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * aiacc_regs.h - AIACC hardware interface definitions, revision 1.0
 *
 * Shared, verbatim, by three consumers:
 *   - the QEMU device model      (hw/misc/aiacc.c)
 *   - the Linux kernel driver    (drivers/misc/aiacc/)
 *   - libaiacc and the test suite (userspace)
 *
 * There is exactly one copy of these numbers in the project. If the model and
 * the driver ever disagree about a register offset, it must be because someone
 * edited this file, not because two copies drifted.
 *
 * See docs/aiacc-spec-v1.0.md for the normative description.
 */

#ifndef AIACC_REGS_H
#define AIACC_REGS_H

/* ------------------------------------------------------------------ */
/* Type plumbing                                                       */
/*                                                                     */
/* In the kernel we want the __le* annotations so sparse can catch a   */
/* missing byte swap. Everywhere else they do not exist, so alias them */
/* onto plain fixed-width types. Consumers convert explicitly; this    */
/* header never does a byte swap itself.                               */
/* ------------------------------------------------------------------ */

#ifdef __KERNEL__
#  include <linux/types.h>
#  include <linux/build_bug.h>
typedef __u8   aiacc_u8;
typedef __le16 aiacc_le16;
typedef __le32 aiacc_le32;
typedef __le64 aiacc_le64;
#  define AIACC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#  include <stdint.h>
typedef uint8_t  aiacc_u8;
typedef uint16_t aiacc_le16;
typedef uint32_t aiacc_le32;
typedef uint64_t aiacc_le64;
#  if defined(__cplusplus)
#    define AIACC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#  elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#    define AIACC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#  else
#    define AIACC_STATIC_ASSERT(cond, msg) /* nothing */
#  endif
#endif

/* ------------------------------------------------------------------ */
/* §2.1 PCI identity                                                   */
/* ------------------------------------------------------------------ */

#define AIACC_VENDOR_ID             0x1b36u   /* Red Hat / QEMU */
#define AIACC_DEVICE_ID             0x1aceu   /* provisional */
#define AIACC_SUBSYS_VENDOR_ID      0x1b36u
#define AIACC_SUBSYS_ID             0x0001u
#define AIACC_REVISION_ID           0x01u

/* Base class 0x12 = Processing Accelerators, subclass 0, prog-IF 0. */
#define AIACC_CLASS_CODE            0x120000u

#define AIACC_MAGIC                 0x41494143u /* "AIAC", little-endian */

#define AIACC_VER_MAJOR             1u
#define AIACC_VER_MINOR             0u
#define AIACC_VER_PATCH             0u
#define AIACC_VERSION_VALUE \
	(((AIACC_VER_MAJOR) << 24) | ((AIACC_VER_MINOR) << 16) | (AIACC_VER_PATCH))

#define AIACC_VERSION_MAJOR(v)      (((v) >> 24) & 0xffu)
#define AIACC_VERSION_MINOR(v)      (((v) >> 16) & 0xffu)
#define AIACC_VERSION_PATCH(v)      ((v) & 0xffffu)

/* ------------------------------------------------------------------ */
/* §2.3 BARs                                                           */
/* ------------------------------------------------------------------ */

#define AIACC_BAR_REGS              0   /* 64-bit, non-prefetchable, 64 KiB */
#define AIACC_BAR_MSIX              2   /* 64-bit, non-prefetchable,  4 KiB */
#define AIACC_BAR_SCRATCH           4   /* 64-bit, prefetchable,      1 MiB */

#define AIACC_BAR0_SIZE             0x10000u    /* 64 KiB */
#define AIACC_BAR2_SIZE             0x1000u     /*  4 KiB */
#define AIACC_BAR4_SIZE             0x100000u   /*  1 MiB */

#define AIACC_MSIX_TABLE_OFFSET     0x000u
#define AIACC_MSIX_PBA_OFFSET       0x800u
#define AIACC_MSIX_VECTORS          8u

/* ------------------------------------------------------------------ */
/* §3 BAR0 region boundaries                                           */
/* ------------------------------------------------------------------ */

#define AIACC_REGION_ID_BASE        0x0000u
#define AIACC_REGION_CTRL_BASE      0x0100u
#define AIACC_REGION_INT_BASE       0x0200u
#define AIACC_REGION_ERR_BASE       0x0300u
#define AIACC_REGION_STAT_BASE      0x0400u
#define AIACC_REGION_QUEUE_BASE     0x1000u
#define AIACC_REGION_DOORBELL_BASE  0x2000u
#define AIACC_REGION_DOORBELL_END   0x3000u

/* ------------------------------------------------------------------ */
/* §4.1 Identity block                                                 */
/* ------------------------------------------------------------------ */

#define AIACC_REG_MAGIC             0x0000u /* 32 RO */
#define AIACC_REG_VERSION           0x0004u /* 32 RO */
#define AIACC_REG_CAP               0x0008u /* 64 RO */
#define AIACC_REG_BUILD_ID          0x0010u /* 64 RO */

/* CAP field encoding. All values are 0-based counts where noted. */
#define AIACC_CAP_MQES_SHIFT        0
#define AIACC_CAP_MQES_MASK         0xffffull
#define AIACC_CAP_NUMQ_SHIFT        16
#define AIACC_CAP_NUMQ_MASK         0xfull
#define AIACC_CAP_DSTRD_SHIFT       20
#define AIACC_CAP_DSTRD_MASK        0xfull
#define AIACC_CAP_SQES_SHIFT        24
#define AIACC_CAP_SQES_MASK         0xfull
#define AIACC_CAP_CQES_SHIFT        28
#define AIACC_CAP_CQES_MASK         0xfull
#define AIACC_CAP_OPSET_SHIFT       32
#define AIACC_CAP_OPSET_MASK        0xffull
#define AIACC_CAP_TO_SHIFT          40
#define AIACC_CAP_TO_MASK           0xffull
#define AIACC_CAP_MPSMIN_SHIFT      48
#define AIACC_CAP_MPSMIN_MASK       0xfull
#define AIACC_CAP_MPSMAX_SHIFT      52
#define AIACC_CAP_MPSMAX_MASK       0xfull
#define AIACC_CAP_DMA64             (1ull << 56)
#define AIACC_CAP_INTX              (1ull << 57)
#define AIACC_CAP_COAL              (1ull << 58)
#define AIACC_CAP_FLR               (1ull << 59)

#define AIACC_CAP_FIELD(cap, name) \
	(((cap) >> AIACC_CAP_##name##_SHIFT) & AIACC_CAP_##name##_MASK)

/* Convenience: 1-based values a driver actually wants. */
#define AIACC_CAP_MAX_QUEUE_ENTRIES(cap) (AIACC_CAP_FIELD(cap, MQES) + 1u)
#define AIACC_CAP_NUM_QUEUES(cap)        (AIACC_CAP_FIELD(cap, NUMQ) + 1u)
#define AIACC_CAP_DB_STRIDE(cap)         (4u << AIACC_CAP_FIELD(cap, DSTRD))
#define AIACC_CAP_SQE_SIZE(cap)          (1u << AIACC_CAP_FIELD(cap, SQES))
#define AIACC_CAP_CQE_SIZE(cap)          (1u << AIACC_CAP_FIELD(cap, CQES))
#define AIACC_CAP_TIMEOUT_MS(cap)        (AIACC_CAP_FIELD(cap, TO) * 100u)

/* OPSET group bits. */
#define AIACC_OPSET_ELEMENTWISE     (1u << 0)
#define AIACC_OPSET_REDUCTION       (1u << 1)
#define AIACC_OPSET_MOVE            (1u << 2)
#define AIACC_OPSET_CONTROL         (1u << 3)

/* Reset values used by the model when no property overrides them. */
#define AIACC_CAP_DEFAULT_MQES      1023u
#define AIACC_CAP_DEFAULT_NUMQ      3u
#define AIACC_CAP_DEFAULT_DSTRD     2u
#define AIACC_CAP_DEFAULT_SQES      6u
#define AIACC_CAP_DEFAULT_CQES      4u
#define AIACC_CAP_DEFAULT_OPSET     0x0fu
#define AIACC_CAP_DEFAULT_TO        5u
#define AIACC_CAP_DEFAULT_MPSMIN    0u
#define AIACC_CAP_DEFAULT_MPSMAX    4u

#define AIACC_MAX_QUEUES            16u /* CAP.NUMQ is 4 bits wide */

/* ------------------------------------------------------------------ */
/* §4.2 Global control block                                           */
/* ------------------------------------------------------------------ */

#define AIACC_REG_CTRL              0x0100u /* 32 RW */
#define AIACC_REG_STATUS            0x0104u /* 32 RO */
#define AIACC_REG_WATCHDOG          0x0108u /* 32 RW, cfg-locked to CTRL.EN */
#define AIACC_REG_MAX_XFER          0x010cu /* 32 RO */

#define AIACC_MAX_XFER_DEFAULT      0x01000000u /* 16 Mi elements */

#define AIACC_CTRL_EN               (1u << 0)
#define AIACC_CTRL_RST              (1u << 1)   /* RW1S, self-clearing */
#define AIACC_CTRL_IRQ_EN           (1u << 2)
#define AIACC_CTRL_STRICT           (1u << 3)
#define AIACC_CTRL_MPS_SHIFT        4
#define AIACC_CTRL_MPS_MASK         0xfu
#define AIACC_CTRL_ARB_RR           (1u << 8)
#define AIACC_CTRL_WRITE_MASK       0x000001ffu /* bits 31:9 reserved */

#define AIACC_CTRL_MPS(ctrl) \
	(((ctrl) >> AIACC_CTRL_MPS_SHIFT) & AIACC_CTRL_MPS_MASK)

#define AIACC_STS_RDY               (1u << 0)
#define AIACC_STS_BUSY              (1u << 1)
#define AIACC_STS_FATAL             (1u << 2)
#define AIACC_STS_RST_ACTIVE        (1u << 3)
#define AIACC_STS_QUIESCING         (1u << 4)
#define AIACC_STS_PSTATE_SHIFT      8
#define AIACC_STS_PSTATE_MASK       0xfu
#define AIACC_STS_INFLIGHT_SHIFT    12
#define AIACC_STS_INFLIGHT_MASK     0xffu

#define AIACC_STS_PSTATE(s) \
	(((s) >> AIACC_STS_PSTATE_SHIFT) & AIACC_STS_PSTATE_MASK)
#define AIACC_STS_INFLIGHT(s) \
	(((s) >> AIACC_STS_INFLIGHT_SHIFT) & AIACC_STS_INFLIGHT_MASK)

#define AIACC_PSTATE_D0             0u
#define AIACC_PSTATE_D3HOT          3u

/* ------------------------------------------------------------------ */
/* §4.3 Interrupt block                                                */
/* ------------------------------------------------------------------ */

#define AIACC_REG_INT_STATUS        0x0200u /* 32 RO   */
#define AIACC_REG_INT_MASK          0x0204u /* 32 RW   */
#define AIACC_REG_INT_ACK           0x0208u /* 32 RW1C */
#define AIACC_REG_INT_FORCE         0x020cu /* 32 WO   */
#define AIACC_REG_VEC_MAP           0x0210u /* 32 RW   */
#define AIACC_REG_IRQ_COAL          0x0214u /* 32 RW   */

#define AIACC_INT_CQ(q)             (1u << (q))
#define AIACC_INT_CQ_ALL            0x0000000fu
#define AIACC_INT_ERR               (1u << 4)
#define AIACC_INT_ADMIN             (1u << 5)
#define AIACC_INT_PM                (1u << 6)
#define AIACC_INT_DBG               (1u << 7)
#define AIACC_INT_ALL               0x000000ffu

#define AIACC_INT_SOURCES           8u

#define AIACC_VEC_MAP_RESET         0x76543210u
#define AIACC_VEC_MAP_GET(vm, n)    (((vm) >> (4u * (n))) & 0xfu)

#define AIACC_IRQ_COAL_TIME_MASK    0x0000ffffu /* microseconds */
#define AIACC_IRQ_COAL_COUNT_SHIFT  16
#define AIACC_IRQ_COAL_COUNT_MASK   0xffu
#define AIACC_IRQ_COAL_ENABLE       (1u << 24)
#define AIACC_IRQ_COAL_WRITE_MASK   0x01ffffffu

/* ------------------------------------------------------------------ */
/* §4.4 Error block                                                    */
/* ------------------------------------------------------------------ */

#define AIACC_REG_ERR_STATUS        0x0300u /* 32 RW1C */
#define AIACC_REG_ERR_MASK          0x0304u /* 32 RW   */
#define AIACC_REG_ERR_INFO          0x0308u /* 32 RO   */
#define AIACC_REG_ERR_CID           0x030cu /* 32 RO   */
#define AIACC_REG_ERR_ADDR          0x0310u /* 64 RO   */
#define AIACC_REG_ERR_INJECT        0x0318u /* 32 WO   */

#define AIACC_ERR_BAD_OPCODE        (1u << 0)
#define AIACC_ERR_BAD_LEN           (1u << 1)
#define AIACC_ERR_MISALIGNED        (1u << 2)
#define AIACC_ERR_DMA_RD            (1u << 3)
#define AIACC_ERR_DMA_WR            (1u << 4)
#define AIACC_ERR_RSVD_SET          (1u << 5)
#define AIACC_ERR_WATCHDOG          (1u << 6)
#define AIACC_ERR_BAD_ADDR          (1u << 7)
#define AIACC_ERR_QUEUE_STATE       (1u << 8)
#define AIACC_ERR_BAD_TAIL          (1u << 9)   /* fatal */
#define AIACC_ERR_BAD_HEAD          (1u << 10)  /* fatal */
#define AIACC_ERR_CQ_OVERFLOW       (1u << 11)  /* fatal */
#define AIACC_ERR_QUEUE_CFG         (1u << 12)  /* fatal */
#define AIACC_ERR_INTERNAL          (1u << 13)  /* fatal */
#define AIACC_ERR_ALL               0x00003fffu

/* The set of ERR_STATUS bits that halt the device (§4.4). */
#define AIACC_ERR_FATAL_MASK \
	(AIACC_ERR_BAD_TAIL | AIACC_ERR_BAD_HEAD | AIACC_ERR_CQ_OVERFLOW | \
	 AIACC_ERR_QUEUE_CFG | AIACC_ERR_INTERNAL)

/* ERR_INFO field layout. */
#define AIACC_ERR_INFO_QID_SHIFT    0
#define AIACC_ERR_INFO_QID_MASK     0xfu
#define AIACC_ERR_INFO_IDX_SHIFT    4
#define AIACC_ERR_INFO_IDX_MASK     0xffffu
#define AIACC_ERR_INFO_OPC_SHIFT    24
#define AIACC_ERR_INFO_OPC_MASK     0xffu

#define AIACC_ERR_INFO_MAKE(qid, idx, opc)                                  \
	((((uint32_t)(qid) & AIACC_ERR_INFO_QID_MASK) << AIACC_ERR_INFO_QID_SHIFT) | \
	 (((uint32_t)(idx) & AIACC_ERR_INFO_IDX_MASK) << AIACC_ERR_INFO_IDX_SHIFT) | \
	 (((uint32_t)(opc) & AIACC_ERR_INFO_OPC_MASK) << AIACC_ERR_INFO_OPC_SHIFT))

/* ERR_INJECT field layout. Writes without the key byte are ignored. */
#define AIACC_ERR_INJECT_BIT_SHIFT      0
#define AIACC_ERR_INJECT_BIT_MASK       0xffu
#define AIACC_ERR_INJECT_SKIP_SHIFT     8
#define AIACC_ERR_INJECT_SKIP_MASK      0xffu
#define AIACC_ERR_INJECT_REPEAT         (1u << 16)
#define AIACC_ERR_INJECT_KEY_SHIFT      24
#define AIACC_ERR_INJECT_KEY_MASK       0xffu
#define AIACC_ERR_INJECT_KEY            0xf1u

#define AIACC_ERR_INJECT_MAKE(bit, skip, repeat)                              \
	(((uint32_t)(bit)  & AIACC_ERR_INJECT_BIT_MASK)  |                        \
	 (((uint32_t)(skip) & AIACC_ERR_INJECT_SKIP_MASK) << AIACC_ERR_INJECT_SKIP_SHIFT) | \
	 ((repeat) ? AIACC_ERR_INJECT_REPEAT : 0u) |                              \
	 ((uint32_t)AIACC_ERR_INJECT_KEY << AIACC_ERR_INJECT_KEY_SHIFT))

/* ------------------------------------------------------------------ */
/* §4.5 Statistics block                                               */
/* ------------------------------------------------------------------ */

#define AIACC_REG_STAT_BASE         0x0400u
#define AIACC_REG_STAT_SUBMITTED    0x0400u
#define AIACC_REG_STAT_COMPLETED    0x0408u
#define AIACC_REG_STAT_ERRORED      0x0410u
#define AIACC_REG_STAT_BYTES_RD     0x0418u
#define AIACC_REG_STAT_BYTES_WR     0x0420u
#define AIACC_REG_STAT_IRQS         0x0428u
#define AIACC_REG_STAT_DOORBELLS    0x0430u
#define AIACC_REG_STAT_BUSY_NS      0x0438u
#define AIACC_REG_STAT_D3_ENTRIES   0x0440u
#define AIACC_REG_STAT_CTRL         0x04f8u /* 32 WO, keyed */

#define AIACC_STAT_CTRL_KEY         0x57470000u /* write to zero all counters */

/* Index space for the counter array, in the order above. */
enum aiacc_stat_id {
	AIACC_STAT_SUBMITTED = 0,
	AIACC_STAT_COMPLETED,
	AIACC_STAT_ERRORED,
	AIACC_STAT_BYTES_RD,
	AIACC_STAT_BYTES_WR,
	AIACC_STAT_IRQS,
	AIACC_STAT_DOORBELLS,
	AIACC_STAT_BUSY_NS,
	AIACC_STAT_D3_ENTRIES,
	AIACC_STAT_COUNT
};

#define AIACC_STAT_INDEX(off)       (((off) - AIACC_REG_STAT_BASE) / 8u)

/* ------------------------------------------------------------------ */
/* §4.6 Per-queue configuration                                        */
/* ------------------------------------------------------------------ */

#define AIACC_Q_STRIDE              0x40u
#define AIACC_Q_BASE(q)             (AIACC_REGION_QUEUE_BASE + (q) * AIACC_Q_STRIDE)
#define AIACC_Q_SQ_BASE(q)          (AIACC_Q_BASE(q) + 0x00u) /* 64 RW cfg-locked */
#define AIACC_Q_CQ_BASE(q)          (AIACC_Q_BASE(q) + 0x08u) /* 64 RW cfg-locked */
#define AIACC_Q_SQ_SIZE(q)          (AIACC_Q_BASE(q) + 0x10u) /* 32 RW cfg-locked */
#define AIACC_Q_CQ_SIZE(q)          (AIACC_Q_BASE(q) + 0x14u) /* 32 RW cfg-locked */
#define AIACC_Q_CTRL(q)             (AIACC_Q_BASE(q) + 0x18u) /* 32 RW */
#define AIACC_Q_STATUS(q)           (AIACC_Q_BASE(q) + 0x1cu) /* 32 RO */
#define AIACC_Q_SQ_HEAD(q)          (AIACC_Q_BASE(q) + 0x20u) /* 32 RO */
#define AIACC_Q_CQ_TAIL(q)          (AIACC_Q_BASE(q) + 0x24u) /* 32 RO */
#define AIACC_Q_IV(q)               (AIACC_Q_BASE(q) + 0x28u) /* 32 RW */

#define AIACC_QCTRL_ENABLE          (1u << 0)
#define AIACC_QCTRL_RESET           (1u << 1) /* RW1S, self-clearing */
#define AIACC_QCTRL_IRQ_EN          (1u << 2)
#define AIACC_QCTRL_WEIGHT_SHIFT    4
#define AIACC_QCTRL_WEIGHT_MASK     0xfu
#define AIACC_QCTRL_WRITE_MASK      0x000000ffu

#define AIACC_QCTRL_WEIGHT(c) \
	(((c) >> AIACC_QCTRL_WEIGHT_SHIFT) & AIACC_QCTRL_WEIGHT_MASK)

#define AIACC_QSTS_ENABLED          (1u << 0)
#define AIACC_QSTS_SQ_EMPTY         (1u << 1)
#define AIACC_QSTS_CQ_FULL          (1u << 2)
#define AIACC_QSTS_ERROR            (1u << 3)
#define AIACC_QSTS_QUIESCING        (1u << 4)
#define AIACC_QSTS_INFLIGHT_SHIFT   16
#define AIACC_QSTS_INFLIGHT_MASK    0xffffu

#define AIACC_Q_IV_MASK             0xfu

#define AIACC_Q_SIZE_MASK           0xffffu
#define AIACC_Q_SIZE_MIN            16u
#define AIACC_RING_ALIGN            4096u   /* SQ_BASE/CQ_BASE alignment */

/* ------------------------------------------------------------------ */
/* §5 Doorbell page                                                    */
/* ------------------------------------------------------------------ */

#define AIACC_DB_STRIDE             16u /* = 4 << CAP.DSTRD, DSTRD = 2 */
#define AIACC_SQ_DB(q)              (AIACC_REGION_DOORBELL_BASE + (q) * AIACC_DB_STRIDE + 0u)
#define AIACC_CQ_DB(q)              (AIACC_REGION_DOORBELL_BASE + (q) * AIACC_DB_STRIDE + 8u)

/* ------------------------------------------------------------------ */
/* §6 Submission descriptor                                            */
/* ------------------------------------------------------------------ */

struct aiacc_sqe {
	aiacc_le16 opcode;
	aiacc_u8   flags;
	aiacc_u8   shift;
	aiacc_le32 cid;
	aiacc_le64 src0_addr;
	aiacc_le64 src1_addr;
	aiacc_le64 dst_addr;
	aiacc_le32 len;
	aiacc_le32 imm;
	aiacc_le32 rsvd0;
	aiacc_le32 rsvd1;
	aiacc_le64 rsvd2;   /* earmarked for an SGL pointer */
	aiacc_le64 rsvd3;
};
AIACC_STATIC_ASSERT(sizeof(struct aiacc_sqe) == 64, "sqe must be 64 bytes");

#define AIACC_SQE_SIZE              64u

/* Opcodes (§6.1). */
#define AIACC_OP_NOP                0x0000u
#define AIACC_OP_VEC_ADD            0x0001u
#define AIACC_OP_VEC_SUB            0x0002u
#define AIACC_OP_VEC_MUL            0x0003u
#define AIACC_OP_VEC_ADDS           0x0004u
#define AIACC_OP_VEC_MULS           0x0005u
#define AIACC_OP_RELU               0x0006u
#define AIACC_OP_DOT                0x0010u
#define AIACC_OP_SUM                0x0011u
#define AIACC_OP_ARGMAX             0x0012u
#define AIACC_OP_MEMCPY             0x0020u
#define AIACC_OP_FILL               0x0021u
#define AIACC_OP_FENCE              0x0030u
#define AIACC_OP_SELF_TEST          0x0031u
#define AIACC_OP_INVALID            0xffffu /* guaranteed to stay invalid */

/* Descriptor flags (§6.2). */
#define AIACC_F_FENCE_BEFORE        (1u << 0)
#define AIACC_F_IRQ                 (1u << 1)
#define AIACC_F_SATURATE            (1u << 2)
#define AIACC_F_NO_WRITE            (1u << 3)
#define AIACC_F_ALL                 0x0fu

#define AIACC_SHIFT_MAX             31u
#define AIACC_BUF_ALIGN             4u /* rule B1 */

/* ------------------------------------------------------------------ */
/* §7 Completion entry                                                 */
/* ------------------------------------------------------------------ */

struct aiacc_cqe {
	aiacc_le32 cid;
	aiacc_le32 result;
	aiacc_le16 sq_head;
	aiacc_u8   qid;
	aiacc_u8   rsvd;
	aiacc_le16 status;
	aiacc_le16 flags;   /* bit 0 = phase */
};
AIACC_STATIC_ASSERT(sizeof(struct aiacc_cqe) == 16, "cqe must be 16 bytes");

#define AIACC_CQE_SIZE              16u
#define AIACC_CQE_PHASE             (1u << 0)

/* Status codes (§7.1). */
#define AIACC_SC_SUCCESS            0x0000u
#define AIACC_SC_BAD_OPCODE         0x0001u
#define AIACC_SC_BAD_LEN            0x0002u
#define AIACC_SC_MISALIGNED         0x0003u
#define AIACC_SC_DMA_READ           0x0004u
#define AIACC_SC_DMA_WRITE          0x0005u
#define AIACC_SC_SATURATED          0x0006u
#define AIACC_SC_ABORTED            0x0007u
#define AIACC_SC_TIMEOUT            0x0008u
#define AIACC_SC_RSVD_SET           0x0009u
#define AIACC_SC_BAD_ADDR           0x000au

/* ------------------------------------------------------------------ */
/* Access-rule helpers, shared by the model and by the test suite       */
/* ------------------------------------------------------------------ */

/* Rule A2: a dropped read returns all ones. */
#define AIACC_BAD_READ_VALUE        0xffffffffffffffffull

static inline int aiacc_is_power_of_two(uint32_t v)
{
	return v != 0u && (v & (v - 1u)) == 0u;
}

#endif /* AIACC_REGS_H */
