/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * aiacc_core.h - AIACC register-file model, independent of QEMU
 *
 * Why this file exists
 * --------------------
 * Everything in §3 to §5, §8 and §10 of the specification is pure state
 * machine: given a register write, what changes. None of it needs QEMU. So it
 * lives here, in a translation unit that includes nothing but <stdint.h>,
 * <stdbool.h>, <string.h> and aiacc_regs.h.
 *
 * hw/misc/aiacc.c is then a thin adaptor: it builds the PCI config space,
 * registers three BARs, and forwards MMIO into aiacc_core_read()/write().
 * The four things the core cannot do for itself - deliver an interrupt, drive
 * INTx, ask what time it is, and arm a timer - arrive through AiaccCoreOps.
 *
 * The payoff is that test/host/ links the *shipping* core against a stub
 * implementation of AiaccCoreOps and drives the whole register file natively,
 * with no QEMU tree, no guest, and a sub-second test cycle. When phase 3's
 * driver later disagrees with the model about some corner of §4, the argument
 * can be settled by a unit test rather than by a boot.
 */

#ifndef AIACC_CORE_H
#define AIACC_CORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "aiacc_regs.h"

/* ------------------------------------------------------------------ */
/* Environment callbacks                                               */
/* ------------------------------------------------------------------ */

typedef struct AiaccCoreOps {
	/*
	 * Send one MSI-X message on @vector. Only called when msix_enabled()
	 * returned true.
	 */
	void (*msix_notify)(void *opaque, unsigned vector);

	/* True if MSI-X is enabled in config space (MSI-X Enable, not masked). */
	bool (*msix_enabled)(void *opaque);

	/* Drive the INTA# line. Only called when MSI-X is disabled. */
	void (*set_intx)(void *opaque, int level);

	/* Monotonic virtual clock, nanoseconds. */
	int64_t (*get_ns)(void *opaque);

	/*
	 * Arrange for aiacc_core_timer(core) to be called @delay_ns from now,
	 * replacing any previously armed deadline. @delay_ns == 0 means "cancel".
	 */
	void (*mod_timer)(void *opaque, int64_t delay_ns);

	/* Guest-programming-error log. printf format. May be NULL. */
	void (*log_guest_error)(void *opaque, const char *fmt, ...);
} AiaccCoreOps;

/* ------------------------------------------------------------------ */
/* Construction-time configuration (QEMU device properties, §14)       */
/* ------------------------------------------------------------------ */

typedef struct AiaccCoreConfig {
	uint32_t num_queues;         /* 1 .. AIACC_MAX_QUEUES        */
	uint32_t msix_vectors;       /* table size                   */
	uint32_t max_queue_entries;  /* power of two, >= 16          */
	uint32_t dma_latency_us;     /* artificial per-descriptor delay */
	uint64_t serial;             /* DSN capability contents      */
	uint64_t build_id;           /* BUILD_ID register            */
	bool     pm_lossy;           /* §10.3                        */
	bool     strict_default;     /* reset value of CTRL.STRICT   */
	bool     no_flr;             /* hide the FLR capability      */

	/*
	 * Model-only extensions, not in spec §14. They exist so the driver's
	 * poll-with-timeout loops are exercised against a device that does not
	 * complete admin operations instantaneously. Default 0 = immediate.
	 */
	uint32_t reset_latency_us;
	uint32_t enable_latency_us;
} AiaccCoreConfig;

void aiacc_core_config_defaults(AiaccCoreConfig *cfg);

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

typedef struct AiaccQueue {
	/* cfg-locked, survive CTRL.RST and per-queue reset (§8.2 item 5) */
	uint64_t sq_base;
	uint64_t cq_base;
	uint32_t sq_size;
	uint32_t cq_size;

	uint32_t ctrl;      /* Q_CTRL, persistent bits (RESET is transient) */
	uint32_t status;    /* Q_STATUS */
	uint32_t iv;        /* Q_IV */

	uint32_t sq_head;   /* device consumer index  */
	uint32_t sq_tail;   /* last accepted tail doorbell */
	uint32_t cq_tail;   /* device producer index  */
	uint32_t cq_head;   /* last accepted head doorbell */
	uint32_t inflight;
	uint8_t  phase;     /* device's current phase bit */
} AiaccQueue;

/* Deferred admin operations. At most one is outstanding at a time. */
enum {
	AIACC_PENDING_NONE = 0,
	AIACC_PENDING_RESET,
	AIACC_PENDING_ENABLE,
	AIACC_PENDING_QUIESCE,
};

