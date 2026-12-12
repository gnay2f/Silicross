use core::{
    ffi::c_void,
    fmt,
    mem::{offset_of, size_of},
    ptr,
};
use uefi_raw::{Guid, Status, guid};

use crate::{
    Failure, Stage,
    firmware::{Firmware, MAX_PCI_HANDLES},
};

// Layout and EFIAPI signatures follow the existing Stela PCI I/O binding.
// Only GetLocation and Pci.Read are callable here.
pub(crate) const PCI_IO_GUID: Guid = guid!("4cf5b200-68b8-4ca5-9eec-b23e3f50029a");
type Read = unsafe extern "efiapi" fn(*mut PciIo, u32, u32, usize, *mut c_void) -> Status;
type Location =
    unsafe extern "efiapi" fn(*mut PciIo, *mut usize, *mut usize, *mut usize, *mut usize) -> Status;

#[repr(C)]
pub(crate) struct PciIo {
    pub unused_poll_mem_io: [usize; 6],
    pub config_read: Option<Read>,
    pub unused_config_write_through_flush: [usize; 7],
    pub location: Option<Location>,
}

const _: () = {
    assert!(size_of::<usize>() == 8);
    assert!(offset_of!(PciIo, config_read) == 48);
    assert!(offset_of!(PciIo, location) == 112);
};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) struct Address {
    segment: u16,
    bus: u8,
    device: u8,
    function: u8,
}

impl fmt::Display for Address {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "{:04x}:{:02x}:{:02x}.{:x}",
            self.segment, self.bus, self.device, self.function
        )
    }
}

#[derive(Clone, Copy)]
pub(crate) struct Device {
    pub address: Address,
    vendor: u16,
    device: u16,
    command: u16,
    class: [u8; 3],
    header_type: u8,
    pub revision: u8,
    pub subsystem: Option<(u16, u16)>,
}

#[derive(Default)]
pub(crate) struct Candidates {
    exact: Option<Device>,
    ambiguous: bool,
    other_display: bool,
}

impl Candidates {
    pub fn identify(self) -> Result<Device, Failure> {
        if self.ambiguous {
            return Err(Failure::refuse(
                "multiple 1002:15c8 PCI functions",
                Status::COMPROMISED_DATA,
            ));
        }
        match self.exact {
            Some(device) if device.class == [0x03, 0x00, 0x00] && device.header_type == 0 => {
                Ok(device)
            }
            Some(_) => Err(Failure::refuse(
                "1002:15c8 has an unsupported PCI class or header",
                Status::UNSUPPORTED,
            )),
            None if self.other_display => Err(Failure::refuse(
                "1002:15c8 absent; other display hardware is unsupported",
                Status::UNSUPPORTED,
            )),
            None => Err(Failure::refuse("1002:15c8 absent", Status::NOT_FOUND)),
        }
    }

    fn observe(&mut self, device: Device) {
        if (device.vendor, device.device) == (0x1002, 0x15c8) {
            self.ambiguous |= self.exact.replace(device).is_some();
        } else {
            self.other_display |= device.class[0] == 0x03;
        }
    }
}

pub(crate) fn discover(
    firmware: &Firmware,
    stage: &Stage<'_>,
) -> Result<(usize, Candidates), Failure> {
    let mut handles = [ptr::null_mut(); MAX_PCI_HANDLES];
    let handles = firmware.pci_handles(&PCI_IO_GUID, &mut handles)?;
    let mut addresses = [None; MAX_PCI_HANDLES];
    let mut candidates = Candidates::default();
    for (index, (&handle, slot)) in handles.iter().zip(addresses.iter_mut()).enumerate() {
        if handle.is_null()
            || handles
                .get(..index)
                .is_some_and(|prior| prior.contains(&handle))
        {
            return Err(invalid("null or repeated PCI handle"));
        }
        let interface = firmware
            .pci_interface(handle, &PCI_IO_GUID)?
            .cast::<PciIo>();
        if !interface.as_ptr().is_aligned() {
            return Err(invalid("misaligned PCI I/O interface"));
        }
        // SAFETY: borrowed firmware interface with the expected GUID. It is
        // used synchronously and never stored in the decoded observations.
        let device = unsafe { observe(interface.as_ptr()) }?;
        *slot = Some(device.address);
        device.report(stage)?;
        candidates.observe(device);
    }
    // Distinct handles reporting the same address make the census unreliable.
    for (index, address) in addresses.iter().take(handles.len()).enumerate() {
        if addresses
            .get(..index)
            .is_some_and(|prior| prior.contains(address))
        {
            return Err(invalid("repeated PCI address"));
        }
    }
    Ok((handles.len(), candidates))
}

