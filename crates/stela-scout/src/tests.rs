// Hosted tests call the production entry body through the raw EFI ABI.
use super::{
    entry,
    firmware::{MEMORY_MAP_BYTES, MEMORY_POOL_BYTES},
    pci::{PCI_IO_GUID, PciIo},
};
use core::{
    ffi::c_void,
    mem::{MaybeUninit, size_of},
    ptr,
};
use std::{cell::RefCell, string::String, vec::Vec};
use uefi_raw::{
    Boolean, Guid, Handle, Status,
    protocol::{
        console::{SimpleTextOutputMode, SimpleTextOutputProtocol},
        device_path::DevicePathProtocol,
    },
    table::{
        Header,
        boot::{BootServices, MemoryDescriptor, MemoryType},
        runtime::{RuntimeServices, VariableAttributes},
        system::SystemTable,
    },
};

#[repr(C)]
struct FakePci {
    interface: PciIo,
    address: [usize; 4],
    header: [u8; 16],
    subsystem: [u8; 4],
}

impl FakePci {
    fn new(slot: usize, vendor: u16, device: u16, class: u8) -> Self {
        let mut header = [0; 16];
        header[..2].copy_from_slice(&vendor.to_le_bytes());
        header[2..4].copy_from_slice(&device.to_le_bytes());
        header[4] = 7;
        header[8] = 0xc9;
        header[11] = class;
        Self {
            interface: PciIo {
                unused_poll_mem_io: [
                    0,
                    0,
                    mmio as *const () as usize,
                    mmio as *const () as usize,
                    0,
                    0,
                ],
                config_read: Some(config),
                unused_config_write_through_flush: [
                    config_write as *const () as usize,
                    0,
                    dma_map as *const () as usize,
                    0,
                    0,
                    0,
                    0,
                ],
                location: Some(location),
            },
            address: [0, 9, slot, 0],
            header,
            subsystem: [0x43, 0x10, 0xf3, 0x17],
        }
    }

