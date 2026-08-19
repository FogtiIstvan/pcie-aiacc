/*
 * AIACC - synthetic PCIe fixed-point vector accelerator
 *
 * Copyright (c) 2026 Istvan Fogti
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This is the QEMU adaptor. It owns everything that needs QEMU - the QOM type,
 * PCI configuration space, the three BARs, MSI-X, the virtual timer and
 * migration state - and nothing else. All register semantics live in
 * aiacc_core.c, which does not include a single QEMU header and is unit-tested
 * natively by test/host/.
 *
 * Specification: docs/aiacc-spec-v1.0.md
 * Phase 2 scope: MMIO, reset, interrupts, power management. The descriptor
 * engine (spec §6, §7) arrives in phase 4.
 *
 * Tested against QEMU 9.1/9.2. See qemu/README.md for the four API points that
 * are version-sensitive.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qapi/error.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msix.h"
#include "hw/pci/pcie.h"
#include "hw/pci/pcie_aer.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"

#include "aiacc_core.h"

#define TYPE_AIACC "aiacc"
OBJECT_DECLARE_SIMPLE_TYPE(AiaccState, AIACC)

/*
 * PCI base class 0x12, "Processing Accelerators", subclass 0. QEMU's
 * pci_ids.h has no name for it - upstreaming this device would add one, along
 * with the 0x1ace device id in docs/specs/pci-ids.rst.
 */
#ifndef PCI_CLASS_PROCESSING_ACCELERATOR
#define PCI_CLASS_PROCESSING_ACCELERATOR 0x1200
#endif

/*
 * Capability layout in configuration space. Chosen by hand so the map is
 * stable and greppable rather than whatever the allocator happens to pick.
 *
 *   0x40  Power Management        8 bytes
 *   0x60  MSI-X                  12 bytes
 *   0x70  PCI Express            60 bytes (v2)
 *   0x100 Advanced Error Reporting (extended)
 *   0x148 Device Serial Number    (extended)
 */
#define AIACC_PM_CAP_OFFSET     0x40
#define AIACC_MSIX_CAP_OFFSET   0x60
#define AIACC_EXP_CAP_OFFSET    0x70
#define AIACC_AER_CAP_OFFSET    0x100
#define AIACC_DSN_CAP_OFFSET    0x148

struct AiaccState {
    PCIDevice parent_obj;

    MemoryRegion bar0;      /* register file      */
    MemoryRegion bar2;      /* MSI-X table + PBA  */
    MemoryRegion bar4;      /* scratchpad SRAM    */

    QEMUTimer *admin_timer;

    AiaccCore core;
    uint8_t pm_cap_off;

    /* Device properties, spec §14 plus two model-only latencies. */
    uint32_t num_queues;
    uint32_t msix_vectors;
    uint32_t max_queue_entries;
    uint32_t dma_latency_us;
    uint32_t reset_latency_us;
    uint32_t enable_latency_us;
    uint64_t serial;
    bool pm_lossy;
    bool strict_default;
    bool no_flr;
};

/* ------------------------------------------------------------------ */
/* Core callbacks                                                      */
/* ------------------------------------------------------------------ */

static void aiacc_op_msix_notify(void *opaque, unsigned vector)
{
    msix_notify(PCI_DEVICE(opaque), vector);
}

static bool aiacc_op_msix_enabled(void *opaque)
{
    return msix_enabled(PCI_DEVICE(opaque));
}

static void aiacc_op_set_intx(void *opaque, int level)
{
    pci_set_irq(PCI_DEVICE(opaque), level);
}

