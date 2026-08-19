/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * aiacc_core.c - AIACC register file and admin state machine, revision 1.0
 *
 * Implements docs/aiacc-spec-v1.0.md §3 (access rules), §4 (register map),
 * §5 (doorbells), §8 (reset) and §10 (power management).
 *
 * Phase 2 scope: MMIO only. Descriptor fetch, DMA and completion posting
 * (§6, §7) are phase 4 and are deliberately absent - the queues here track
 * indices and state but nothing consumes them yet. Every hook the engine will
 * need (aiacc_core_raise_error, aiacc_core_raise_irq, aiacc_core_inject_take,
 * aiacc_stat_add) already exists and is already under test.
 *
 * No QEMU headers. See aiacc_core.h for why.
 */

#include <string.h>
#include <stdlib.h>

#include "aiacc_core.h"

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

/* A queue id used for errors that are not attributable to a queue. */
#define AIACC_QID_NONE 0xffffffffu

static uint64_t aiacc_all_ones(unsigned size)
{
	return (size >= 8) ? 0xffffffffffffffffull : 0xffffffffull;
}

static bool aiacc_access_geometry_ok(uint64_t offset, unsigned size)
{
	/* Rule A1: 4- or 8-byte, naturally aligned. Nothing else exists. */
	if (size != 4 && size != 8) {
		return false;
	}
	return (offset & (uint64_t)(size - 1)) == 0;
}

static uint32_t aiacc_mps_min(const AiaccCore *core)
{
	return (uint32_t)AIACC_CAP_FIELD(core->cap, MPSMIN);
}

static uint32_t aiacc_mps_max(const AiaccCore *core)
{
	return (uint32_t)AIACC_CAP_FIELD(core->cap, MPSMAX);
}

static uint32_t aiacc_max_entries(const AiaccCore *core)
{
	return (uint32_t)AIACC_CAP_FIELD(core->cap, MQES) + 1u;
}

/* ------------------------------------------------------------------ */
/* Interrupt delivery - §4.3                                           */
/* ------------------------------------------------------------------ */

/*
 * Which MSI-X vector carries source @n.
 *
 * Sources 0..NUMQ-1 are the per-CQ sources and take their vector from that
 * queue's Q_IV, which §4.6 says overrides VEC_MAP. Everything else reads its
 * nibble out of VEC_MAP. §4.3 rule 4 then collapses any vector index the host
 * did not allocate onto vector 0; the model's stand-in for "what the host
 * allocated" is the msix-vectors property, which is the table size.
 */
static unsigned aiacc_vector_for(const AiaccCore *core, unsigned n)
{
	unsigned vec;

	if (n < core->cfg.num_queues) {
		vec = core->q[n].iv & AIACC_Q_IV_MASK;
	} else {
		vec = AIACC_VEC_MAP_GET(core->vec_map, n);
	}

	if (vec >= core->cfg.msix_vectors) {
		vec = 0;
	}
	return vec;
}

/*
 * Recompute delivery. Called after every change to INT_STATUS, INT_MASK or
 * CTRL.IRQ_EN.
 *
 * The edge is taken on the *masked* value, which is what makes §4.3 rule 3
 * fall out for free: unmasking a source whose status bit is already set moves
 * that bit of `deliver` from 0 to 1 and therefore sends a message. Getting
 * this wrong is the classic lost-interrupt bug the rule exists to prevent.
 */
static void aiacc_int_update(AiaccCore *core)
{
	uint32_t deliver = 0;
	uint32_t edges;
	bool msix;
	unsigned n;

	if (core->ctrl & AIACC_CTRL_IRQ_EN) {
		deliver = core->int_status & ~core->int_mask & AIACC_INT_ALL;
	}

	edges = deliver & ~core->int_delivered;
	core->int_delivered = deliver;

	msix = core->ops->msix_enabled &&
	       core->ops->msix_enabled(core->opaque);

	if (msix) {
		/* §4.3 rule 5: MSI-X and INTx are mutually exclusive. */
		if (core->intx_level) {
			core->intx_level = false;
			if (core->ops->set_intx) {
				core->ops->set_intx(core->opaque, 0);
			}
		}
		for (n = 0; n < AIACC_INT_SOURCES; n++) {
			if (!(edges & (1u << n))) {
				continue;
			}
			core->stats[AIACC_STAT_IRQS]++;
			if (core->ops->msix_notify) {
				core->ops->msix_notify(core->opaque,
						       aiacc_vector_for(core, n));
			}
		}
	} else {
		/* INTx is level-triggered and shared. */
		bool level = deliver != 0;

		if (level != core->intx_level) {
			core->intx_level = level;
			if (level) {
				core->stats[AIACC_STAT_IRQS]++;
			}
			if (core->ops->set_intx) {
				core->ops->set_intx(core->opaque, level ? 1 : 0);
			}
		}
	}
}

void aiacc_core_raise_irq(AiaccCore *core, uint32_t sources)
{
	core->int_status |= sources & AIACC_INT_ALL;
	aiacc_int_update(core);
}

/* ------------------------------------------------------------------ */
/* Errors - §4.4                                                       */
/* ------------------------------------------------------------------ */

void aiacc_core_raise_error(AiaccCore *core, uint32_t err_bit, uint32_t qid,
			    uint32_t desc_idx, uint16_t opcode, uint32_t cid,
			    uint64_t addr)
{
	/*
	 * First-failure data capture: the capture registers belong to the first
	 * error since ERR_STATUS last read back zero. Later errors set their
	 * bit but must not overwrite the evidence.
	 */
	if (core->err_status == 0) {
		core->err_info = AIACC_ERR_INFO_MAKE(qid == AIACC_QID_NONE ? 0 : qid,
						     desc_idx, opcode & 0xffu);
		core->err_cid = cid;
		core->err_addr = addr;
	}

	core->err_status |= err_bit;

	if (qid != AIACC_QID_NONE && qid < core->cfg.num_queues) {
		core->q[qid].status |= AIACC_QSTS_ERROR;
	}

	if (err_bit & AIACC_ERR_FATAL_MASK) {
		/*
		 * §4.4: fatal errors halt the device. RDY drops, no further
		 * descriptors are fetched, and outstanding work is abandoned
		 * *without* completions - the driver has to time out and
		 * reclaim, which is the recovery path worth testing.
		 */
		core->status |= AIACC_STS_FATAL;
		core->status &= ~(AIACC_STS_RDY | AIACC_STS_QUIESCING);
		core->pending = AIACC_PENDING_NONE;
		if (core->ops->mod_timer) {
			core->ops->mod_timer(core->opaque, 0);
		}
	}

	if (err_bit & ~core->err_mask) {
		aiacc_core_raise_irq(core, AIACC_INT_ERR);
	}
}