    fn target(slot: usize) -> Self {
        Self::new(slot, 0x1002, 0x15c8, 3)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Call {
    Allocate,
    Map,
    Free,
    Locate,
    Interface,
    Location,
    Read(u32),
}

#[derive(Clone, Copy)]
enum MapFault {
    Oversized,
    Stride,
    MisalignedStride,
    Version,
    Range,
    Empty,
    Truncated,
    MissingDescriptor,
}

#[derive(Clone, Copy)]
enum SubsystemFault {
    Short,
    Inconsistent,
    WarningOnSecond,
}

#[derive(Default)]
struct Fake {
    devices: Vec<FakePci>,
    pool: Option<Box<[u64]>>,
    calls: Vec<Call>,
    log: String,
    prohibited: Vec<&'static str>,
    console_attempts: usize,
    no_console: bool,
    failed_console_attempt: Option<usize>,
    warning_console_attempt: Option<usize>,
    no_boot: bool,
    bad_system: bool,
    allocation_error: bool,
    release_error: bool,
    map_error: bool,
    map_warning: bool,
    map_descriptors: Option<[MemoryDescriptor; 2]>,
    bad_map: Option<MapFault>,
    locate_error: bool,
    bad_count: bool,
    too_many_handles: bool,
    repeated_handle: bool,
    null_handle: bool,
    interface_error: bool,
    null_interface: bool,
    location_error: bool,
    read_error: Option<u32>,
    subsystem_fault: Option<SubsystemFault>,
    subsystem_reads: usize,
}

thread_local! {
    static MOCK: RefCell<Fake> = RefCell::new(Fake::default());
}

fn forbidden(operation: &'static str) -> Status {
    MOCK.with_borrow_mut(|mock| mock.prohibited.push(operation));
    Status::ACCESS_DENIED
}

macro_rules! trap {
    ($name:ident($($ty:ty),*) => $detail:literal) => {
        extern "efiapi" fn $name($(_: $ty),*) -> Status { forbidden($detail) }
    };
}

trap!(exit_boot_services(Handle, usize) => "ExitBootServices");
trap!(connect(Handle, *const Handle, *const DevicePathProtocol, Boolean) => "ConnectController");
trap!(disconnect(Handle, Handle, Handle) => "DisconnectController");
trap!(open(Handle, *const Guid, *mut *mut c_void, Handle, Handle, u32) => "OpenProtocol");
trap!(load_image(Boolean, Handle, *const DevicePathProtocol, *const u8, usize, *mut Handle) => "LoadImage");
trap!(set_variable(*const u16, *const Guid, VariableAttributes, usize, *const u8) => "SetVariable");
trap!(reset_console(*mut SimpleTextOutputProtocol, Boolean) => "Reset console");
trap!(set_mode(*mut SimpleTextOutputProtocol, usize) => "SetMode");
trap!(clear(*mut SimpleTextOutputProtocol) => "ClearScreen");
trap!(test_string(*mut SimpleTextOutputProtocol, *const u16) => "TestString");
trap!(query_mode(*const SimpleTextOutputProtocol, usize, *mut usize, *mut usize) => "QueryMode");
trap!(cursor_position(*mut SimpleTextOutputProtocol, usize, usize) => "SetCursorPosition");
trap!(config_write(*mut PciIo, u32, u32, usize, *mut c_void) => "PCI configuration write");
trap!(mmio(*mut PciIo, u32, u8, u64, usize, *mut c_void) => "PCI MMIO");
trap!(dma_map(*mut PciIo, u32, *mut c_void, *mut usize, *mut u64, *mut *mut c_void) => "PCI DMA map");

unsafe extern "efiapi" fn output(_: *mut SimpleTextOutputProtocol, line: *const u16) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.console_attempts += 1;
        if mock.warning_console_attempt == Some(mock.console_attempts) {
            return Status::WARN_UNKNOWN_GLYPH;
        }
        if mock.failed_console_attempt == Some(mock.console_attempts) {
            return Status::DEVICE_ERROR;
        }
        // SAFETY: production Console always passes a terminated 192-code-unit buffer.
        let line = unsafe { core::slice::from_raw_parts(line, 192) };
        let end = line.iter().position(|&code| code == 0).unwrap();
        mock.log
            .push_str(&String::from_utf16(&line[..end]).unwrap());
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn allocate(ty: MemoryType, bytes: usize, out: *mut *mut u8) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Allocate);
        assert_eq!(ty, MemoryType::LOADER_DATA);
        assert_eq!(bytes, MEMORY_POOL_BYTES);
        assert!(mock.pool.is_none());
        if mock.allocation_error {
            return Status::OUT_OF_RESOURCES;
        }
        let mut pool = vec![0u64; bytes / 8].into_boxed_slice();
        unsafe { out.write(pool.as_mut_ptr().cast()) };
        mock.pool = Some(pool);
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn map(
    size: *mut usize,
    descriptors: *mut MemoryDescriptor,
    key: *mut usize,
    stride: *mut usize,
    version: *mut u32,
) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Map);
        let pool = mock.pool.as_mut().unwrap();
        assert_eq!(descriptors.cast(), pool.as_mut_ptr());
        assert_eq!(unsafe { *size }, MEMORY_MAP_BYTES);
        if mock.map_error {
            return Status::BUFFER_TOO_SMALL;
        }
        if mock.map_warning {
            return Status::WARN_STALE_DATA;
        }
        let [first, second] = mock.map_descriptors.unwrap_or([
            MemoryDescriptor {
                ty: MemoryType::CONVENTIONAL,
                phys_start: 0x100000,
                page_count: if matches!(mock.bad_map, Some(MapFault::Range)) {
                    u64::MAX
                } else {
                    512
                },
                ..MemoryDescriptor::default()
            },
            MemoryDescriptor {
                ty: MemoryType::ACPI_RECLAIM,
                phys_start: 0x300000,
                page_count: 8,
                ..MemoryDescriptor::default()
            },
        ]);
        // Use a 48-byte stride so tightly packed parsing fails the success case.
        unsafe {
            descriptors.write(first);
            if !matches!(mock.bad_map, Some(MapFault::MissingDescriptor)) {
                descriptors.byte_add(48).write(second);
            }
            size.write(match mock.bad_map {
                Some(MapFault::Oversized) => MEMORY_MAP_BYTES + 48,
                Some(MapFault::Empty) => 0,
                Some(MapFault::Truncated) => 95,
                _ => 96,
            });
            key.write(0x1234);
            stride.write(match mock.bad_map {
                Some(MapFault::Stride) => 8,
                Some(MapFault::MisalignedStride) => 47,
                _ => 48,
            });
            version.write(if matches!(mock.bad_map, Some(MapFault::Version)) {
                0
            } else {
                MemoryDescriptor::VERSION
            });
        }
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn free(buffer: *mut u8) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Free);
        assert_eq!(mock.pool.as_mut().unwrap().as_mut_ptr().cast(), buffer);
        if mock.release_error {
            return Status::DEVICE_ERROR;
        }
        mock.pool.take();
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn locate(
    search: i32,
    guid: *const Guid,
    key: *const c_void,
    bytes: *mut usize,
    handles: *mut Handle,
) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Locate);
        assert_eq!(search, 2);
        assert_eq!(unsafe { *guid }, PCI_IO_GUID);
        assert!(key.is_null());
        if mock.locate_error {
            return Status::DEVICE_ERROR;
        }
        if mock.devices.is_empty() {
            return Status::NOT_FOUND;
        }
        let capacity = unsafe { *bytes };
        if mock.too_many_handles {
            unsafe { bytes.write(capacity + size_of::<Handle>()) };
            return Status::BUFFER_TOO_SMALL;
        }
        if mock.bad_count {
            unsafe { bytes.write(capacity + size_of::<Handle>()) };
            return Status::SUCCESS;
        }
        let needed = mock.devices.len() * size_of::<Handle>();
        assert!(needed <= capacity);
        unsafe { bytes.write(needed) };
        for i in 0..mock.devices.len() {
            let handle = if mock.null_handle {
                ptr::null_mut()
            } else {
                ptr::without_provenance_mut(if mock.repeated_handle { 1 } else { i + 1 })
            };
            unsafe { handles.add(i).write(handle) };
        }
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn interface(
    handle: Handle,
    guid: *const Guid,
    out: *mut *mut c_void,
) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Interface);
        assert_eq!(unsafe { *guid }, PCI_IO_GUID);
        if mock.interface_error {
            return Status::DEVICE_ERROR;
        }
        if !mock.null_interface {
            unsafe { out.write((&raw mut mock.devices[handle.addr() - 1].interface).cast()) };
        }
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn location(
    device: *mut PciIo,
    segment: *mut usize,
    bus: *mut usize,
    slot: *mut usize,
    function: *mut usize,
) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Location);
        if mock.location_error {
            return Status::DEVICE_ERROR;
        }
        // SAFETY: FakePci's C-layout prefix is its PciIo interface.
        let data = unsafe { (*device.cast::<FakePci>()).address };
        for (out, value) in [segment, bus, slot, function].into_iter().zip(data) {
            unsafe { out.write(value) };
        }
        Status::SUCCESS
    })
}

