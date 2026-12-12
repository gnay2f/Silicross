use core::{
    arch::x86_64::__cpuid,
    ffi::c_void,
    fmt::{self, Write},
    mem::{align_of, size_of},
    ptr::{self, NonNull},
    slice,
};
use uefi_raw::{
    Guid, Handle, Status,
    protocol::console::SimpleTextOutputProtocol,
    table::{
        boot::{BootServices, MemoryDescriptor, MemoryType},
        system::SystemTable,
    },
};

use crate::{Failure, Stage};

const BOOT_SERVICES_SIGNATURE: u64 = 0x5652_4553_544f_4f42;
pub(crate) const MAX_PCI_HANDLES: usize = 512;
pub(crate) const MEMORY_MAP_BYTES: usize = 64 * 1024;
const PAGE_BYTES: u64 = 4096;
const PHYSICAL_PAGE_LIMIT: u64 = u64::MAX / PAGE_BYTES + 1;
const MAX_MEMORY_DESCRIPTORS: usize = MEMORY_MAP_BYTES / size_of::<MemoryDescriptor>();
pub(crate) const MEMORY_POOL_BYTES: usize =
    MEMORY_MAP_BYTES + MAX_MEMORY_DESCRIPTORS * size_of::<PageRange>();

struct PageRange {
    start: u64,
    end: u64,
}

const _: () = {
    assert!(align_of::<MemoryDescriptor>() >= align_of::<PageRange>());
    assert!(MEMORY_MAP_BYTES.is_multiple_of(align_of::<PageRange>()));
};
pub(crate) const MEMORY_CATEGORIES: [&str; 17] = [
    "reserved",
    "loader code",
    "loader data",
    "boot code",
    "boot data",
    "runtime code",
    "runtime data",
    "conventional",
    "unusable",
    "ACPI reclaim",
    "ACPI NVS",
    "MMIO",
    "MMIO port space",
    "PAL code",
    "persistent",
    "unaccepted",
    "other",
];

pub(crate) struct Firmware {
    boot: NonNull<BootServices>,
    uefi_revision: u32,
    firmware_revision: u32,
}

pub(crate) struct Console(NonNull<SimpleTextOutputProtocol>);

pub(crate) struct MemorySummary {
    pub descriptors: usize,
    pub pages: [u64; MEMORY_CATEGORIES.len()],
}

impl Firmware {
    /// # Safety
    /// Non-null firmware pointers must address live firmware tables.
    pub unsafe fn from_entry(
        image: Handle,
        system: *const SystemTable,
    ) -> Result<(Self, Console), Status> {
        if image.is_null() || system.is_null() || !system.is_aligned() {
            return Err(Status::LOAD_ERROR);
        }
        // SAFETY: live system table supplied by the EFI entry contract.
        let system = unsafe { &*system };
        if system.header.signature != SystemTable::SIGNATURE
            || (system.header.size as usize) < size_of::<SystemTable>()
        {
            return Err(Status::LOAD_ERROR);
        }
        let boot = NonNull::new(system.boot_services).ok_or(Status::UNSUPPORTED)?;
        if !boot.as_ptr().is_aligned() {
            return Err(Status::LOAD_ERROR);
        }
        // SAFETY: boot table is live during application entry.
        let header = unsafe { (*boot.as_ptr()).header };
        if header.signature != BOOT_SERVICES_SIGNATURE
            || (header.size as usize) < size_of::<BootServices>()
        {
            return Err(Status::LOAD_ERROR);
        }
        let console = NonNull::new(system.stdout).ok_or(Status::UNSUPPORTED)?;
        if !console.as_ptr().is_aligned() {
            return Err(Status::LOAD_ERROR);
        }
        Ok((
            Self {
                boot,
                uefi_revision: system.header.revision.0,
                firmware_revision: system.firmware_revision,
            },
            Console(console),
        ))
    }