static int64_t aiacc_op_get_ns(void *opaque)
{
    (void)opaque;
    return qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

static void aiacc_op_mod_timer(void *opaque, int64_t delay_ns)
{
    AiaccState *s = AIACC(opaque);

    if (delay_ns == 0) {
        timer_del(s->admin_timer);
        return;
    }
    timer_mod(s->admin_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_ns);
}

static const AiaccCoreOps aiacc_core_ops = {
    .msix_notify  = aiacc_op_msix_notify,
    .msix_enabled = aiacc_op_msix_enabled,
    .set_intx     = aiacc_op_set_intx,
    .get_ns       = aiacc_op_get_ns,
    .mod_timer    = aiacc_op_mod_timer,
};

static void aiacc_admin_timer_cb(void *opaque)
{
    aiacc_core_timer(&AIACC(opaque)->core);
}

/* ------------------------------------------------------------------ */
/* BAR0 MMIO                                                           */
/* ------------------------------------------------------------------ */

static uint64_t aiacc_bar0_read(void *opaque, hwaddr addr, unsigned size)
{
    return aiacc_core_read(&AIACC(opaque)->core, addr, size);
}

static void aiacc_bar0_write(void *opaque, hwaddr addr, uint64_t val,
                             unsigned size)
{
    aiacc_core_write(&AIACC(opaque)->core, addr, size, val);
}

/*
 * .valid deliberately accepts 1..8 bytes, aligned or not.
 *
 * The obvious thing is to declare min_access_size = 4 and let QEMU's memory
 * subsystem reject everything else. That would be wrong for this project:
 * spec rule A2 says a malformed access is *dropped* and reads back all ones,
 * and the whole point is that the driver and its tests can observe that
 * behaviour. If QEMU filtered the access first, an 8-byte read of a 32-bit
 * register would be silently split into two 4-byte reads and rule A2 would be
 * untestable from the guest.
 */
static const MemoryRegionOps aiacc_bar0_ops = {
    .read = aiacc_bar0_read,
    .write = aiacc_bar0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
    .impl = {
        .min_access_size = 1,
        .max_access_size = 8,
        .unaligned = true,
    },
};

/* ------------------------------------------------------------------ */
/* Configuration space                                                 */
/* ------------------------------------------------------------------ */

static void aiacc_config_write(PCIDevice *pdev, uint32_t addr, uint32_t val,
                               int len)
{
    AiaccState *s = AIACC(pdev);
    uint8_t old_pstate = s->core.pstate;
    uint8_t new_pstate;

    pci_default_write_config(pdev, addr, val, len);
    pcie_cap_flr_write_config(pdev, addr, val, len);
    pcie_aer_write_config(pdev, addr, val, len);

    if (!s->pm_cap_off) {
        return;
    }

    new_pstate = pci_get_word(pdev->config + s->pm_cap_off + PCI_PM_CTRL) &
                 PCI_PM_CTRL_STATE_MASK;
    if (new_pstate != old_pstate) {
        aiacc_core_set_power_state(&s->core, new_pstate);
    }
}

/* ------------------------------------------------------------------ */
/* Reset                                                               */
/* ------------------------------------------------------------------ */

/*
 * Both machine reset and FLR land here. §8.1 says an FLR is a fundamental
 * reset: every register goes back to its reset value, statistics are zeroed,
 * MSI-X is cleared and disabled, and the scratchpad becomes undefined.
 *
 * QEMU >= 9.1. On 9.0 the hold phase takes only (Object *); on 8.x use
 *   dc->reset = aiacc_legacy_reset;
 * with a DeviceState* argument. See qemu/README.md.
 */
static void aiacc_reset_hold(Object *obj, ResetType type)
{
    AiaccState *s = AIACC(obj);

    (void)type;
    aiacc_core_reset(&s->core, AIACC_RESET_FULL);
    msix_reset(PCI_DEVICE(obj));
}

/* ------------------------------------------------------------------ */
/* Realize / unrealize                                                 */
/* ------------------------------------------------------------------ */

static void aiacc_realize(PCIDevice *pdev, Error **errp)
{
    AiaccState *s = AIACC(pdev);
    AiaccCoreConfig cfg;
    const char *err;
    Error *local_err = NULL;
    uint8_t *cfg_space = pdev->config;
    int pm_off;

    aiacc_core_config_defaults(&cfg);
    cfg.num_queues        = s->num_queues;
    cfg.msix_vectors      = s->msix_vectors;
    cfg.max_queue_entries = s->max_queue_entries;
    cfg.dma_latency_us    = s->dma_latency_us;
    cfg.reset_latency_us  = s->reset_latency_us;
    cfg.enable_latency_us = s->enable_latency_us;
    cfg.serial            = s->serial;
    cfg.pm_lossy          = s->pm_lossy;
    cfg.strict_default    = s->strict_default;
    cfg.no_flr            = s->no_flr;

    err = aiacc_core_init(&s->core, &cfg, &aiacc_core_ops, s);
    if (err) {
        error_setg(errp, "aiacc: %s", err);
        return;
    }

    s->admin_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, aiacc_admin_timer_cb, s);

    /* §2.1: INTA is the legacy fallback. MSI is deliberately not offered. */
    pci_config_set_interrupt_pin(cfg_space, 1);
    pci_set_word(cfg_space + PCI_SUBSYSTEM_VENDOR_ID, AIACC_SUBSYS_VENDOR_ID);
    pci_set_word(cfg_space + PCI_SUBSYSTEM_ID, AIACC_SUBSYS_ID);

    /* --- BAR0: register file, 64-bit, non-prefetchable --- */
    memory_region_init_io(&s->bar0, OBJECT(s), &aiacc_bar0_ops, s,
                          "aiacc-regs", AIACC_BAR0_SIZE);
    pci_register_bar(pdev, AIACC_BAR_REGS,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &s->bar0);

    /* --- BAR2: MSI-X table and PBA, its own BIR (§2.2, appendix B item 4) --- */
    memory_region_init(&s->bar2, OBJECT(s), "aiacc-msix", AIACC_BAR2_SIZE);
    pci_register_bar(pdev, AIACC_BAR_MSIX,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64,
                     &s->bar2);

    if (msix_init(pdev, s->msix_vectors,
                  &s->bar2, AIACC_BAR_MSIX, AIACC_MSIX_TABLE_OFFSET,
                  &s->bar2, AIACC_BAR_MSIX, AIACC_MSIX_PBA_OFFSET,
                  AIACC_MSIX_CAP_OFFSET, errp) < 0) {
        goto fail;
    }

    /*
     * --- BAR4: scratchpad SRAM, prefetchable ---
     *
     * Real RAM rather than an io region, so the guest can map it
     * write-combining (§9) and so migration picks the contents up without any
     * work from us. The core adopts QEMU's buffer and stops owning its own.
     */
    memory_region_init_ram(&s->bar4, OBJECT(s), "aiacc-scratch",
                           AIACC_BAR4_SIZE, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        goto fail_msix;
    }
    aiacc_core_attach_scratch(&s->core,
                              memory_region_get_ram_ptr(&s->bar4),
                              AIACC_BAR4_SIZE);
    pci_register_bar(pdev, AIACC_BAR_SCRATCH,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_TYPE_64 |
                     PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->bar4);

    /* --- Power Management capability (§2.2, §10) --- */
    pm_off = pci_pm_init(pdev, AIACC_PM_CAP_OFFSET, errp);
    if (pm_off < 0) {
        goto fail_msix;
    }
    s->pm_cap_off = pm_off;
    /*
     * §10.3: No_Soft_Reset advertises whether D3hot->D0 preserves register
     * state. pm-lossy=on means it does not, and the PCI core will then
     * re-initialise the device on resume - which is exactly the second code
     * path the driver's runtime_resume() has to get right.
     */
    if (!s->pm_lossy) {
        pci_word_test_and_set_mask(cfg_space + pm_off + PCI_PM_CTRL,
                                   PCI_PM_CTRL_NO_SOFT_RESET);
    }

    /* --- PCI Express capability, endpoint, with FLR (§2.2, §8.1) --- */
    if (pcie_endpoint_cap_init(pdev, AIACC_EXP_CAP_OFFSET) < 0) {
        error_setg(errp, "aiacc: failed to initialise the PCIe capability");
        goto fail_msix;
    }
    if (!s->no_flr) {
        pcie_cap_flr_init(pdev);
    }

    /* --- AER, so the driver has an err_handler worth registering --- */
    if (pcie_aer_init(pdev, PCI_ERR_VER, AIACC_AER_CAP_OFFSET,
                      PCI_ERR_SIZEOF, errp) < 0) {
        goto fail_msix;
    }

    /* --- Device Serial Number, surfaced in sysfs by the driver --- */
    pcie_dev_ser_num_init(pdev, AIACC_DSN_CAP_OFFSET, s->serial);

    return;

fail_msix:
    msix_uninit(pdev, &s->bar2, &s->bar2);
fail:
    timer_free(s->admin_timer);
    s->admin_timer = NULL;
    aiacc_core_cleanup(&s->core);
}