unsafe extern "efiapi" fn config(
    device: *mut PciIo,
    width: u32,
    offset: u32,
    count: usize,
    out: *mut c_void,
) -> Status {
    MOCK.with_borrow_mut(|mock| {
        mock.calls.push(Call::Read(offset));
        if mock.read_error == Some(offset) {
            return Status::DEVICE_ERROR;
        }
        assert_eq!(width, 0);
        // SAFETY: FakePci's C-layout prefix is its PciIo interface.
        let device = unsafe { &*device.cast::<FakePci>() };
        let mut ids = device.subsystem;
        let source: &[u8] = match offset {
            0 => &device.header,
            0x2c => {
                mock.subsystem_reads += 1;
                match mock.subsystem_fault {
                    Some(SubsystemFault::Inconsistent) if mock.subsystem_reads == 2 => {
                        ids[3] ^= 1;
                    }
                    Some(SubsystemFault::WarningOnSecond) if mock.subsystem_reads == 2 => {
                        return Status::WARN_STALE_DATA;
                    }
                    _ => {}
                }
                &ids
            }
            _ => return forbidden_offset(mock),
        };
        assert_eq!(count, source.len());
        let copied =
            if offset == 0x2c && matches!(mock.subsystem_fault, Some(SubsystemFault::Short)) {
                2
            } else {
                count
            };
        unsafe { ptr::copy_nonoverlapping(source.as_ptr(), out.cast(), copied) };
        Status::SUCCESS
    })
}