typedef struct AiaccCore {
	const AiaccCoreOps *ops;
	void *opaque;
	AiaccCoreConfig cfg;

	/* Identity - constant after init. */
	uint64_t cap;

	/* Global block */
	uint32_t ctrl;
	uint32_t status;
	uint32_t watchdog;

	/* Interrupt block */
	uint32_t int_status;
	uint32_t int_mask;
	uint32_t int_delivered;   /* edge-detect shadow, §4.3 rule 2 */
	uint32_t vec_map;
	uint32_t irq_coal;

	/* Error block */
	uint32_t err_status;
	uint32_t err_mask;
	uint32_t err_info;
	uint32_t err_cid;
	uint64_t err_addr;

	/* Fault injection, armed by ERR_INJECT, consumed by the phase-4 engine */
	bool     inject_armed;
	bool     inject_repeat;
	uint8_t  inject_bit;
	uint8_t  inject_skip;

	/* Statistics */
	uint64_t stats[AIACC_STAT_COUNT];
	uint32_t stat_shadow[AIACC_STAT_COUNT];  /* §4.5 high-word latch */

	AiaccQueue q[AIACC_MAX_QUEUES];

	/* Scratchpad BAR4, so §9 persistence rules are testable. */
	uint8_t *scratch;
	size_t   scratch_size;
	bool     scratch_owned;   /* false once QEMU's RAM block is adopted */

	/* Power management */
	uint8_t pstate;              /* AIACC_PSTATE_* */
	bool    d3_entered_busy;     /* §10.2: fatal on the next D0 return */

	/* Deferred admin operation */
	int  pending;
	bool intx_level;
} AiaccCore;

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

/*
 * Validate @cfg and initialise @core. Returns NULL on success or a static
 * string describing the first invalid property. Allocates the scratchpad.
 */
const char *aiacc_core_init(AiaccCore *core, const AiaccCoreConfig *cfg,
			    const AiaccCoreOps *ops, void *opaque);
void aiacc_core_cleanup(AiaccCore *core);

/*
 * Adopt an externally owned scratchpad. QEMU wants BAR4 to be a real RAM
 * MemoryRegion so the guest can map it write-combining and so migration picks
 * it up for free; the core then stops owning its own buffer.
 */
void aiacc_core_attach_scratch(AiaccCore *core, uint8_t *ptr, size_t size);

typedef enum {
	AIACC_RESET_SOFT = 0,   /* §8.2 CTRL.RST: queue cfg and stats survive */
	AIACC_RESET_LOSSY,      /* §10.3 pm-lossy D3->D0: queue cfg lost,     */
				/*       statistics and scratchpad survive    */
	AIACC_RESET_FULL,       /* §8.1 FLR / cold reset: everything goes     */
} AiaccResetScope;

void aiacc_core_reset(AiaccCore *core, AiaccResetScope scope);

/* ------------------------------------------------------------------ */
/* MMIO                                                                */
/* ------------------------------------------------------------------ */

uint64_t aiacc_core_read(AiaccCore *core, uint64_t offset, unsigned size);
void aiacc_core_write(AiaccCore *core, uint64_t offset, unsigned size,
		      uint64_t value);

/* Called by the environment when the timer armed via ops->mod_timer fires. */
void aiacc_core_timer(AiaccCore *core);

/* ------------------------------------------------------------------ */
/* Power management hooks, driven from the PM capability write handler  */
/* ------------------------------------------------------------------ */

void aiacc_core_set_power_state(AiaccCore *core, uint8_t pstate);

/* ------------------------------------------------------------------ */
/* Services used by the phase-4 descriptor engine (and by the tests)    */
/* ------------------------------------------------------------------ */

/* Latch an error, capture first-failure data, escalate if fatal. */
void aiacc_core_raise_error(AiaccCore *core, uint32_t err_bit, uint32_t qid,
			    uint32_t desc_idx, uint16_t opcode, uint32_t cid,
			    uint64_t addr);

/* Set one or more INT_STATUS sources and re-evaluate delivery. */
void aiacc_core_raise_irq(AiaccCore *core, uint32_t sources);

/*
 * Per-descriptor fault-injection hook. Returns the ERR_STATUS bit mask to
 * inject for this descriptor, or 0. Consumes a one-shot arming.
 */
uint32_t aiacc_core_inject_take(AiaccCore *core);

static inline void aiacc_stat_add(AiaccCore *core, enum aiacc_stat_id id,
				  uint64_t delta)
{
	core->stats[id] += delta;
}

static inline bool aiacc_core_ready(const AiaccCore *core)
{
	return (core->status & AIACC_STS_RDY) != 0;
}

/* Number of queues this instance exposes. */
static inline uint32_t aiacc_core_nq(const AiaccCore *core)
{
	return core->cfg.num_queues;
}

#endif /* AIACC_CORE_H */