static void aiacc_exit(PCIDevice *pdev)
{
    AiaccState *s = AIACC(pdev);

    pcie_aer_exit(pdev);
    msix_uninit(pdev, &s->bar2, &s->bar2);
    if (s->admin_timer) {
        timer_free(s->admin_timer);
        s->admin_timer = NULL;
    }
    aiacc_core_cleanup(&s->core);
}

/* ------------------------------------------------------------------ */
/* Migration                                                           */
/* ------------------------------------------------------------------ */

static const VMStateDescription vmstate_aiacc_queue = {
    .name = "aiacc/queue",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(sq_base, AiaccQueue),
        VMSTATE_UINT64(cq_base, AiaccQueue),
        VMSTATE_UINT32(sq_size, AiaccQueue),
        VMSTATE_UINT32(cq_size, AiaccQueue),
        VMSTATE_UINT32(ctrl, AiaccQueue),
        VMSTATE_UINT32(status, AiaccQueue),
        VMSTATE_UINT32(iv, AiaccQueue),
        VMSTATE_UINT32(sq_head, AiaccQueue),
        VMSTATE_UINT32(sq_tail, AiaccQueue),
        VMSTATE_UINT32(cq_tail, AiaccQueue),
        VMSTATE_UINT32(cq_head, AiaccQueue),
        VMSTATE_UINT32(inflight, AiaccQueue),
        VMSTATE_UINT8(phase, AiaccQueue),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_aiacc_core = {
    .name = "aiacc/core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, AiaccCore),
        VMSTATE_UINT32(status, AiaccCore),
        VMSTATE_UINT32(watchdog, AiaccCore),
        VMSTATE_UINT32(int_status, AiaccCore),
        VMSTATE_UINT32(int_mask, AiaccCore),
        VMSTATE_UINT32(int_delivered, AiaccCore),
        VMSTATE_UINT32(vec_map, AiaccCore),
        VMSTATE_UINT32(irq_coal, AiaccCore),
        VMSTATE_UINT32(err_status, AiaccCore),
        VMSTATE_UINT32(err_mask, AiaccCore),
        VMSTATE_UINT32(err_info, AiaccCore),
        VMSTATE_UINT32(err_cid, AiaccCore),
        VMSTATE_UINT64(err_addr, AiaccCore),
        VMSTATE_BOOL(inject_armed, AiaccCore),
        VMSTATE_BOOL(inject_repeat, AiaccCore),
        VMSTATE_UINT8(inject_bit, AiaccCore),
        VMSTATE_UINT8(inject_skip, AiaccCore),
        VMSTATE_UINT64_ARRAY(stats, AiaccCore, AIACC_STAT_COUNT),
        VMSTATE_UINT32_ARRAY(stat_shadow, AiaccCore, AIACC_STAT_COUNT),
        VMSTATE_STRUCT_ARRAY(q, AiaccCore, AIACC_MAX_QUEUES, 1,
                             vmstate_aiacc_queue, AiaccQueue),
        VMSTATE_UINT8(pstate, AiaccCore),
        VMSTATE_BOOL(d3_entered_busy, AiaccCore),
        VMSTATE_INT32(pending, AiaccCore),
        VMSTATE_BOOL(intx_level, AiaccCore),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_aiacc = {
    .name = TYPE_AIACC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, AiaccState),
        VMSTATE_MSIX(parent_obj, AiaccState),
        VMSTATE_STRUCT(core, AiaccState, 1, vmstate_aiacc_core, AiaccCore),
        VMSTATE_TIMER_PTR(admin_timer, AiaccState),
        VMSTATE_END_OF_LIST()
    }
};