fn forbidden_offset(mock: &mut Fake) -> Status {
    mock.prohibited.push("unexpected config range");
    Status::ACCESS_DENIED
}

fn run(fake: Fake) -> (Status, Fake) {
    let mut boot = MaybeUninit::<BootServices>::zeroed();
    let boot = boot.as_mut_ptr();
    let mut runtime = MaybeUninit::<RuntimeServices>::zeroed();
    let runtime = runtime.as_mut_ptr();
    // Seed just the allowed callbacks and explicit traps in the typed table
    // storage. Production loads individual fields and never borrows a whole
    // BootServices struct, whose remaining function pointer slots are unset.
    unsafe {
        (&raw mut (*boot).header).write(Header {
            signature: 0x5652_4553_544f_4f42,
            size: size_of::<BootServices>() as u32,
            ..Header::default()
        });
        (&raw mut (*boot).allocate_pool).write(allocate);
        (&raw mut (*boot).get_memory_map).write(map);
        (&raw mut (*boot).free_pool).write(free);
        (&raw mut (*boot).locate_handle).write(locate);
        (&raw mut (*boot).handle_protocol).write(interface);
        (&raw mut (*boot).exit_boot_services).write(exit_boot_services);
        (&raw mut (*boot).open_protocol).write(open);
        (&raw mut (*boot).connect_controller).write(connect);
        (&raw mut (*boot).disconnect_controller).write(disconnect);
        (&raw mut (*boot).load_image).write(load_image);
        (&raw mut (*runtime).set_variable).write(set_variable);
    }
    let mut console = SimpleTextOutputProtocol {
        reset: reset_console,
        output_string: output,
        test_string,
        query_mode,
        set_mode,
        set_attribute: set_mode,
        clear_screen: clear,
        set_cursor_position: cursor_position,
        enable_cursor: reset_console,
        mode: ptr::null::<SimpleTextOutputMode>(),
    };
    let mut system = SystemTable {
        boot_services: if fake.no_boot { ptr::null_mut() } else { boot },
        stdout: if fake.no_console {
            ptr::null_mut()
        } else {
            &mut console
        },
        runtime_services: runtime,
        firmware_revision: 0x4321,
        ..SystemTable::default()
    };
    if fake.bad_system {
        system.header.signature = 0;
    }
    MOCK.with_borrow_mut(|mock| *mock = fake);
    let status = unsafe { entry(ptr::dangling_mut(), &system) };
    let observed = MOCK.with_borrow_mut(core::mem::take);
    assert_eq!(observed.prohibited, Vec::<&str>::new());
    (status, observed)
}

fn check_refusal(fake: Fake, expected: Status, stage: &str, reason: &str) -> Fake {
    let (status, observed) = run(fake);
    assert_eq!(status, expected, "{}", observed.log);
    assert!(observed.log.contains(stage), "{}", observed.log);
    assert!(observed.log.contains(reason), "{}", observed.log);
    assert!(observed.log.contains("RETURNING TO FIRMWARE"));
    assert!(!observed.log.contains("DISCOVERY COMPLETE"));
    observed
}