/// # Safety
/// The pointer is the live, aligned EFI_PCI_IO_PROTOCOL from the PCI handle.
unsafe fn observe(io: *mut PciIo) -> Result<Device, Failure> {
    let mut segment = usize::MAX;
    let mut bus = usize::MAX;
    let mut device = usize::MAX;
    let mut function = usize::MAX;
    // SAFETY: live interface and writable UINTN outputs; read-only callback.
    let location = unsafe { (*io).location }.ok_or(invalid("missing PCI GetLocation callback"))?;
    let status = unsafe { location(io, &mut segment, &mut bus, &mut device, &mut function) };
    if !status.is_success() {
        return Err(Failure::error("D03", "PCI GetLocation", status));
    }
    if segment > u16::MAX as usize || bus > u8::MAX as usize || device >= 32 || function >= 8 {
        return Err(invalid("invalid PCI segment or BDF"));
    }
    let address = Address {
        segment: segment as u16,
        bus: bus as u8,
        device: device as u8,
        function: function as u8,
    };

    // SAFETY: a borrowed installed protocol. No write or other callback is exposed.
    let read =
        unsafe { (*io).config_read }.ok_or(invalid("missing PCI configuration read callback"))?;
    let mut header = [0xff; 16];
    // EfiPciIoWidthUint8 (0), standard header before the first BAR register.
    let status = unsafe { read(io, 0, 0, header.len(), header.as_mut_ptr().cast()) };
    if !status.is_success() {
        return Err(Failure::error(
            "D03",
            "PCI configuration header read",
            status,
        ));
    }
    let vendor = u16::from_le_bytes([header[0], header[1]]);
    let device = u16::from_le_bytes([header[2], header[3]]);
    let header_type = header[14] & 0x7f;
    if vendor == 0 || vendor == u16::MAX || device == u16::MAX || header_type > 2 {
        return Err(invalid("invalid PCI configuration identity or header type"));
    }
    let subsystem = if header_type == 0 {
        // Pci.Read specifies a count but returns no transferred length. Compare
        // two observations of these stable fields with distinct initial bytes.
        // A byte can legitimately equal either initializer.
        let mut first = [0; 4];
        let mut second = [0xff; 4];
        for ids in [&mut first, &mut second] {
            // SAFETY: live protocol, type 0 header and four writable bytes.
            let status = unsafe { read(io, 0, 0x2c, ids.len(), ids.as_mut_ptr().cast()) };
            if !status.is_success() {
                return Err(Failure::error(
                    "D03",
                    "PCI subsystem ID read unavailable",
                    status,
                ));
            }
        }
        (first == second).then_some((
            u16::from_le_bytes([first[0], first[1]]),
            u16::from_le_bytes([first[2], first[3]]),
        ))
    } else {
        None
    };
    Ok(Device {
        address,
        vendor,
        device,
        header_type,
        subsystem,
        command: u16::from_le_bytes([header[4], header[5]]),
        class: [header[11], header[10], header[9]],
        revision: header[8],
    })
}

impl Device {
    fn report(&self, stage: &Stage<'_>) -> Result<(), Failure> {
        let [class, subclass, interface] = self.class;
        let text = format_args!(
            "PCI {} {:04x}:{:04x} class {class:02x}{subclass:02x}{interface:02x} rev {:02x} cmd {:04x}",
            self.address, self.vendor, self.device, self.revision, self.command
        );
        if let Some((vendor, device)) = self.subsystem {
            stage.line(format_args!("{text} sub {vendor:04x}:{device:04x}"))
        } else if self.header_type == 0 {
            stage.line(format_args!("{text} sub unavailable"))
        } else {
            stage.line(text)
        }
    }
}

fn invalid(detail: &'static str) -> Failure {
    Failure::error("D03", detail, Status::COMPROMISED_DATA)
}