/* Convenience wrapper for the many errors with no descriptor context. */
static void aiacc_err(AiaccCore *core, uint32_t bit, uint32_t qid)
{
	aiacc_core_raise_error(core, bit, qid, 0, 0, 0, 0);
}

uint32_t aiacc_core_inject_take(AiaccCore *core)
{
	uint32_t bit;

	if (!core->inject_armed) {
		return 0;
	}
	if (core->inject_skip) {
		core->inject_skip--;
		return 0;
	}

	bit = (core->inject_bit < 32) ? (1u << core->inject_bit) : 0u;
	if (!core->inject_repeat) {
		core->inject_armed = false;
	}
	return bit & AIACC_ERR_ALL;
}

/* ------------------------------------------------------------------ */
/* Deferred admin operations                                           */
/* ------------------------------------------------------------------ */

static void aiacc_schedule(AiaccCore *core, int what, uint32_t delay_us)
{
	core->pending = what;

	if (delay_us == 0) {
		/*
		 * Zero latency is the default: complete inline. The driver
		 * still has to poll, it just always succeeds on the first
		 * read. Setting reset-latency-us makes the poll loop real.
		 */
		aiacc_core_timer(core);
		return;
	}

	if (core->ops->mod_timer) {
		core->ops->mod_timer(core->opaque, (int64_t)delay_us * 1000);
	}
}

static void aiacc_cancel_pending(AiaccCore *core)
{
	core->pending = AIACC_PENDING_NONE;
	if (core->ops->mod_timer) {
		core->ops->mod_timer(core->opaque, 0);
	}
}

void aiacc_core_timer(AiaccCore *core)
{
	int what = core->pending;

	core->pending = AIACC_PENDING_NONE;

	switch (what) {
	case AIACC_PENDING_RESET:
		/* §8.2 step 7 */
		core->ctrl &= ~AIACC_CTRL_RST;
		core->status &= ~AIACC_STS_RST_ACTIVE;
		aiacc_core_raise_irq(core, AIACC_INT_ADMIN);
		break;

	case AIACC_PENDING_ENABLE:
		/*
		 * §4.2: RDY follows CTRL.EN within CAP.TO. The spec does not
		 * list "device enabled" as an ADMIN interrupt source, so none
		 * is raised - the driver polls RDY. See docs/phase2-notes.md.
		 */
		core->status |= AIACC_STS_RDY;
		break;

	case AIACC_PENDING_QUIESCE:
		/* §8.3 step 3 */
		core->status &= ~(AIACC_STS_RDY | AIACC_STS_QUIESCING);
		aiacc_core_raise_irq(core, AIACC_INT_ADMIN);
		break;

	default:
		break;
	}
}

/* ------------------------------------------------------------------ */
/* Reset - §8                                                          */
/* ------------------------------------------------------------------ */

static void aiacc_reset_state(AiaccCore *core, AiaccResetScope scope)
{
	uint32_t i;

	core->ctrl = core->cfg.strict_default ? AIACC_CTRL_STRICT : 0u;
	core->watchdog = 0;

	core->int_status = 0;
	core->int_mask = 0xffffffffu;   /* reset value masks everything */
	core->int_delivered = 0;
	core->vec_map = AIACC_VEC_MAP_RESET;
	core->irq_coal = 0;

	core->err_status = 0;
	core->err_mask = 0;
	core->err_info = 0;
	core->err_cid = 0;
	core->err_addr = 0;

	core->inject_armed = false;
	core->inject_repeat = false;
	core->inject_bit = 0;
	core->inject_skip = 0;

	for (i = 0; i < AIACC_MAX_QUEUES; i++) {
		AiaccQueue *q = &core->q[i];

		q->ctrl = 0;
		q->status = 0;
		q->iv = i & AIACC_Q_IV_MASK;
		q->sq_head = 0;
		q->sq_tail = 0;
		q->cq_tail = 0;
		q->cq_head = 0;
		q->inflight = 0;
		q->phase = 1;   /* §7.2: phase starts at 1 after any reset */

		if (scope != AIACC_RESET_SOFT) {
			/*
			 * §8.2 item 5: a soft reset deliberately *preserves*
			 * queue bases and sizes so a driver recovering from a
			 * fatal error can re-enable without reallocating its
			 * rings. FLR and a lossy D3 exit do not.
			 */
			q->sq_base = 0;
			q->cq_base = 0;
			q->sq_size = 0;
			q->cq_size = 0;
		}
	}

	if (scope == AIACC_RESET_FULL) {
		memset(core->stats, 0, sizeof(core->stats));
		memset(core->stat_shadow, 0, sizeof(core->stat_shadow));
		if (core->scratch) {
			/*
			 * §8.1: scratchpad contents are undefined after FLR.
			 * Poisoning rather than zeroing makes a driver that
			 * quietly depends on zeroed SRAM fail loudly.
			 */
			memset(core->scratch, 0xff, core->scratch_size);
		}
		core->pstate = AIACC_PSTATE_D0;
		core->d3_entered_busy = false;
	}

	core->status = (uint32_t)core->pstate << AIACC_STS_PSTATE_SHIFT;

	if (core->intx_level) {
		core->intx_level = false;
		if (core->ops->set_intx) {
			core->ops->set_intx(core->opaque, 0);
		}
	}
}