#[test]
fn success_reports_order_and_uses_only_the_callback_allowlist() {
    let (status, observed) = run(Fake {
        devices: vec![FakePci::target(0)],
        ..Fake::default()
    });
    assert_eq!(status, Status::SUCCESS, "{}", observed.log);
    let mut rest = observed.log.as_str();
    for marker in [
        "D00 PASS",
        "D01 PASS",
        "ACPI reclaim",
        "D02 PASS",
        "D03 PASS",
        "Saved Fedora reference only",
        "D04 PASS",
        "DISCOVERY COMPLETE",
        "BOOT SERVICES RETAINED",
        "GPU OWNERSHIP UNCHANGED",
        "RETURNING TO FIRMWARE",
    ] {
        rest = rest
            .split_once(marker)
            .unwrap_or_else(|| panic!("missing {marker}: {}", observed.log))
            .1;
    }
    assert!(
        observed
            .log
            .contains("0000:09:00.0 1002:15c8 class 030000 rev c9 cmd 0007 sub 1043:17f3")
    );
    assert!(observed.log.contains("2 descriptors, 2 MiB conventional"));
    assert_eq!(
        observed.calls,
        [
            Call::Allocate,
            Call::Map,
            Call::Free,
            Call::Locate,
            Call::Interface,
            Call::Location,
            Call::Read(0),
            Call::Read(0x2c),
            Call::Read(0x2c),
        ]
    );
    assert!(observed.pool.is_none());
}

#[test]
fn missing_target_with_empty_or_non_display_census() {
    for devices in [vec![], vec![FakePci::new(0, 0x8086, 1, 2)]] {
        check_refusal(
            Fake {
                devices,
                ..Fake::default()
            },
            Status::NOT_FOUND,
            "D04 REFUSE",
            "1002:15c8 absent",
        );
    }
}

#[test]
fn unsupported_gpu_and_exact_id_with_wrong_class() {
    let displays = vec![FakePci::new(0, 0x1002, 0x15bf, 3)];
    let wrong_class = vec![FakePci::new(0, 0x1002, 0x15c8, 2)];
    for devices in [displays, wrong_class] {
        check_refusal(
            Fake {
                devices,
                ..Fake::default()
            },
            Status::UNSUPPORTED,
            "D04 REFUSE",
            "unsupported",
        );
    }
}