/* ------------------------------------------------------------------ */
/* QOM                                                                 */
/* ------------------------------------------------------------------ */

static Property aiacc_properties[] = {
    DEFINE_PROP_UINT32("num-queues", AiaccState, num_queues, 4),
    DEFINE_PROP_UINT32("msix-vectors", AiaccState, msix_vectors,
                       AIACC_MSIX_VECTORS),
    DEFINE_PROP_UINT32("max-queue-entries", AiaccState, max_queue_entries,
                       1024),
    DEFINE_PROP_UINT32("dma-latency-us", AiaccState, dma_latency_us, 0),
    DEFINE_PROP_UINT32("reset-latency-us", AiaccState, reset_latency_us, 0),
    DEFINE_PROP_UINT32("enable-latency-us", AiaccState, enable_latency_us, 0),
    DEFINE_PROP_UINT64("serial", AiaccState, serial, 0),
    DEFINE_PROP_BOOL("pm-lossy", AiaccState, pm_lossy, false),
    DEFINE_PROP_BOOL("strict-default", AiaccState, strict_default, false),
    DEFINE_PROP_BOOL("no-flr", AiaccState, no_flr, false),
    DEFINE_PROP_END_OF_LIST(),
};

static void aiacc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    (void)data;

    k->realize = aiacc_realize;
    k->exit = aiacc_exit;
    k->config_write = aiacc_config_write;
    k->vendor_id = AIACC_VENDOR_ID;
    k->device_id = AIACC_DEVICE_ID;
    k->revision = AIACC_REVISION_ID;
    k->class_id = PCI_CLASS_PROCESSING_ACCELERATOR;

    dc->desc = "AIACC fixed-point vector accelerator";
    dc->vmsd = &vmstate_aiacc;
    device_class_set_props(dc, aiacc_properties);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);

    rc->phases.hold = aiacc_reset_hold;
}

static const TypeInfo aiacc_info = {
    .name          = TYPE_AIACC,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(AiaccState),
    .class_init    = aiacc_class_init,
    .interfaces    = (InterfaceInfo[]) {
        { INTERFACE_PCIE_DEVICE },
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void aiacc_register_types(void)
{
    type_register_static(&aiacc_info);
}

type_init(aiacc_register_types)