void aiacc_core_reset(AiaccCore *core, AiaccResetScope scope)
{
	aiacc_cancel_pending(core);

	if (scope != AIACC_RESET_SOFT) {
		aiacc_reset_state(core, scope);
		return;
	}

	/* §8.2 steps 1-6 take effect immediately... */
	aiacc_reset_state(core, AIACC_RESET_SOFT);
	core->ctrl |= AIACC_CTRL_RST;
	core->status |= AIACC_STS_RST_ACTIVE;

	/* ...step 7 completes after the modelled latency. */
	aiacc_schedule(core, AIACC_PENDING_RESET, core->cfg.reset_latency_us);
}

/* ------------------------------------------------------------------ */
/* Queues - §4.6, §8.4                                                 */
/* ------------------------------------------------------------------ */

static bool aiacc_queue_cfg_valid(const AiaccCore *core, const AiaccQueue *q)
{
	uint32_t max = aiacc_max_entries(core);

	if (q->sq_base == 0 || (q->sq_base & (AIACC_RING_ALIGN - 1))) {
		return false;
	}
	if (q->cq_base == 0 || (q->cq_base & (AIACC_RING_ALIGN - 1))) {
		return false;
	}
	if (!aiacc_is_power_of_two(q->sq_size) || q->sq_size < AIACC_Q_SIZE_MIN ||
	    q->sq_size > max) {
		return false;
	}
	if (!aiacc_is_power_of_two(q->cq_size) || q->cq_size < AIACC_Q_SIZE_MIN ||
	    q->cq_size > max) {
		return false;
	}
	return true;
}

static void aiacc_queue_enable(AiaccCore *core, uint32_t qid)
{
	AiaccQueue *q = &core->q[qid];

	if (!aiacc_queue_cfg_valid(core, q)) {
		/* §4.4 bit 12: invalid base/size at enable time is fatal. */
		q->ctrl &= ~AIACC_QCTRL_ENABLE;
		aiacc_err(core, AIACC_ERR_QUEUE_CFG, qid);
		return;
	}

	q->sq_head = 0;
	q->sq_tail = 0;
	q->cq_tail = 0;
	q->cq_head = 0;
	q->inflight = 0;
	q->phase = 1;
	q->status = AIACC_QSTS_ENABLED | AIACC_QSTS_SQ_EMPTY;

	aiacc_core_raise_irq(core, AIACC_INT_ADMIN);
}

static void aiacc_queue_disable(AiaccCore *core, uint32_t qid)
{
	AiaccQueue *q = &core->q[qid];

	/*
	 * §4.6: 1->0 quiesces the queue, in-flight descriptors complete first.
	 * With no descriptor engine yet, inflight is always 0 and the drain is
	 * instantaneous. Phase 4 replaces this with a real drain that leaves
	 * Q_STATUS.QUIESCING visible until INFLIGHT reaches zero.
	 */
	q->status &= ~(AIACC_QSTS_ENABLED | AIACC_QSTS_QUIESCING);
	q->status |= AIACC_QSTS_SQ_EMPTY;

	aiacc_core_raise_irq(core, AIACC_INT_ADMIN);
}

static void aiacc_queue_reset(AiaccCore *core, uint32_t qid)
{
	AiaccQueue *q = &core->q[qid];

	/*
	 * §8.4: indices to 0, phase to 1, base/size preserved, ERROR cleared
	 * last. Other queues are untouched. In-flight descriptors would be
	 * posted as SC_ABORTED here (phase 4).
	 */
	q->sq_head = 0;
	q->sq_tail = 0;
	q->cq_tail = 0;
	q->cq_head = 0;
	q->inflight = 0;
	q->phase = 1;
	q->status &= ~(AIACC_QSTS_CQ_FULL | AIACC_QSTS_QUIESCING |
		       AIACC_QSTS_INFLIGHT_MASK << AIACC_QSTS_INFLIGHT_SHIFT);
	q->status |= AIACC_QSTS_SQ_EMPTY;
	q->status &= ~AIACC_QSTS_ERROR;
}

/*
 * §5.2: is @h a legal new CQ head?
 *
 * Legal values are the ones between the driver's current head and the device's
 * producer index, walking forward with wrap. Everything else means the driver
 * claimed to have consumed entries the device never wrote, which is fatal.
 */
static bool aiacc_cq_head_legal(const AiaccQueue *q, uint32_t h)
{
	uint32_t size = q->cq_size;
	uint32_t avail, want;

	if (size == 0) {
		return false;
	}
	avail = (q->cq_tail + size - q->cq_head) % size;
	want  = (h + size - q->cq_head) % size;
	return want <= avail;
}

/* ------------------------------------------------------------------ */
/* Doorbells - §5                                                      */
/* ------------------------------------------------------------------ */

static void aiacc_sq_doorbell(AiaccCore *core, uint32_t qid, uint32_t val)
{
	AiaccQueue *q = &core->q[qid];

	if (core->status & AIACC_STS_FATAL) {
		return;                         /* discarded silently */
	}

	/*
	 * Spec §5.1 tabulates the bounds check above the queue-state check.
	 * We evaluate state first: SQ_SIZE only has meaning while the queue is
	 * enabled, so bounds-checking a doorbell against the size of a disabled
	 * queue would turn a benign driver bug into a fatal one. Recorded in
	 * docs/phase2-notes.md as a deliberate deviation.
	 */
	if (!(q->status & AIACC_QSTS_ENABLED) || !aiacc_core_ready(core)) {
		aiacc_err(core, AIACC_ERR_QUEUE_STATE, qid);
		return;
	}

	if (val >= q->sq_size) {
		aiacc_err(core, AIACC_ERR_BAD_TAIL, qid);
		return;
	}

	core->stats[AIACC_STAT_DOORBELLS]++;
	q->sq_tail = val;

	if (q->sq_tail == q->sq_head) {
		q->status |= AIACC_QSTS_SQ_EMPTY;    /* T == SQ_HEAD: no-op */
	} else {
		q->status &= ~AIACC_QSTS_SQ_EMPTY;
	}

	/* Phase 4: kick the descriptor engine here. */
}

