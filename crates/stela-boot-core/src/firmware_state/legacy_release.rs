// SPDX-License-Identifier: GPL-2.0-only
// Copyright © 2006-2015 Intel Corporation.
// Copyright (C) 2007-2010 Advanced Micro Devices, Inc.
// Disable sequences adapted from Linux drivers/iommu/intel/{iommu.c,dmar.c,
// irq_remapping.c} (iommu_disable_protect_mem_regions, iommu_disable_translation,
// dmar_disable_qi, iommu_disable_irq_remapping) at commit
// a804c5742bff224d4cb4d25dd383554d598be32b, and drivers/iommu/amd/init.c
// (iommu_disable) at commit cc9de5d4b5ab6459f5774946aa3195ad51236fa8. Source
// hashes and license terms: NOTICE
// and LICENSES/GPL-2.0-only.txt.
//! Historical register model for the pre-containment handoff tests.
use super::*;

pub(super) const CAP: usize = 0x08;
pub(super) const GCMD: usize = 0x18;
pub(super) const FECTL: usize = 0x38;
pub(super) const IQH: usize = 0x80;
pub(super) const IQT: usize = 0x88;
pub(super) const FAULT_MASK: u32 = 1 << 31;
pub(super) const CAP_PLMR: u64 = 1 << 5;
pub(super) const CAP_PHMR: u64 = 1 << 6;
pub(super) const IRTE_CACHE_DISABLE: u64 = 1 << 59;
/// Linux iommu_disable's order: command buffer, event interrupt and log,
/// GA log, PPR log, then translation itself.
pub(super) const AMD_DISABLE_ORDER: [u64; 8] = [
    COMMAND_BUFFER,
    EVENT_INTERRUPT,
    EVENT_LOG,
    GA_LOG,
    GA_INTERRUPT,
    PPR_LOG,
    PPR_INTERRUPT,
    IOMMU_ENABLE,
];
/// One unit's register window and a monotonic deadline clock.
///
/// # Safety
/// Accesses reach the unit's registers with their real effects, uncached, in
/// program order. They stay within the unit's first 4 KiB (VT-d, through
/// IQT) or 16 KiB (AMD-Vi, through the status register).
pub(super) unsafe trait Window {
    fn read32(&self, offset: usize) -> u32;
    fn read64(&self, offset: usize) -> u64;
    fn write32(&self, offset: usize, value: u32);
    fn write64(&self, offset: usize, value: u64);
    /// True once the operation's deadline has passed.
    fn expired(&self, start: u64) -> bool;
    fn now(&self) -> u64;
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(super) enum Failure {
    /// The named feature still reported on after the deadline.
    Timeout(&'static str),
}

/// Read the unit's state without changing it.
pub(super) fn inspect(kind: Kind, window: &impl Window) -> Found {
    inspect_registers(
        kind,
        |offset| window.read32(offset),
        |offset| window.read64(offset),
    )
}

/// Turn off every feature `inspect` found on. Host devices then DMA
/// untranslated and unprotected.
///
/// # Safety
/// Runs after ExitBootServices, before Stela's drivers start DMA or firmware
/// memory is reused, with no other CPU or firmware owner of the unit. Devices
/// may still be bus masters; their DMA then reaches memory untranslated.
pub(super) unsafe fn release(kind: Kind, window: &impl Window) -> Result<Found, Failure> {
    let found = inspect(kind, window);
    match found {
        Found::Vtd { status, protected } => release_vtd(window, status, protected)?,
        Found::AmdVi { control } => release_amd(window, control)?,
        Found::Inactive | Found::Unreadable => {}
    }
    Ok(found)
}

fn wait(
    window: &impl Window,
    feature: &'static str,
    done: impl Fn() -> bool,
) -> Result<(), Failure> {
    let start = window.now();
    while !done() {
        if window.expired(start) {
            return Err(Failure::Timeout(feature));
        }
        core::hint::spin_loop();
    }
    Ok(())
}

fn release_vtd(window: &impl Window, status: u32, protected: u32) -> Result<(), Failure> {
    // Fault events would reach a firmware handler that no longer exists.
    window.write32(FECTL, FAULT_MASK);
    if protected & (PROTECT_ENABLE | PROTECT_STATUS) != 0
        && window.read64(CAP) & (CAP_PLMR | CAP_PHMR) != 0
    {
        window.write32(PMEN, protected & !PROTECT_ENABLE);
        wait(window, "protected memory regions", || {
            window.read32(PMEN) & PROTECT_STATUS == 0
        })?;
    }
    // GCMD takes the persistent enables; the one-shot commands stay clear.
    let mut command = status & (TRANSLATION | QUEUED_INVALIDATION | INTERRUPT_REMAP);
    for (bit, feature) in [
        (TRANSLATION, "DMA translation"),
        (INTERRUPT_REMAP, "interrupt remapping"),
        (QUEUED_INVALIDATION, "queued invalidation"),
    ] {
        if command & bit == 0 {
            continue;
        }
        if bit == QUEUED_INVALIDATION {
            // Firmware may have submitted descriptors before ExitBootServices.
            // Keep the queue enabled until readable pointers prove it empty.
            wait(window, "queued invalidation drain", || {
                let head = window.read64(IQH);
                head != u64::MAX && head == window.read64(IQT)
            })?;
        }
        command &= !bit;
        window.write32(GCMD, command);
        wait(window, feature, || window.read32(GSTS) & bit == 0)?;
    }
    Ok(())
}

fn release_amd(window: &impl Window, control: u64) -> Result<(), Failure> {
    let mut control = control;
    for bit in AMD_DISABLE_ORDER {
        if control & bit != 0 {
            control &= !bit;
            window.write64(CONTROL, control);
        }
    }
    if control & IRTE_CACHE_DISABLE != 0 {
        control &= !IRTE_CACHE_DISABLE;
        window.write64(CONTROL, control);
    }
    wait(window, "AMD-Vi translation", || {
        window.read64(CONTROL) & AMD_ACTIVE == 0
    })?;
    wait(window, "AMD-Vi command and log engines", || {
        window.read64(STATUS) & AMD_RUNNING == 0
    })
}
