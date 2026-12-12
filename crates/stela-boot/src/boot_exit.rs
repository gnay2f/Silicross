//! Leaving the firmware's boot services (`stela_boot_core::boot_exit`): the
//! final memory map's buffer, allocated before anything closes the
//! firmware's log, and the bounded retry, which never resets the PC. On a
//! final refusal the firmware's boot services still run: the boot stops
//! with the reason on the screen and in the firmware's variables
//! (`output::fatal`), which the next start copies into the USB's log.
use crate::{output, paging::PAGE};
use stela_boot_core::boot_exit::{self, Exited, Firmware, Map};
use uefi::{
    Status,
    boot::{self, AllocateType, MemoryType},
    mem::memory_map::{MemoryDescriptor, MemoryMapKey, MemoryMapMeta, MemoryMapRef},
};

/// Check before native preparation. Reading an ACPI table never authorizes
/// mapping the registers it names. Only firmware ACPI data is copied.
pub(crate) fn require_dma_ownership() -> stela_boot_core::dma_handoff::Ownership {
    use stela_boot_core::dma_handoff::{self, Refusal};
    use stela_boot_core::host_resources::smbios::{Span, grant};
    use uefi::{mem::memory_map::MemoryMap, table::cfg::ConfigTableEntry};

    let verify = || {
        let st = uefi::table::system_table_raw().ok_or(Refusal::RootTable)?;
        // SAFETY: the entry is still running under the live firmware table.
        let st = unsafe { st.as_ref() };
        if st.boot_services.is_null()
            || st.configuration_table.is_null()
            || !st.configuration_table.is_aligned()
            || st.number_of_configuration_table_entries > 4096
        {
            return Err(Refusal::RootTable);
        }
        let root = uefi::system::with_config_table(|entries| {
            let mut roots = entries
                .iter()
                .filter(|entry| entry.guid == ConfigTableEntry::ACPI2_GUID);
            let root = roots.next()?.address as u64;
            roots.next().is_none().then_some(root)
        })
        .ok_or(Refusal::RootTable)?;
        // Read once into bounded, aligned loader memory. A changing map or
        // insufficient buffer is a refusal before any table pointer is read.
        const WORDS: usize = 256 * 1024 / 8;
        let mut words = alloc::vec::Vec::<u64>::new();
        words
            .try_reserve_exact(WORDS)
            .map_err(|_| Refusal::Allocation)?;
        words.resize(WORDS, 0);
        // SAFETY: the byte view covers only the initialized, aligned Vec.
        let buffer =
            unsafe { core::slice::from_raw_parts_mut(words.as_mut_ptr().cast(), WORDS * 8) };
        let (status, raw) = read_map(buffer);
        if status != Status::SUCCESS || raw.version != MemoryDescriptor::VERSION {
            return Err(Refusal::FirmwareMemory);
        }
        let map = MemoryMapRef::new(
            buffer,
            MemoryMapMeta {
                map_size: raw.bytes,
                desc_size: raw.descriptor_bytes,
                map_key: MemoryMapKey::default(),
                desc_version: raw.version,
            },
        )
        .map_err(|_| Refusal::FirmwareMemory)?;
        if map.entries().len() > 4096 {
            return Err(Refusal::FirmwareMemory);
        }
        dma_handoff::verify(root, |address, destination| {
            let spans = map.entries().map(|entry| Span {
                start: entry.phys_start,
                pages: entry.page_count,
                // Reject all non-ACPI descriptors, including overlaps.
                kind: match entry.ty {
                    MemoryType::ACPI_RECLAIM | MemoryType::ACPI_NON_VOLATILE => entry.ty,
                    _ => MemoryType::RESERVED,
                },
                attributes: entry.att.bits(),
            });
            // Conservatively use the low canonical range even under LA57.
            grant(spans, address, destination.len(), 47).map_err(|_| Refusal::FirmwareMemory)?;
            // SAFETY: every source byte lies in the checked low, readable
            // ACPI RAM extent under the firmware identity map. Copy into
            // private loader memory without borrowing firmware-owned bytes.
            for (offset, byte) in destination.iter_mut().enumerate() {
                *byte = unsafe { (address as *const u8).add(offset).read_volatile() };
            }
            Ok(())
        })
    };
    dma_handoff::require(verify(), |reason| {
        use core::fmt::Write;
        if let Some(st) = uefi::table::system_table_raw() {
            // SAFETY: the system table is live here. Output is optional.
            let st = unsafe { st.as_ref() };
            if !st.boot_services.is_null() && !st.stdout.is_null() {
                uefi::system::with_stdout(|out| {
                    let _ = writeln!(out, "Stela refused native startup: DMA {reason:?}");
                });
            }
        }
        // The loader already owns a timer callback, open protocols and
        // firmware buffers. Retain the image and all of those owners.
        loop {
            // SAFETY: terminal BSP stop before EBS. No stack unwinding.
            unsafe { core::arch::asm!("cli", "hlt", options(nomem, nostack)) };
        }
    })
}