static void aiacc_cq_doorbell(AiaccCore *core, uint32_t qid, uint32_t val)
{
	AiaccQueue *q = &core->q[qid];

	if (core->status & AIACC_STS_FATAL) {
		return;
	}

	if (!(q->status & AIACC_QSTS_ENABLED) || !aiacc_core_ready(core)) {
		aiacc_err(core, AIACC_ERR_QUEUE_STATE, qid);
		return;
	}

	if (val >= q->cq_size || !aiacc_cq_head_legal(q, val)) {
		aiacc_err(core, AIACC_ERR_BAD_HEAD, qid);
		return;
	}

	core->stats[AIACC_STAT_DOORBELLS]++;
	q->cq_head = val;
	q->status &= ~AIACC_QSTS_CQ_FULL;

	/*
	 * §5.2 / §4.3 rule 6. If entries remain outstanding after the head
	 * moved, re-assert the queue's completion source so the driver cannot
	 * lose the remainder; if the ring is now empty, the source is simply
	 * re-armed for the next posting.
	 */
	if (q->cq_head != q->cq_tail) {
		aiacc_core_raise_irq(core, AIACC_INT_CQ(qid));
	}
}

/* ------------------------------------------------------------------ */
/* Register classification                                             */
/* ------------------------------------------------------------------ */

enum {
	AIACC_ACC_RSVD = 0,
	AIACC_ACC_RO,
	AIACC_ACC_RW,
	AIACC_ACC_WO,
	AIACC_ACC_RW1C,
};

typedef struct AiaccRegInfo {
	uint32_t base;      /* offset of the register itself */
	uint8_t  width;     /* 4 or 8; 0 means reserved */
	uint8_t  access;
	bool     high_word; /* this access targets bits 63:32 of a 64-bit reg */
	uint32_t qid;       /* for per-queue registers */
} AiaccRegInfo;

static void aiacc_reg_lookup(const AiaccCore *core, uint32_t off,
			     AiaccRegInfo *ri)
{
	memset(ri, 0, sizeof(*ri));
	ri->base = off;
	ri->qid = AIACC_QID_NONE;

#define R32(o, a)  case (o): ri->width = 4; ri->access = (a); return
#define R64(o, a)  case (o): ri->width = 8; ri->access = (a); return;      \
		   case (o) + 4: ri->base = (o); ri->width = 8;            \
				 ri->access = (a); ri->high_word = true; return

	switch (off) {
	R32(AIACC_REG_MAGIC,      AIACC_ACC_RO);
	R32(AIACC_REG_VERSION,    AIACC_ACC_RO);
	R64(AIACC_REG_CAP,        AIACC_ACC_RO);
	R64(AIACC_REG_BUILD_ID,   AIACC_ACC_RO);

	R32(AIACC_REG_CTRL,       AIACC_ACC_RW);
	R32(AIACC_REG_STATUS,     AIACC_ACC_RO);
	R32(AIACC_REG_WATCHDOG,   AIACC_ACC_RW);
	R32(AIACC_REG_MAX_XFER,   AIACC_ACC_RO);

	R32(AIACC_REG_INT_STATUS, AIACC_ACC_RO);
	R32(AIACC_REG_INT_MASK,   AIACC_ACC_RW);
	R32(AIACC_REG_INT_ACK,    AIACC_ACC_RW1C);
	R32(AIACC_REG_INT_FORCE,  AIACC_ACC_WO);
	R32(AIACC_REG_VEC_MAP,    AIACC_ACC_RW);
	R32(AIACC_REG_IRQ_COAL,   AIACC_ACC_RW);

	R32(AIACC_REG_ERR_STATUS, AIACC_ACC_RW1C);
	R32(AIACC_REG_ERR_MASK,   AIACC_ACC_RW);
	R32(AIACC_REG_ERR_INFO,   AIACC_ACC_RO);
	R32(AIACC_REG_ERR_CID,    AIACC_ACC_RO);
	R64(AIACC_REG_ERR_ADDR,   AIACC_ACC_RO);
	R32(AIACC_REG_ERR_INJECT, AIACC_ACC_WO);

	R32(AIACC_REG_STAT_CTRL,  AIACC_ACC_WO);
	default:
		break;
	}

#undef R32
#undef R64

	/* Statistics: nine 64-bit counters, 0x0400 .. 0x0447. */
	if (off >= AIACC_REG_STAT_BASE &&
	    off < AIACC_REG_STAT_BASE + AIACC_STAT_COUNT * 8u) {
		ri->base = off & ~7u;
		ri->width = 8;
		ri->access = AIACC_ACC_RO;
		ri->high_word = (off & 4u) != 0;
		return;
	}

	/* Per-queue configuration: NUMQ+1 blocks of 0x40 from 0x1000. */
	if (off >= AIACC_REGION_QUEUE_BASE &&
	    off < AIACC_REGION_QUEUE_BASE + core->cfg.num_queues * AIACC_Q_STRIDE) {
		uint32_t rel = (off - AIACC_REGION_QUEUE_BASE) % AIACC_Q_STRIDE;

		ri->qid = (off - AIACC_REGION_QUEUE_BASE) / AIACC_Q_STRIDE;

		switch (rel) {
		case 0x00: case 0x08:
			ri->base = off & ~7u;
			ri->width = 8;
			ri->access = AIACC_ACC_RW;
			ri->high_word = (off & 4u) != 0;
			return;
		case 0x04: case 0x0c:
			/* high words of SQ_BASE / CQ_BASE */
			ri->base = off & ~7u;
			ri->width = 8;
			ri->access = AIACC_ACC_RW;
			ri->high_word = true;
			return;
		case 0x10: case 0x14:
			ri->width = 4;
			ri->access = AIACC_ACC_RW;
			return;
		case 0x18:
			ri->width = 4;
			ri->access = AIACC_ACC_RW;
			return;
		case 0x1c: case 0x20: case 0x24:
			ri->width = 4;
			ri->access = AIACC_ACC_RO;
			return;
		case 0x28:
			ri->width = 4;
			ri->access = AIACC_ACC_RW;
			return;
		default:
			ri->qid = AIACC_QID_NONE;
			return;   /* reserved inside the queue block */
		}
	}

	/* Everything else in BAR0 is reserved: reads 0, writes discarded. */
}