    pub fn report_cpu(&self, stage: &Stage<'_>) -> Result<(), Failure> {
        let leaf0 = __cpuid(0);
        let mut vendor = [0; 12];
        vendor[..4].copy_from_slice(&leaf0.ebx.to_le_bytes());
        vendor[4..8].copy_from_slice(&leaf0.edx.to_le_bytes());
        vendor[8..].copy_from_slice(&leaf0.ecx.to_le_bytes());
        let vendor = core::str::from_utf8(&vendor)
            .ok()
            .filter(|name| name.bytes().all(|byte| byte.is_ascii_graphic()))
            .unwrap_or("unknown");
        stage.line(format_args!(
            "CPU {vendor} | UEFI revision {:#x} | firmware revision {:#x}",
            self.uefi_revision, self.firmware_revision
        ))?;
        if leaf0.eax >= 1 {
            let leaf = __cpuid(1);
            let base_family = (leaf.eax >> 8) & 0xf;
            let mut family = base_family;
            let mut model = (leaf.eax >> 4) & 0xf;
            if base_family == 0xf {
                family += (leaf.eax >> 20) & 0xff;
            }
            if matches!(base_family, 6 | 0xf) {
                model |= (leaf.eax >> 12) & 0xf0;
            }
            stage.line(format_args!(
                "CPUID family {family:#x} model {model:#x} stepping {:#x} | SSE2 {} CX16 {}",
                leaf.eax & 0xf,
                leaf.edx & (1 << 26) != 0,
                leaf.ecx & (1 << 13) != 0
            ))?;
            stage.line(format_args!(
                "CPUID XSAVE {} OSXSAVE {} AVX {} | AVX execution untested",
                leaf.ecx & (1 << 26) != 0,
                leaf.ecx & (1 << 27) != 0,
                leaf.ecx & (1 << 28) != 0
            ))?;
        }
        let extended = __cpuid(0x8000_0000).eax;
        if extended >= 0x8000_0001 {
            let leaf = __cpuid(0x8000_0001);
            stage.line(format_args!(
                "CPUID long mode {} NX {} RDTSCP {}",
                leaf.edx & (1 << 29) != 0,
                leaf.edx & (1 << 20) != 0,
                leaf.edx & (1 << 27) != 0
            ))?;
        }
        if extended >= 0x8000_0008 {
            let widths = __cpuid(0x8000_0008).eax;
            stage.line(format_args!(
                "CPUID address widths: physical {} bits, linear {} bits",
                widths & 0xff,
                (widths >> 8) & 0xff
            ))?;
        }
        Ok(())
    }

    pub fn memory(&self) -> Result<MemorySummary, Failure> {
        let boot = self.boot.as_ptr();
        let mut buffer = ptr::null_mut();
        // SAFETY: live boot services; pointer output is writable.
        let status = unsafe {
            ((*boot).allocate_pool)(MemoryType::LOADER_DATA, MEMORY_POOL_BYTES, &mut buffer)
        };
        if !status.is_success() {
            return Err(Failure::error("D02", "memory map allocation", status));
        }
        let buffer = NonNull::new(buffer).ok_or(Failure::error(
            "D02",
            "firmware returned a null pool",
            Status::DEVICE_ERROR,
        ))?;
        let result = self.read_memory(buffer);
        // SAFETY: original successful pool allocation, still in boot services.
        // No reference into the allocation escapes read_memory.
        let released = unsafe { ((*boot).free_pool)(buffer.as_ptr()) };
        if !released.is_success() {
            return Err(Failure::error("D02", "memory map pool release", released));
        }
        result
    }

    fn read_memory(&self, buffer: NonNull<u8>) -> Result<MemorySummary, Failure> {
        let invalid_map = Failure::error("D02", "malformed memory map", Status::COMPROMISED_DATA);
        if !buffer.as_ptr().cast::<MemoryDescriptor>().is_aligned() {
            return Err(invalid_map);
        }
        let mut bytes = MEMORY_MAP_BYTES;
        let (mut key, mut stride, mut version) = (0, 0, 0);
        // SAFETY: buffer is owned, aligned and sized to the bounded capacity;
        // an unwritten descriptor has an invalid physical start and page count.
        let status = unsafe {
            buffer.as_ptr().write_bytes(0xff, bytes);
            ((*self.boot.as_ptr()).get_memory_map)(
                &mut bytes,
                buffer.as_ptr().cast(),
                &mut key,
                &mut stride,
                &mut version,
            )
        };
        if !status.is_success() {
            return Err(Failure::error("D02", "GetMemoryMap", status));
        }
        if version != MemoryDescriptor::VERSION
            || stride < size_of::<MemoryDescriptor>()
            || !stride.is_multiple_of(align_of::<MemoryDescriptor>())
            || bytes == 0
            || bytes > MEMORY_MAP_BYTES
            || !bytes.is_multiple_of(stride)
        {
            return Err(invalid_map);
        }
        let mut summary = MemorySummary {
            descriptors: bytes / stride,
            pages: [0; MEMORY_CATEGORIES.len()],
        };
        // SAFETY: the pool contains aligned storage for at least one PageRange
        // per possible descriptor, beyond the buffer passed to GetMemoryMap.
        let ranges = unsafe { buffer.as_ptr().add(MEMORY_MAP_BYTES).cast::<PageRange>() };
        // SAFETY: successful map, validated byte count inside the original pool.
        let map = unsafe { slice::from_raw_parts(buffer.as_ptr(), bytes) };
        for (index, bytes) in map.chunks_exact(stride).enumerate() {
            // SAFETY: each chunk has the validated v1 descriptor prefix,
            // initialized bytes, and the raw descriptor has no invalid bit patterns.
            let descriptor = unsafe { bytes.as_ptr().cast::<MemoryDescriptor>().read() };
            let pages = descriptor.page_count;
            if pages == 0
                || !descriptor.phys_start.is_multiple_of(PAGE_BYTES)
                || !descriptor.virt_start.is_multiple_of(PAGE_BYTES)
            {
                return Err(invalid_map);
            }
            // Express the exclusive end in pages so even the last physical
            // page is representable without calculating a one-past u64 byte.
            let start = descriptor.phys_start / PAGE_BYTES;
            let end = start
                .checked_add(pages)
                .filter(|&end| end <= PHYSICAL_PAGE_LIMIT)
                .ok_or(invalid_map)?;
            if pages > PHYSICAL_PAGE_LIMIT - descriptor.virt_start / PAGE_BYTES {
                return Err(invalid_map);
            }
            // SAFETY: index is bounded by the validated descriptor count.
            unsafe { ranges.add(index).write(PageRange { start, end }) };
            let category = (descriptor.ty.0 as usize).min(MEMORY_CATEGORIES.len() - 1);
            let total = summary.pages.get_mut(category).ok_or(invalid_map)?;
            *total = total.checked_add(pages).ok_or(invalid_map)?;
        }
        // SAFETY: the loop initialized exactly this many ranges in scratch storage.
        let ranges = unsafe { slice::from_raw_parts(ranges, summary.descriptors) };
        // Compare each pair once, independent of descriptor order. The map
        // capacity caps this at 1,340,703 comparisons for 40-byte descriptors.
        if ranges.iter().enumerate().any(|(index, range)| {
            ranges
                .iter()
                .take(index)
                .any(|prior| range.start < prior.end && prior.start < range.end)
        }) {
            return Err(Failure::error(
                "D02",
                "overlapping or duplicate memory ranges",
                Status::COMPROMISED_DATA,
            ));
        }
        Ok(summary)
    }

