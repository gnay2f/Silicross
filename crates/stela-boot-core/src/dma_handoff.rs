//! Admission while firmware still owns the machine. ACPI describes routes and
//! reservations. Neither vendor backend can yet preserve those routes across
//! exit and prove containment and drain for every source on the platform.
use crate::{dmar, firmware_state::MAX_UNITS};
use alloc::vec::Vec;
use stela_driver_base::bus::dma::amd::ivrs::Ivrs;

/// There is no verified transition on either backend yet. Adding a producer
/// requires carrying the actual domain, drain and allocation owners past EBS.
#[derive(Debug)]
pub enum Ownership {}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Refusal {
    FirmwareMemory,
    Allocation,
    RootTable,
    MissingRemapper,
    AmbiguousRemapper,
    InvalidIvrs,
    InvalidDmar,
    AmdOwnershipUnproven,
    IntelOwnershipUnproven,
}

const HEADER: usize = 36;
const MAX_ENTRIES: usize = 256;
const MAX_TABLE_BYTES: usize = 64 * 1024;

fn checksum(bytes: &[u8]) -> bool {
    bytes.iter().fold(0u8, |sum, byte| sum.wrapping_add(*byte)) == 0
}

/// Copy published ACPI data through an extent-checked pre-exit reader. No
/// firmware pointer, register transport or device allocator crosses this API.
pub fn verify(
    rsdp: u64,
    read: impl Fn(u64, &mut [u8]) -> Result<(), Refusal>,
) -> Result<Ownership, Refusal> {
    let copy_table = |address, length| -> Result<Vec<u8>, Refusal> {
        let mut copy = Vec::new();
        copy.try_reserve_exact(length)
            .map_err(|_| Refusal::Allocation)?;
        copy.resize(length, 0);
        read(address, &mut copy)?;
        Ok(copy)
    };
    // Support the ACPI 2+ XSDT form only. A legacy root cannot open admission.
    let mut root = [0; HEADER];
    read(rsdp, &mut root)?;
    if &root[..8] != b"RSD PTR "
        || root[15] < 2
        || !checksum(&root[..20])
        || u32::from_le_bytes(root[20..24].try_into().unwrap()) != HEADER as u32
        || !checksum(&root)
    {
        return Err(Refusal::RootTable);
    }
    let xsdt = u64::from_le_bytes(root[24..32].try_into().unwrap());
    let table_length =
        |header: &[u8]| u32::from_le_bytes(header[4..8].try_into().unwrap()) as usize;
    let mut header = [0; HEADER];
    read(xsdt, &mut header)?;
    let length = table_length(&header);
    if &header[..4] != b"XSDT"
        || !(HEADER..=HEADER + 8 * MAX_ENTRIES).contains(&length)
        || !(length - HEADER).is_multiple_of(8)
    {
        return Err(Refusal::RootTable);
    }
    let directory = copy_table(xsdt, length)?;
    if directory[..HEADER] != header || !checksum(&directory) {
        return Err(Refusal::RootTable);
    }
    let mut unit_table = None;
    for entry in directory[HEADER..].chunks_exact(8) {
        let address = u64::from_le_bytes(entry.try_into().unwrap());
        read(address, &mut header)?;
        if !matches!(&header[..4], b"IVRS" | b"DMAR") {
            continue;
        }
        if unit_table.is_some() {
            return Err(Refusal::AmbiguousRemapper);
        }
        let length = table_length(&header);
        if !(HEADER..=MAX_TABLE_BYTES).contains(&length) {
            return Err(Refusal::FirmwareMemory);
        }
        let copy = copy_table(address, length)?;
        if copy[..HEADER] != header {
            return Err(Refusal::FirmwareMemory);
        }
        unit_table = Some(copy);
    }
    let table = unit_table.ok_or(Refusal::MissingRemapper)?;
    if &table[..4] == b"IVRS" {
        let ivrs = Ivrs::parse(&table, MAX_UNITS).map_err(|_| Refusal::InvalidIvrs)?;
        if ivrs.units().len() == 0 || !ivrs.skipped().is_empty() {
            return Err(Refusal::InvalidIvrs);
        }
        Err(Refusal::AmdOwnershipUnproven)
    } else {
        let dmar = dmar::parse(&table).map_err(|_| Refusal::InvalidDmar)?;
        if dmar.units.is_empty()
            || !dmar.skipped.is_empty()
            || !dmar.additional_structures.is_empty()
        {
            return Err(Refusal::InvalidDmar);
        }
        Err(Refusal::IntelOwnershipUnproven)
    }
}

/// The loader must either retain a verified owner or take its terminal
/// pre-exit refusal path. A failed verification cannot resume the caller.
pub fn require(
    verified: Result<Ownership, Refusal>,
    stop: impl FnOnce(Refusal) -> core::convert::Infallible,
) -> Ownership {
    match verified {
        Ok(owner) => owner,
        Err(reason) => match stop(reason) {},
    }
}

#[cfg(test)]
mod tests;