/* True if @size is a legal access width for the register described by @ri. */
static bool aiacc_reg_size_ok(const AiaccRegInfo *ri, uint64_t off,
			      unsigned size)
{
	if (size == 8) {
		return ri->width == 8 && off == ri->base;
	}
	return ri->width >= 4;   /* 4-byte access to a 4- or 8-byte register */
}

/* ------------------------------------------------------------------ */
/* Statistics read - §4.5                                              */
/* ------------------------------------------------------------------ */

static uint64_t aiacc_stat_read(AiaccCore *core, const AiaccRegInfo *ri,
				unsigned size)
{
	unsigned idx = AIACC_STAT_INDEX(ri->base);
	uint64_t v;

	if (idx >= AIACC_STAT_COUNT) {
		return 0;
	}
	v = core->stats[idx];

	if (size == 8) {
		return v;                       /* atomic by construction */
	}
	if (!ri->high_word) {
		/*
		 * Reading the low word latches the high word. A driver that
		 * reads high-then-low gets a torn value, exactly as it would
		 * from hardware - which is why the driver must wrap this in
		 * one helper. Modelled, not smoothed over.
		 */
		core->stat_shadow[idx] = (uint32_t)(v >> 32);
		return (uint32_t)v;
	}
	return core->stat_shadow[idx];
}

/* ------------------------------------------------------------------ */
/* Read path                                                           */
/* ------------------------------------------------------------------ */

static uint32_t aiacc_status_read(AiaccCore *core)
{
	uint32_t total = 0;
	uint32_t i;

	for (i = 0; i < core->cfg.num_queues; i++) {
		total += core->q[i].inflight;
	}
	if (total > AIACC_STS_INFLIGHT_MASK) {
		total = AIACC_STS_INFLIGHT_MASK;    /* saturating, §4.2 */
	}

	core->status &= ~(AIACC_STS_BUSY |
			  (AIACC_STS_INFLIGHT_MASK << AIACC_STS_INFLIGHT_SHIFT));
	core->status &= ~(AIACC_STS_PSTATE_MASK << AIACC_STS_PSTATE_SHIFT);
	core->status |= total << AIACC_STS_INFLIGHT_SHIFT;
	core->status |= (uint32_t)core->pstate << AIACC_STS_PSTATE_SHIFT;
	if (total) {
		core->status |= AIACC_STS_BUSY;
	}
	return core->status;
}

/*
 * The field is derived from ri->base, not from the raw offset: for the two
 * 64-bit registers ri->base has already been normalised down to the low word,
 * so the high-word access at +4 lands on the same case.
 */
static uint32_t aiacc_queue_field(const AiaccRegInfo *ri)
{
	return (ri->base - AIACC_REGION_QUEUE_BASE) % AIACC_Q_STRIDE;
}

static uint64_t aiacc_queue_read(AiaccCore *core, const AiaccRegInfo *ri,
				 unsigned size)
{
	const AiaccQueue *q = &core->q[ri->qid];
	uint64_t v64;

	switch (aiacc_queue_field(ri)) {
	case 0x00:
		v64 = q->sq_base;
		break;
	case 0x08:
		v64 = q->cq_base;
		break;
	case 0x10:
		return q->sq_size & AIACC_Q_SIZE_MASK;
	case 0x14:
		return q->cq_size & AIACC_Q_SIZE_MASK;
	case 0x18:
		return q->ctrl;
	case 0x1c:
		return q->status |
		       ((q->inflight & AIACC_QSTS_INFLIGHT_MASK)
			<< AIACC_QSTS_INFLIGHT_SHIFT);
	case 0x20:
		return q->sq_head;
	case 0x24:
		return q->cq_tail;
	case 0x28:
		return q->iv & AIACC_Q_IV_MASK;
	default:
		return 0;
	}

	/* SQ_BASE / CQ_BASE: 8-byte reads are whole, 4-byte reads are halves. */
	if (size == 8) {
		return v64;
	}
	return ri->high_word ? (uint32_t)(v64 >> 32) : (uint32_t)v64;
}