/// The final memory map's buffer: LOADER_DATA pages Stela keeps for the
/// rest of the boot.
pub(crate) struct Buffer(&'static mut [u8]);

impl Buffer {
    /// Size the buffer from the map now (`boot_exit::buffer_bytes`) and take
    /// it. Called while boot services run, before `output::leave_boot_services`
    /// closes the firmware's log and timer.
    pub(crate) fn allocate() -> Self {
        let (_, size) = read_map(&mut []);
        let pages = boot_exit::buffer_bytes(size.bytes, size.descriptor_bytes).div_ceil(PAGE);
        let memory = boot::allocate_pages(AllocateType::AnyPages, MemoryType::LOADER_DATA, pages)
            .unwrap_or_else(|error| {
                output::fatal(format_args!(
                    "the firmware has no {pages} pages for its final memory map: {:?}",
                    error.status()
                ))
            });
        // SAFETY: fresh LOADER_DATA pages, owned by this buffer alone and
        // never freed: the final map lives in them for the rest of the boot.
        Self(unsafe { core::slice::from_raw_parts_mut(memory.as_ptr(), pages * PAGE) })
    }
}

/// `GetMemoryMap` into `buffer`; with an empty one, the map's size alone.
fn read_map(buffer: &mut [u8]) -> (Status, Map) {
    let mut map = Map {
        bytes: buffer.len(),
        key: 0,
        descriptor_bytes: 0,
        version: 0,
    };
    let Some(system) = uefi::table::system_table_raw() else {
        return (Status::NOT_READY, map);
    };
    // SAFETY: the firmware's system table; every caller runs before a
    // successful exit, while its boot services table is live.
    let services = unsafe { system.as_ref().boot_services };
    if services.is_null() {
        return (Status::NOT_READY, map);
    }
    // SAFETY: as above; the buffer is this call's and `map.bytes` its length,
    // and page-aligned buffers suit the descriptors.
    let status = unsafe {
        ((*services).get_memory_map)(
            &mut map.bytes,
            buffer.as_mut_ptr().cast::<MemoryDescriptor>(),
            &mut map.key,
            &mut map.descriptor_bytes,
            &mut map.version,
        )
    };
    (status, map)
}

/// The firmware's boot services, called through its table: nothing may
/// allocate between a map and the exit that uses its key.
struct Services<'a> {
    _owner: &'a stela_boot_core::dma_handoff::Ownership,
}

impl Firmware for Services<'_> {
    fn memory_map(&mut self, buffer: &mut [u8]) -> Result<Map, Status> {
        match read_map(buffer) {
            (status, map) if status == Status::SUCCESS => Ok(map),
            (status, _) => Err(status),
        }
    }

    fn exit(&mut self, key: usize) -> Status {
        let Some(system) = uefi::table::system_table_raw() else {
            return Status::NOT_READY;
        };
        // SAFETY: as in `read_map`: no exit has succeeded yet.
        let services = unsafe { system.as_ref().boot_services };
        if services.is_null() {
            return Status::NOT_READY;
        }
        // SAFETY: as above; this image's handle and the key of the map read
        // just before.
        unsafe { ((*services).exit_boot_services)(boot::image_handle().as_ptr(), key) }
    }
}

/// End the firmware's boot services with `buffer`, trying again with a
/// fresh map when the firmware refuses (`boot_exit::exit`), and return the
/// final map. A final refusal stops the boot with its reason.
///
/// # Safety
///
/// As `uefi::boot::exit_boot_services`: no protocol, event or pool
/// allocation outlives the call, and the firmware's log and console are
/// closed (`output::leave_boot_services`).
pub(crate) unsafe fn exit(
    buffer: Buffer,
    dma: &stela_boot_core::dma_handoff::Ownership,
) -> MemoryMapRef<'static> {
    let Buffer(buffer) = buffer;
    let calling = output::now();
    let Exited { map, attempts } = boot_exit::exit(&mut Services { _owner: dma }, buffer)
        .unwrap_or_else(|refused| output::fatal(format_args!("{refused}")));
    let millis = output::millis_since(calling);
    let meta = MemoryMapMeta {
        map_size: map.bytes,
        desc_size: map.descriptor_bytes,
        map_key: MemoryMapKey::default(),
        desc_version: map.version,
    };
    let capacity = buffer.len() / map.descriptor_bytes;
    output::arguments(format_args!(
        "FIRMWARE boot services ended at try {attempts} of {} in {millis} ms, map {} of \
         {capacity} descriptors\n",
        boot_exit::ATTEMPTS,
        map.bytes / map.descriptor_bytes,
    ));
    // `boot_exit::exit` checked the sizes `new` checks, and the buffer is
    // page-aligned.
    MemoryMapRef::new(buffer, meta).unwrap_or_else(|error| {
        output::fatal(format_args!("the final memory map is unusable: {error}"))
    })
}