    pub fn pci_handles<'a>(
        &self,
        guid: &Guid,
        handles: &'a mut [Handle; MAX_PCI_HANDLES],
    ) -> Result<&'a [Handle], Failure> {
        let mut bytes = size_of::<[Handle; MAX_PCI_HANDLES]>();
        // SAFETY: live boot services, ByProtocol (2), fixed writable buffer.
        let status = unsafe {
            ((*self.boot.as_ptr()).locate_handle)(
                2,
                guid,
                ptr::null(),
                &mut bytes,
                handles.as_mut_ptr(),
            )
        };
        if status == Status::NOT_FOUND {
            return Ok(&[]);
        }
        if !status.is_success() {
            return Err(Failure::error("D03", "LocateHandle for PCI I/O", status));
        }
        let invalid = Failure::error(
            "D03",
            "malformed PCI handle count",
            Status::COMPROMISED_DATA,
        );
        if bytes == 0 || !bytes.is_multiple_of(size_of::<Handle>()) {
            return Err(invalid);
        }
        handles.get(..bytes / size_of::<Handle>()).ok_or(invalid)
    }

    pub fn pci_interface(&self, handle: Handle, guid: &Guid) -> Result<NonNull<c_void>, Failure> {
        let mut interface = ptr::null_mut();
        // SAFETY: live handle returned by LocateHandle. HandleProtocol borrows
        // the installed interface without driver binding or exclusive ownership.
        let status =
            unsafe { ((*self.boot.as_ptr()).handle_protocol)(handle, guid, &mut interface) };
        if !status.is_success() {
            return Err(Failure::error("D03", "HandleProtocol for PCI I/O", status));
        }
        NonNull::new(interface).ok_or(Failure::error(
            "D03",
            "null PCI I/O interface",
            Status::COMPROMISED_DATA,
        ))
    }
}

impl Console {
    pub fn line(&self, args: fmt::Arguments<'_>) -> Result<(), Status> {
        let mut line = ConsoleLine {
            buffer: [0; 192],
            used: 0,
        };
        line.write_fmt(args).map_err(|_| Status::BAD_BUFFER_SIZE)?;
        line.write_str("\n").map_err(|_| Status::BAD_BUFFER_SIZE)?;
        let console = self.0.as_ptr();
        // SAFETY: published firmware console and local terminated Char16 buffer.
        let status = unsafe { ((*console).output_string)(console, line.buffer.as_ptr()) };
        if status.is_success() {
            Ok(())
        } else {
            Err(status)
        }
    }
}

struct ConsoleLine {
    buffer: [u16; 192],
    used: usize,
}

impl Write for ConsoleLine {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        for code in text.encode_utf16() {
            if code == u16::from(b'\n') {
                self.push(u16::from(b'\r'))?;
            }
            self.push(code)?;
        }
        Ok(())
    }
}

impl ConsoleLine {
    fn push(&mut self, code: u16) -> fmt::Result {
        if self.used >= self.buffer.len() - 1 {
            return Err(fmt::Error);
        }
        *self.buffer.get_mut(self.used).ok_or(fmt::Error)? = code;
        self.used += 1;
        Ok(())
    }
}