uint64_t aiacc_core_read(AiaccCore *core, uint64_t offset, unsigned size)
{
	AiaccRegInfo ri;
	uint32_t off;
	uint64_t v64;

	/* Rule A2: a malformed access is dropped and reads all ones. */
	if (!aiacc_access_geometry_ok(offset, size) ||
	    offset >= AIACC_BAR0_SIZE) {
		return aiacc_all_ones(size);
	}

	/*
	 * Rule A7: in D3hot the device does not respond. Real hardware gives
	 * the host an unsupported-request completion, which the root complex
	 * turns into all-ones. The driver must never get here.
	 */
	if (core->pstate != AIACC_PSTATE_D0) {
		return aiacc_all_ones(size);
	}

	off = (uint32_t)offset;

	/* §5: the whole doorbell page reads as zero, with no side effects. */
	if (off >= AIACC_REGION_DOORBELL_BASE &&
	    off < AIACC_REGION_DOORBELL_END) {
		return 0;
	}

	aiacc_reg_lookup(core, off, &ri);

	if (ri.width == 0) {
		return 0;               /* reserved reads as zero */
	}
	if (!aiacc_reg_size_ok(&ri, offset, size)) {
		return aiacc_all_ones(size);
	}
	if (ri.access == AIACC_ACC_WO) {
		return 0;               /* WO registers read as zero */
	}

	if (ri.qid != AIACC_QID_NONE) {
		return aiacc_queue_read(core, &ri, size);
	}

	if (ri.base >= AIACC_REG_STAT_BASE &&
	    ri.base < AIACC_REG_STAT_BASE + AIACC_STAT_COUNT * 8u) {
		return aiacc_stat_read(core, &ri, size);
	}

	switch (ri.base) {
	case AIACC_REG_MAGIC:
		return AIACC_MAGIC;
	case AIACC_REG_VERSION:
		return AIACC_VERSION_VALUE;
	case AIACC_REG_CAP:
		v64 = core->cap;
		break;
	case AIACC_REG_BUILD_ID:
		v64 = core->cfg.build_id;
		break;
	case AIACC_REG_CTRL:
		return core->ctrl;
	case AIACC_REG_STATUS:
		return aiacc_status_read(core);
	case AIACC_REG_WATCHDOG:
		return core->watchdog;
	case AIACC_REG_MAX_XFER:
		return AIACC_MAX_XFER_DEFAULT;
	case AIACC_REG_INT_STATUS:
		return core->int_status;
	case AIACC_REG_INT_MASK:
		return core->int_mask;
	case AIACC_REG_INT_ACK:
		return 0;
	case AIACC_REG_VEC_MAP:
		return core->vec_map;
	case AIACC_REG_IRQ_COAL:
		return core->irq_coal;
	case AIACC_REG_ERR_STATUS:
		return core->err_status;
	case AIACC_REG_ERR_MASK:
		return core->err_mask;
	case AIACC_REG_ERR_INFO:
		return core->err_info;
	case AIACC_REG_ERR_CID:
		return core->err_cid;
	case AIACC_REG_ERR_ADDR:
		v64 = core->err_addr;
		break;
	default:
		return 0;
	}

	if (size == 8) {
		return v64;
	}
	return ri.high_word ? (uint32_t)(v64 >> 32) : (uint32_t)v64;
}

/* ------------------------------------------------------------------ */
/* Write path                                                          */
/* ------------------------------------------------------------------ */

static void aiacc_write_ctrl(AiaccCore *core, uint32_t val)
{
	uint32_t old = core->ctrl;
	uint32_t new_mps, old_mps;

	val &= AIACC_CTRL_WRITE_MASK;

	/*
	 * RST is RW1S and takes precedence over everything else in the same
	 * write. It is also the one bit rule A6 still honours once the device
	 * has latched a fatal error.
	 */
	if (val & AIACC_CTRL_RST) {
		aiacc_core_reset(core, AIACC_RESET_SOFT);
		return;
	}

	new_mps = AIACC_CTRL_MPS(val);
	old_mps = AIACC_CTRL_MPS(old);

	if (new_mps != old_mps) {
		if (old & AIACC_CTRL_EN) {
			/* A5: MPS is cfg-locked to EN. */
			val &= ~(AIACC_CTRL_MPS_MASK << AIACC_CTRL_MPS_SHIFT);
			val |= old_mps << AIACC_CTRL_MPS_SHIFT;
			aiacc_err(core, AIACC_ERR_QUEUE_STATE, AIACC_QID_NONE);
		} else if (new_mps < aiacc_mps_min(core) ||
			   new_mps > aiacc_mps_max(core)) {
			/*
			 * §4.2 requires MPS to lie in [MPSMIN, MPSMAX] but does
			 * not say what happens if it does not. We discard the
			 * field and latch nothing; see docs/phase2-notes.md.
			 */
			val &= ~(AIACC_CTRL_MPS_MASK << AIACC_CTRL_MPS_SHIFT);
			val |= old_mps << AIACC_CTRL_MPS_SHIFT;
		}
	}

	core->ctrl = val & ~AIACC_CTRL_RST;

	if ((core->ctrl & AIACC_CTRL_EN) && !(old & AIACC_CTRL_EN)) {
		core->status &= ~AIACC_STS_QUIESCING;
		aiacc_schedule(core, AIACC_PENDING_ENABLE,
			       core->cfg.enable_latency_us);
	} else if (!(core->ctrl & AIACC_CTRL_EN) && (old & AIACC_CTRL_EN)) {
		/* §8.3 graceful quiesce. */
		core->status |= AIACC_STS_QUIESCING;
		aiacc_schedule(core, AIACC_PENDING_QUIESCE,
			       core->cfg.enable_latency_us);
	}

	aiacc_int_update(core);     /* IRQ_EN may have changed */
}

static void aiacc_write_queue(AiaccCore *core, const AiaccRegInfo *ri,
			      unsigned size, uint64_t value)
{
	uint32_t qid = ri->qid;
	AiaccQueue *q = &core->q[qid];
	uint32_t field = aiacc_queue_field(ri);
	bool locked = (q->ctrl & AIACC_QCTRL_ENABLE) != 0;
	uint64_t *dst64 = NULL;

	switch (field) {
	case 0x00:
		dst64 = &q->sq_base;
		break;
	case 0x08:
		dst64 = &q->cq_base;
		break;
	case 0x10:
	case 0x14:
		if (locked) {
			aiacc_err(core, AIACC_ERR_QUEUE_STATE, qid);
			return;
		}
		if (field == 0x10) {
			q->sq_size = (uint32_t)value & AIACC_Q_SIZE_MASK;
		} else {
			q->cq_size = (uint32_t)value & AIACC_Q_SIZE_MASK;
		}
		return;

	case 0x18: {
		uint32_t v = (uint32_t)value & AIACC_QCTRL_WRITE_MASK;
		bool was_en = locked;
		bool want_en;

		if (v & AIACC_QCTRL_RESET) {
			aiacc_queue_reset(core, qid);
			v &= ~AIACC_QCTRL_RESET;   /* RW1S, self-clearing */
		}
		want_en = (v & AIACC_QCTRL_ENABLE) != 0;
		q->ctrl = v;

		if (want_en && !was_en) {
			aiacc_queue_enable(core, qid);
		} else if (!want_en && was_en) {
			aiacc_queue_disable(core, qid);
		}
		return;
	}

	case 0x28:
		q->iv = (uint32_t)value & AIACC_Q_IV_MASK;
		aiacc_int_update(core);
		return;

	default:
		return;     /* RO or reserved: discarded */
	}

	/* SQ_BASE / CQ_BASE, both cfg-locked. */
	if (locked) {
		aiacc_err(core, AIACC_ERR_QUEUE_STATE, qid);
		return;
	}
	if (size == 8) {
		*dst64 = value;
	} else if (ri->high_word) {
		*dst64 = (*dst64 & 0xffffffffull) | (value << 32);
	} else {
		*dst64 = (*dst64 & ~0xffffffffull) | (uint32_t)value;
	}
}