#[test]
fn multiple_target_ids_refuse_even_with_conflicting_class() {
    let mut conflicting = FakePci::target(1);
    conflicting.header[11] = 2;
    for second in [FakePci::target(1), conflicting] {
        check_refusal(
            Fake {
                devices: vec![FakePci::target(0), second],
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D04 REFUSE",
            "multiple 1002:15c8",
        );
    }
}

#[test]
fn pci_enumeration_and_protocol_failures_stop_census() {
    for (fake, message) in [
        (
            Fake {
                locate_error: true,
                ..Fake::default()
            },
            "LocateHandle",
        ),
        (
            Fake {
                interface_error: true,
                devices: vec![FakePci::target(0)],
                ..Fake::default()
            },
            "HandleProtocol",
        ),
        (
            Fake {
                location_error: true,
                devices: vec![FakePci::target(0)],
                ..Fake::default()
            },
            "GetLocation",
        ),
    ] {
        let observed = check_refusal(fake, Status::DEVICE_ERROR, "D03 FAIL", message);
        assert!(!observed.log.contains("D03 PASS"));
        assert!(observed.pool.is_none());
    }
}

#[test]
fn both_pci_read_failures_return_without_passing_d03() {
    for (read_error, reason) in [(0, "configuration header"), (0x2c, "subsystem ID")] {
        let observed = check_refusal(
            Fake {
                read_error: Some(read_error),
                devices: vec![FakePci::target(0)],
                ..Fake::default()
            },
            Status::DEVICE_ERROR,
            "D03 FAIL",
            reason,
        );
        assert!(!observed.log.contains("D03 PASS"));
        assert_eq!(observed.calls.last(), Some(&Call::Read(read_error)));
    }
}

#[test]
fn malformed_device_identity_location_and_aliases_refuse() {
    let mut bad_location = FakePci::target(0);
    bad_location.address[2] = 32;
    let mut bad_header = FakePci::target(0);
    bad_header.header[14] = 3;
    for (devices, reason) in [
        (vec![bad_location], "invalid PCI segment or BDF"),
        (vec![bad_header], "invalid PCI configuration identity"),
        (
            vec![FakePci::new(0, 0xffff, 0xffff, 3)],
            "invalid PCI configuration identity",
        ),
        (
            vec![FakePci::target(0), FakePci::target(0)],
            "repeated PCI address",
        ),
    ] {
        check_refusal(
            Fake {
                devices,
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D03 FAIL",
            reason,
        );
    }
}

#[test]
fn malformed_handle_outputs_refuse_before_config_reads() {
    for (bad_count, null_handle, null_interface, reason) in [
        (true, false, false, "malformed PCI handle count"),
        (false, true, false, "null or repeated PCI handle"),
        (false, false, true, "null PCI I/O interface"),
    ] {
        let observed = check_refusal(
            Fake {
                bad_count,
                null_handle,
                null_interface,
                devices: vec![FakePci::target(0)],
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D03 FAIL",
            reason,
        );
        assert!(!observed.calls.contains(&Call::Read(0)));
    }
}

#[test]
fn base_services_or_console_unavailable_return_before_discovery() {
    for (fake, expected) in [
        (
            Fake {
                no_console: true,
                ..Fake::default()
            },
            Status::UNSUPPORTED,
        ),
        (
            Fake {
                no_boot: true,
                ..Fake::default()
            },
            Status::UNSUPPORTED,
        ),
        (
            Fake {
                bad_system: true,
                ..Fake::default()
            },
            Status::LOAD_ERROR,
        ),
    ] {
        let (status, observed) = run(fake);
        assert_eq!(status, expected);
        assert!(observed.calls.is_empty());
        assert!(observed.log.is_empty());
    }
    for (attempt, stage) in [(1, "D00 FAIL"), (2, "D01 FAIL")] {
        let observed = check_refusal(
            Fake {
                failed_console_attempt: Some(attempt),
                ..Fake::default()
            },
            Status::DEVICE_ERROR,
            stage,
            "console output unavailable",
        );
        assert!(observed.calls.is_empty());
    }
}

#[test]
fn output_failure_at_each_checkpoint_returns_and_leaves_no_owned_pool() {
    let (status, complete) = run(Fake {
        devices: vec![FakePci::target(0)],
        ..Fake::default()
    });
    assert_eq!(status, Status::SUCCESS);
    for attempt in 1..=complete.console_attempts {
        let (status, observed) = run(Fake {
            failed_console_attempt: Some(attempt),
            devices: vec![FakePci::target(0)],
            ..Fake::default()
        });
        assert_eq!(status, Status::DEVICE_ERROR, "output call {attempt}");
        assert!(observed.pool.is_none());
        if attempt == complete.console_attempts {
            assert!(observed.log.contains("DISCOVERY COMPLETE"));
        } else {
            assert!(observed.log.contains("console output unavailable"));
            assert!(observed.log.contains("RETURNING TO FIRMWARE"));
            assert!(!observed.log.contains("DISCOVERY COMPLETE"));
        }
    }
}

#[test]
fn pci_capacity_and_repeated_handles_refuse_without_attempting_more_reads() {
    let observed = check_refusal(
        Fake {
            too_many_handles: true,
            devices: vec![FakePci::target(0)],
            ..Fake::default()
        },
        Status::BUFFER_TOO_SMALL,
        "D03 FAIL",
        "LocateHandle",
    );
    assert_eq!(observed.calls.last(), Some(&Call::Locate));
    let observed = check_refusal(
        Fake {
            repeated_handle: true,
            devices: vec![FakePci::target(0), FakePci::target(1)],
            ..Fake::default()
        },
        Status::COMPROMISED_DATA,
        "D03 FAIL",
        "null or repeated PCI handle",
    );
    assert_eq!(
        observed
            .calls
            .iter()
            .filter(|call| **call == Call::Interface)
            .count(),
        1
    );
}

#[test]
fn malformed_map_fields_always_release_pool() {
    for fault in [MapFault::Stride, MapFault::Version, MapFault::Range] {
        let observed = check_refusal(
            Fake {
                bad_map: Some(fault),
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D02 FAIL",
            "malformed memory map",
        );
        assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
        assert!(observed.pool.is_none());
    }
}

#[test]
fn memory_map_failures_free_the_owned_pool_exactly_once() {
    for (fake, status, reason) in [
        (
            Fake {
                map_error: true,
                ..Fake::default()
            },
            Status::BUFFER_TOO_SMALL,
            "GetMemoryMap",
        ),
        (
            Fake {
                bad_map: Some(MapFault::Oversized),
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "malformed memory map",
        ),
    ] {
        let observed = check_refusal(fake, status, "D02 FAIL", reason);
        assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
        assert!(observed.pool.is_none());
    }
}

#[test]
fn partial_initialization_allocation_and_release_failures_stop_entry() {
    let observed = check_refusal(
        Fake {
            allocation_error: true,
            ..Fake::default()
        },
        Status::OUT_OF_RESOURCES,
        "D02 FAIL",
        "allocation",
    );
    assert_eq!(observed.calls, [Call::Allocate]);
    assert!(observed.pool.is_none());
    let observed = check_refusal(
        Fake {
            release_error: true,
            ..Fake::default()
        },
        Status::DEVICE_ERROR,
        "D02 FAIL",
        "pool release",
    );
    assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
    assert!(observed.pool.is_some());
}

#[test]
fn audit_console_warning_stops_with_efi_error() {
    let observed = check_refusal(
        Fake {
            warning_console_attempt: Some(1),
            ..Fake::default()
        },
        Status::ABORTED,
        "D00 FAIL",
        "WARN_UNKNOWN_GLYPH",
    );
    assert!(observed.calls.is_empty());
    assert!(!observed.log.contains("D01 PASS"));
}

#[test]
fn warnings_at_each_console_call_return_an_error_and_keep_stage_boundaries() {
    let (_, complete) = run(Fake {
        devices: vec![FakePci::target(0)],
        ..Fake::default()
    });
    for attempt in 1..=complete.console_attempts {
        let (status, observed) = run(Fake {
            warning_console_attempt: Some(attempt),
            devices: vec![FakePci::target(0)],
            ..Fake::default()
        });
        assert_eq!(status, Status::ABORTED, "output call {attempt}");
        assert!(observed.log.contains("WARN_UNKNOWN_GLYPH"));
        assert!(observed.pool.is_none());
        let final_call = attempt == complete.console_attempts;
        assert_eq!(observed.log.contains("D04 PASS"), final_call);
        assert_eq!(observed.log.contains("DISCOVERY COMPLETE"), final_call);
        assert_eq!(observed.log.contains("RETURN FAIL"), final_call);
    }
}

#[test]
fn map_warning_refuses_and_final_console_warning_preserves_original_error() {
    let observed = check_refusal(
        Fake {
            map_warning: true,
            ..Fake::default()
        },
        Status::ABORTED,
        "D02 FAIL",
        "WARN_STALE_DATA",
    );
    assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
    assert!(observed.pool.is_none());

    let (_, refused) = run(Fake::default());
    let (status, observed) = run(Fake {
        warning_console_attempt: Some(refused.console_attempts),
        ..Fake::default()
    });
    assert_eq!(status, Status::NOT_FOUND);
    assert!(observed.log.contains("D03 PASS: PCI enumeration | 0"));
    assert!(observed.log.contains("D04 REFUSE"));
}

fn range(start: u64, pages: u64) -> MemoryDescriptor {
    MemoryDescriptor {
        ty: MemoryType::CONVENTIONAL,
        phys_start: start,
        page_count: pages,
        ..MemoryDescriptor::default()
    }
}

#[test]
fn audit_overlapping_categories_and_duplicate_ranges_refuse() {
    let first = range(0x100000, 512);
    for second in [
        MemoryDescriptor {
            ty: MemoryType::ACPI_RECLAIM,
            ..range(0x100000, 8)
        },
        range(0x2ff000, 2),
        first,
    ] {
        let observed = check_refusal(
            Fake {
                map_descriptors: Some([second, first]),
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D02 FAIL",
            "overlapping or duplicate memory ranges",
        );
        assert!(!observed.log.contains("D02 PASS"));
        assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
        assert!(observed.pool.is_none());
    }
}

#[test]
fn unsorted_adjacent_ranges_include_the_final_physical_page() {
    let last = u64::MAX & !0xfff;
    let (status, observed) = run(Fake {
        map_descriptors: Some([range(last, 1), range(last - 4096, 1)]),
        devices: vec![FakePci::target(0)],
        ..Fake::default()
    });
    assert_eq!(status, Status::SUCCESS);
    assert!(
        observed
            .log
            .contains("D02 PASS: CPU and memory discovery | 2 descriptors")
    );
    assert!(observed.log.contains("conventional       2"));
}

#[test]
fn malformed_ranges_and_map_metadata_fail_before_the_census() {
    for second in [
        range(0x400000, 0),
        range(0x400001, 1),
        range(u64::MAX & !0xfff, 2),
        MemoryDescriptor {
            virt_start: 1,
            ..range(0x400000, 1)
        },
        MemoryDescriptor {
            virt_start: u64::MAX & !0xfff,
            ..range(0x400000, 2)
        },
    ] {
        let observed = check_refusal(
            Fake {
                map_descriptors: Some([range(0, 1), second]),
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D02 FAIL",
            "malformed memory map",
        );
        assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
    }
    for fault in [
        MapFault::MisalignedStride,
        MapFault::Empty,
        MapFault::Truncated,
        MapFault::MissingDescriptor,
    ] {
        let observed = check_refusal(
            Fake {
                bad_map: Some(fault),
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D02 FAIL",
            "malformed memory map",
        );
        assert_eq!(observed.calls, [Call::Allocate, Call::Map, Call::Free]);
    }
}

#[test]
fn audit_incomplete_successful_subsystem_read_is_reported_unavailable() {
    for fault in [SubsystemFault::Short, SubsystemFault::Inconsistent] {
        let (status, observed) = run(Fake {
            subsystem_fault: Some(fault),
            devices: vec![FakePci::target(0)],
            ..Fake::default()
        });
        assert_eq!(status, Status::SUCCESS);
        assert!(observed.log.contains("sub unavailable"));
        assert!(observed.log.contains("profile: subsystem unavailable"));
        assert!(!observed.log.contains("sub 1043:ffff"));
        assert!(observed.log.contains("DISCOVERY COMPLETE"));
    }
}

#[test]
fn valid_subsystem_bytes_equal_to_both_initializers_are_reported() {
    let mut device = FakePci::target(0);
    device.subsystem = [0xff, 0x10, 0x00, 0xff];
    let (status, observed) = run(Fake {
        devices: vec![device],
        ..Fake::default()
    });
    assert_eq!(status, Status::SUCCESS);
    assert!(observed.log.contains("sub 10ff:ff00"));
    assert!(observed.log.contains("profile: differ"));
}

#[test]
fn second_subsystem_read_warning_refuses_and_unavailable_ids_cannot_break_a_tie() {
    let observed = check_refusal(
        Fake {
            subsystem_fault: Some(SubsystemFault::WarningOnSecond),
            devices: vec![FakePci::target(0)],
            ..Fake::default()
        },
        Status::ABORTED,
        "D03 FAIL",
        "PCI subsystem ID read unavailable (WARN_STALE_DATA)",
    );
    assert!(!observed.log.contains("D03 PASS"));

    let observed = check_refusal(
        Fake {
            subsystem_fault: Some(SubsystemFault::Short),
            devices: vec![FakePci::target(0), FakePci::target(1)],
            ..Fake::default()
        },
        Status::COMPROMISED_DATA,
        "D04 REFUSE",
        "multiple 1002:15c8 PCI functions",
    );
    assert!(observed.log.contains("D03 PASS"));
    assert_eq!(observed.log.matches("sub unavailable").count(), 2);
}

#[test]
fn audit_missing_pci_callbacks_refuse_on_repeated_entry() {
    for missing_location in [true, false, true] {
        let mut device = FakePci::target(0);
        if missing_location {
            device.interface.location = None;
        } else {
            device.interface.config_read = None;
        }
        let observed = check_refusal(
            Fake {
                devices: vec![device],
                ..Fake::default()
            },
            Status::COMPROMISED_DATA,
            "D03 FAIL",
            "missing PCI",
        );
        assert!(observed.pool.is_none());
    }
}