void aiacc_core_write(AiaccCore *core, uint64_t offset, unsigned size,
		      uint64_t value)
{
	AiaccRegInfo ri;
	uint32_t off;
	uint32_t v32;

	if (!aiacc_access_geometry_ok(offset, size) ||
	    offset >= AIACC_BAR0_SIZE) {
		return;                                     /* A2 */
	}
	if (core->pstate != AIACC_PSTATE_D0) {
		return;                                     /* A7 */
	}

	off = (uint32_t)offset;
	v32 = (uint32_t)value;

	/* Doorbells first: they are the only writes in 0x2000..0x2FFF. */
	if (off >= AIACC_REGION_DOORBELL_BASE &&
	    off < AIACC_REGION_DOORBELL_END) {
		uint32_t rel = off - AIACC_REGION_DOORBELL_BASE;
		uint32_t qid = rel / AIACC_DB_STRIDE;
		uint32_t sub = rel % AIACC_DB_STRIDE;

		if (size != 4 || qid >= core->cfg.num_queues) {
			return;
		}
		if (sub == 0) {
			aiacc_sq_doorbell(core, qid, v32);
		} else if (sub == 8) {
			aiacc_cq_doorbell(core, qid, v32);
		}
		return;
	}

	/*
	 * While a soft reset is in progress the device is not accepting
	 * configuration. Writes are dropped rather than silently applied and
	 * then partially undone when the reset completes.
	 */
	if (core->status & AIACC_STS_RST_ACTIVE) {
		return;
	}

	aiacc_reg_lookup(core, off, &ri);

	if (ri.width == 0 || ri.access == AIACC_ACC_RO) {
		return;                                     /* A4 */
	}
	if (!aiacc_reg_size_ok(&ri, offset, size)) {
		return;                                     /* A2 */
	}

	/*
	 * Rule A6: once FATAL is latched the only writes that land are
	 * CTRL.RST, ERR_STATUS (so the driver can clear what it has read) and
	 * INT_ACK (so it can stop an INTx line screaming).
	 */
	if (core->status & AIACC_STS_FATAL) {
		switch (ri.base) {
		case AIACC_REG_CTRL:
			if (v32 & AIACC_CTRL_RST) {
				aiacc_core_reset(core, AIACC_RESET_SOFT);
			}
			return;
		case AIACC_REG_ERR_STATUS:
			core->err_status &= ~v32;
			return;
		case AIACC_REG_INT_ACK:
			core->int_status &= ~v32;
			aiacc_int_update(core);
			return;
		default:
			return;
		}
	}

	if (ri.qid != AIACC_QID_NONE) {
		aiacc_write_queue(core, &ri, size, value);
		return;
	}

	switch (ri.base) {
	case AIACC_REG_CTRL:
		aiacc_write_ctrl(core, v32);
		break;

	case AIACC_REG_WATCHDOG:
		/* cfg-locked to CTRL.EN (§4.2). */
		if (core->ctrl & AIACC_CTRL_EN) {
			aiacc_err(core, AIACC_ERR_QUEUE_STATE, AIACC_QID_NONE);
			break;
		}
		core->watchdog = v32;
		break;

	case AIACC_REG_INT_MASK:
		core->int_mask = v32;
		aiacc_int_update(core);
		break;

	case AIACC_REG_INT_ACK:
		core->int_status &= ~v32;
		aiacc_int_update(core);
		break;

	case AIACC_REG_INT_FORCE:
		aiacc_core_raise_irq(core, v32);
		break;

	case AIACC_REG_VEC_MAP:
		core->vec_map = v32;
		break;

	case AIACC_REG_IRQ_COAL:
		core->irq_coal = v32 & AIACC_IRQ_COAL_WRITE_MASK;
		break;

	case AIACC_REG_ERR_STATUS:
		core->err_status &= ~v32;
		break;

	case AIACC_REG_ERR_MASK:
		core->err_mask = v32 & AIACC_ERR_ALL;
		break;

	case AIACC_REG_ERR_INJECT:
		if (((v32 >> AIACC_ERR_INJECT_KEY_SHIFT) &
		     AIACC_ERR_INJECT_KEY_MASK) != AIACC_ERR_INJECT_KEY) {
			break;      /* wrong key: ignored, per §4.4 */
		}
		core->inject_bit = v32 & AIACC_ERR_INJECT_BIT_MASK;
		core->inject_skip = (v32 >> AIACC_ERR_INJECT_SKIP_SHIFT) &
				    AIACC_ERR_INJECT_SKIP_MASK;
		core->inject_repeat = (v32 & AIACC_ERR_INJECT_REPEAT) != 0;
		core->inject_armed = true;
		break;

	case AIACC_REG_STAT_CTRL:
		if ((v32 & 0xffff0000u) == AIACC_STAT_CTRL_KEY) {
			memset(core->stats, 0, sizeof(core->stats));
			memset(core->stat_shadow, 0, sizeof(core->stat_shadow));
		}
		break;

	default:
		break;
	}
}

/* ------------------------------------------------------------------ */
/* Power management - §10                                              */
/* ------------------------------------------------------------------ */

void aiacc_core_set_power_state(AiaccCore *core, uint8_t pstate)
{
	if (pstate != AIACC_PSTATE_D0 && pstate != AIACC_PSTATE_D3HOT) {
		return;     /* D1/D2 are not implemented */
	}
	if (pstate == core->pstate) {
		return;
	}

	if (pstate == AIACC_PSTATE_D3HOT) {
		/*
		 * §10.2: entering D3hot with work in flight is a driver bug.
		 * Real hardware would corrupt something quietly; we remember
		 * it and go fatal on the next D0 return so the bug is loud.
		 */
		if (aiacc_status_read(core) & AIACC_STS_BUSY) {
			core->d3_entered_busy = true;
		}

		aiacc_cancel_pending(core);
		core->pstate = AIACC_PSTATE_D3HOT;
		core->stats[AIACC_STAT_D3_ENTRIES]++;

		/* Latched now, delivered when the driver returns to D0. */
		core->int_status |= AIACC_INT_PM;
		core->int_delivered = 0;
		if (core->intx_level) {
			core->intx_level = false;
			if (core->ops->set_intx) {
				core->ops->set_intx(core->opaque, 0);
			}
		}
		return;
	}

	core->pstate = AIACC_PSTATE_D0;

	if (core->cfg.pm_lossy) {
		/*
		 * §10.3 with pm-lossy=on: register state is gone, including
		 * queue bases and sizes. No_Soft_Reset reads 0 so the PCI core
		 * and the driver both know to reprogram everything.
		 */
		aiacc_reset_state(core, AIACC_RESET_LOSSY);
	}

	core->int_status |= AIACC_INT_PM;

	if (core->d3_entered_busy) {
		core->d3_entered_busy = false;
		aiacc_err(core, AIACC_ERR_INTERNAL, AIACC_QID_NONE);
	}

	aiacc_int_update(core);
}

/* ------------------------------------------------------------------ */
/* Construction                                                        */
/* ------------------------------------------------------------------ */

void aiacc_core_config_defaults(AiaccCoreConfig *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->num_queues = AIACC_CAP_DEFAULT_NUMQ + 1u;      /* 4 */
	cfg->msix_vectors = AIACC_MSIX_VECTORS;             /* 8 */
	cfg->max_queue_entries = AIACC_CAP_DEFAULT_MQES + 1u; /* 1024 */
	cfg->dma_latency_us = 0;
	cfg->serial = 0;
	cfg->build_id = 0xa1acc0de00010000ull;
	cfg->pm_lossy = false;
	cfg->strict_default = false;
	cfg->no_flr = false;
	cfg->reset_latency_us = 0;
	cfg->enable_latency_us = 0;
}

static uint64_t aiacc_build_cap(const AiaccCoreConfig *cfg)
{
	uint64_t cap = 0;

	cap |= (uint64_t)(cfg->max_queue_entries - 1u) << AIACC_CAP_MQES_SHIFT;
	cap |= (uint64_t)(cfg->num_queues - 1u) << AIACC_CAP_NUMQ_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_DSTRD << AIACC_CAP_DSTRD_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_SQES << AIACC_CAP_SQES_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_CQES << AIACC_CAP_CQES_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_OPSET << AIACC_CAP_OPSET_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_TO << AIACC_CAP_TO_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_MPSMIN << AIACC_CAP_MPSMIN_SHIFT;
	cap |= (uint64_t)AIACC_CAP_DEFAULT_MPSMAX << AIACC_CAP_MPSMAX_SHIFT;
	cap |= AIACC_CAP_DMA64 | AIACC_CAP_INTX | AIACC_CAP_COAL;
	if (!cfg->no_flr) {
		cap |= AIACC_CAP_FLR;
	}
	return cap;
}

const char *aiacc_core_init(AiaccCore *core, const AiaccCoreConfig *cfg,
			    const AiaccCoreOps *ops, void *opaque)
{
	uint32_t timeout_us;

	memset(core, 0, sizeof(*core));
	core->ops = ops;
	core->opaque = opaque;
	core->cfg = *cfg;

	if (cfg->num_queues < 1 || cfg->num_queues > AIACC_MAX_QUEUES) {
		return "num-queues must be between 1 and 16";
	}
	if (cfg->msix_vectors < 1 || cfg->msix_vectors > 16) {
		return "msix-vectors must be between 1 and 16 "
		       "(VEC_MAP addresses at most 16)";
	}
	if (!aiacc_is_power_of_two(cfg->max_queue_entries) ||
	    cfg->max_queue_entries < AIACC_Q_SIZE_MIN ||
	    cfg->max_queue_entries > 65536u) {
		return "max-queue-entries must be a power of two in [16, 65536]";
	}

	core->cap = aiacc_build_cap(&core->cfg);

	/*
	 * A modelled admin latency longer than the timeout the device itself
	 * advertises would make every conforming driver fail. Catch it at
	 * construction rather than in the guest.
	 */
	timeout_us = AIACC_CAP_TIMEOUT_MS(core->cap) * 1000u;
	if (cfg->reset_latency_us >= timeout_us ||
	    cfg->enable_latency_us >= timeout_us) {
		return "reset-latency-us / enable-latency-us must be less than "
		       "CAP.TO (500 ms)";
	}

	core->scratch_size = AIACC_BAR4_SIZE;
	core->scratch = calloc(1, core->scratch_size);
	if (!core->scratch) {
		return "out of memory allocating the scratchpad";
	}
	core->scratch_owned = true;

	core->pstate = AIACC_PSTATE_D0;
	aiacc_core_reset(core, AIACC_RESET_FULL);
	return NULL;
}

void aiacc_core_attach_scratch(AiaccCore *core, uint8_t *ptr, size_t size)
{
	if (core->scratch_owned) {
		free(core->scratch);
	}
	core->scratch = ptr;
	core->scratch_size = size;
	core->scratch_owned = false;
}

void aiacc_core_cleanup(AiaccCore *core)
{
	if (core->scratch_owned) {
		free(core->scratch);
	}
	core->scratch = NULL;
	core->scratch_size = 0;
	core->scratch_owned = false;
}
