#![no_std]
#![no_main]
#![deny(unsafe_op_in_unsafe_fn)]

use core::{
    fmt::{self, Write},
    mem::size_of,
    ptr::{self, NonNull},
};
use sha2::{Digest, Sha256};
use uefi_raw::{
    Boolean, Guid, Handle, Status, guid,
    protocol::{
        file_system::{FileAttribute, FileMode, FileProtocolV1, SimpleFileSystemProtocol},
        loaded_image::LoadedImageProtocol,
    },
    table::{
        boot::{BootServices, MemoryDescriptor, MemoryType},
        system::SystemTable,
    },
};

const GLOBAL: Guid = guid!("8be4df61-93ca-11d2-aa0d-00e098032b8c");
const SHIM: Guid = guid!("605dab50-e046-4300-abb6-3dd810dd8b23");
const SHIM_LOADER: Guid = guid!("1f492041-fadb-4e59-9e57-7cafe73a55ab");

const SCOUT_PATH: [u16; 11] = wide(b"\\SCOUT.EFI\0");
const SCOUT_SIZE: usize = 23_552;
const SCOUT_SHA256: [u8; 32] = [
    0xd8, 0x31, 0xfe, 0xcc, 0x8c, 0xb0, 0x12, 0xc3, 0xae, 0x5e, 0x0e, 0x8a, 0x31, 0x87, 0x3f, 0x53,
    0xf1, 0x57, 0xa9, 0xb9, 0x4c, 0x08, 0x9d, 0xca, 0xe5, 0x43, 0x6c, 0x27, 0x72, 0x13, 0x69, 0x8d,
];

const fn wide<const N: usize>(ascii: &[u8; N]) -> [u16; N] {
    let mut result = [0; N];
    let mut index = 0;
    while index < N {
        result[index] = ascii[index] as u16;
        index += 1;
    }
    result
}

const SBAT_CSV: &[u8] = b"sbat,1,SBAT Version,sbat,1,https://github.com/rhboot/shim\nstelaobserver,1,Stela,stela-observer,0.1.0,https://github.com/bri1248/stela\n\0";
#[used]
#[unsafe(link_section = ".sbat")]
static SBAT: [u8; SBAT_CSV.len()] = *SBAT_CSV.as_array().unwrap();

// Fedora shim 16.1-7 rejects a raw-empty .data section at file offset zero.
#[used]
#[unsafe(link_section = ".data")]
static DATA_MARKER: u64 = 1;

#[repr(C)]
struct ShimLoader {
    load_image: unsafe extern "efiapi" fn(
        Boolean,
        Handle,
        *const uefi_raw::protocol::device_path::DevicePathProtocol,
        *const u8,
        usize,
        *mut Handle,
    ) -> Status,
    start_image: unsafe extern "efiapi" fn(Handle, *mut usize, *mut *mut u16) -> Status,
}

#[panic_handler]
fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
    unsafe { core::arch::asm!("ud2", options(noreturn, nomem, nostack)) }
}

#[unsafe(no_mangle)]
extern "efiapi" fn efi_main(image: Handle, system: *mut SystemTable) -> Status {
    if system.is_null()
        || unsafe { (*system).boot_services.is_null() || (*system).stdout.is_null() }
        || image.is_null()
    {
        return Status::LOAD_ERROR;
    }

    // Shim retries its default loader for NOT_FOUND and invokes MokManager on
    // SECURITY_VIOLATION. Keep the exact underlying statuses in the receipts.
    let status = match unsafe { launch(image, system) } {
        Ok(status) => status,
        Err(error) => {
            unsafe { report_error(system, error) };
            return Status::LOAD_ERROR;
        }
    };
    if let Err(error) = unsafe { receipt(system, status) } {
        unsafe { report_error(system, error) };
        return Status::ABORTED;
    }
    if status == Status::SUCCESS {
        Status::SUCCESS
    } else {
        Status::ABORTED
    }
}

type Failure = (&'static str, Status);

unsafe fn report_error(system: *mut SystemTable, (stage, status): Failure) {
    let _ = unsafe {
        print(
            system,
            format_args!("Observer {stage}: {status:?} ({:#018x})", status.0),
        )
    };
}

unsafe fn launch(image: Handle, system: *mut SystemTable) -> Result<Status, Failure> {
    let boot = unsafe { (*system).boot_services };
    unsafe {
        print(
            system,
            format_args!("Stela Observer {} | Phase 4E", env!("CARGO_PKG_VERSION")),
        )
        .map_err(|s| ("console error", s))?;
        print(
            system,
            format_args!("Source revision: {}", env!("STELA_OBSERVER_SOURCE")),
        )
        .map_err(|s| ("console error", s))?;
        require_enforcement(system).map_err(|s| ("policy refusal", s))?;
    }

    let mut loader = ptr::null_mut();
    check(unsafe { ((*boot).locate_protocol)(&SHIM_LOADER, ptr::null(), &mut loader) })
        .map_err(|s| ("shim loader unavailable", s))?;
    let loader = NonNull::new(loader.cast::<ShimLoader>())
        .ok_or(("shim loader unavailable", Status::DEVICE_ERROR))?;
    // Require the 16.1 service hooks, even though shim also publishes the protocol.
    if !core::ptr::fn_addr_eq(unsafe { loader.as_ref().load_image }, unsafe {
        (*boot).load_image
    }) || !core::ptr::fn_addr_eq(unsafe { loader.as_ref().start_image }, unsafe {
        (*boot).start_image
    }) {
        return Err(("shim loader inactive", Status::SECURITY_VIOLATION));
    }

    unsafe {
        print(
            system,
            format_args!("Observer policy: SecureBoot=1 SetupMode=0, shim validation enabled"),
        )
        .map_err(|s| ("console error", s))?;
    }

    let loaded =
        unsafe { protocol::<LoadedImageProtocol>(boot, image, &LoadedImageProtocol::GUID) }
            .map_err(|s| ("Scout source error", s))?;
    let device = unsafe { loaded.as_ref().device_handle };
    let mut bytes = [0u8; SCOUT_SIZE + 1];
    unsafe { read_scout(boot, device, &mut bytes) }.map_err(|s| ("Scout file load error", s))?;
    let scout = &bytes[..SCOUT_SIZE];
    if Sha256::digest(scout)[..] != SCOUT_SHA256 {
        return Err(("Scout identity refusal", Status::SECURITY_VIOLATION));
    }

    let mut child = ptr::null_mut();
    // The exact bytes checked above are the bytes shim authenticates. Supplying
    // no path prevents a second read, and this image has no nested-image section.
    let load = unsafe {
        ((*boot).load_image)(
            Boolean::FALSE,
            image,
            ptr::null(),
            scout.as_ptr(),
            scout.len(),
            &mut child,
        )
    };
    if load != Status::SUCCESS {
        if !child.is_null() {
            let cleanup = unsafe { ((*boot).unload_image)(child) };
            if cleanup != Status::SUCCESS {
                let _ = unsafe {
                    print(
                        system,
                        format_args!(
                            "Observer child cleanup error: {cleanup:?} ({:#018x})",
                            cleanup.0
                        ),
                    )
                };
            }
        }
        return Err(("Scout LoadImage error", load));
    }
    if child.is_null() {
        return Err(("Scout child handle error", Status::DEVICE_ERROR));
    }
    // Shim releases the application and child handle on return. Scout returns
    // an EFI status directly and never calls Exit with exit data.
    Ok(unsafe { ((*boot).start_image)(child, ptr::null_mut(), ptr::null_mut()) })
}

unsafe fn receipt(system: *mut SystemTable, status: Status) -> Result<(), Failure> {
    let boot = unsafe { (*system).boot_services };
    unsafe {
        let service_check = check_boot_services(boot);
        let load_receipt = print(
            system,
            format_args!("Observer Scout LoadImage: SUCCESS (0x0000000000000000)"),
        );
        let start_receipt = print(
            system,
            format_args!("Observer Scout StartImage: {status:?} ({:#018x})", status.0),
        );
        service_check.map_err(|s| ("boot services check error", s))?;
        load_receipt
            .and(start_receipt)
            .map_err(|s| ("console error", s))?;
        print(
            system,
            format_args!("Observer boot services: GetMemoryMap and AllocatePool/FreePool OK"),
        )
        .map_err(|s| ("console error", s))?;
        let outcome = if status == Status::SUCCESS {
            "DISCOVERY COMPLETE"
        } else {
            "DISCOVERY REFUSED OR FAILED"
        };
        print(system, format_args!("Observer receipt: {outcome}"))
            .map_err(|s| ("console error", s))?;
    }
    Ok(())
}

unsafe fn require_enforcement(system: *mut SystemTable) -> Result<(), Status> {
    let runtime = unsafe { (*system).runtime_services };
    if runtime.is_null() {
        return Err(Status::DEVICE_ERROR);
    }
    let get = unsafe { (*runtime).get_variable };
    for (name, expected) in [
        (wide(b"SecureBoot\0").as_slice(), 1),
        (wide(b"SetupMode\0").as_slice(), 0),
    ] {
        let (mut size, mut value) = (1, 0);
        check(unsafe {
            get(
                name.as_ptr(),
                &GLOBAL,
                ptr::null_mut(),
                &mut size,
                &mut value,
            )
        })?;
        if size != 1 || value != expected {
            return Err(Status::SECURITY_VIOLATION);
        }
    }
    // Any indication that shim validation was disabled is grounds to refuse.
    for name in [
        wide(b"MokSBState\0").as_slice(),
        wide(b"MokSBStateRT\0").as_slice(),
    ] {
        let (mut size, mut byte) = (1, 0);
        match unsafe { get(name.as_ptr(), &SHIM, ptr::null_mut(), &mut size, &mut byte) } {
            Status::NOT_FOUND => {}
            Status::SUCCESS | Status::BUFFER_TOO_SMALL => return Err(Status::SECURITY_VIOLATION),
            status => return Err(status),
        }
    }
    Ok(())
}

unsafe fn protocol<T>(
    boot: *mut BootServices,
    handle: Handle,
    guid: &Guid,
) -> Result<NonNull<T>, Status> {
    if handle.is_null() {
        return Err(Status::NOT_FOUND);
    }
    let mut result = ptr::null_mut();
    check(unsafe { ((*boot).handle_protocol)(handle, guid, &mut result) })?;
    NonNull::new(result.cast()).ok_or(Status::DEVICE_ERROR)
}

unsafe fn read_scout(
    boot: *mut BootServices,
    device: Handle,
    bytes: &mut [u8; SCOUT_SIZE + 1],
) -> Result<(), Status> {
    let fs = unsafe {
        protocol::<SimpleFileSystemProtocol>(boot, device, &SimpleFileSystemProtocol::GUID)
    }?;
    let mut root = ptr::null_mut();
    check(unsafe { (fs.as_ref().open_volume)(fs.as_ptr(), &mut root) })?;
    let root = NonNull::new(root).ok_or(Status::DEVICE_ERROR)?;
    let mut file = ptr::null_mut();
    let opened = check(unsafe {
        (root.as_ref().open)(
            root.as_ptr(),
            &mut file,
            SCOUT_PATH.as_ptr(),
            FileMode::READ,
            FileAttribute::empty(),
        )
    });
    let result = opened.and_then(|()| {
        let file = NonNull::<FileProtocolV1>::new(file).ok_or(Status::DEVICE_ERROR)?;
        let mut len = bytes.len();
        let read = check(unsafe {
            (file.as_ref().read)(file.as_ptr(), &mut len, bytes.as_mut_ptr().cast())
        });
        let closed = check(unsafe { (file.as_ref().close)(file.as_ptr()) });
        read.and(closed)?;
        if len != SCOUT_SIZE {
            return Err(Status::BAD_BUFFER_SIZE);
        }
        Ok(())
    });
    let closed = check(unsafe { (root.as_ref().close)(root.as_ptr()) });
    result.and(closed)
}

unsafe fn check_boot_services(boot: *mut BootServices) -> Result<(), Status> {
    let (mut bytes, mut key, mut stride, mut version) = (0, 0, 0, 0);
    let map = unsafe {
        ((*boot).get_memory_map)(
            &mut bytes,
            ptr::null_mut(),
            &mut key,
            &mut stride,
            &mut version,
        )
    };
    if map != Status::BUFFER_TOO_SMALL {
        return Err(if map == Status::SUCCESS {
            Status::DEVICE_ERROR
        } else {
            map
        });
    }
    if bytes < size_of::<MemoryDescriptor>() {
        return Err(Status::DEVICE_ERROR);
    }
    let mut scratch = ptr::null_mut();
    check(unsafe { ((*boot).allocate_pool)(MemoryType::LOADER_DATA, 96, &mut scratch) })?;
    let scratch = NonNull::new(scratch).ok_or(Status::DEVICE_ERROR)?;
    check(unsafe { ((*boot).free_pool)(scratch.as_ptr()) })
}

fn check(status: Status) -> Result<(), Status> {
    if status == Status::SUCCESS {
        Ok(())
    } else {
        Err(status)
    }
}

unsafe fn print(system: *mut SystemTable, message: fmt::Arguments<'_>) -> Result<(), Status> {
    struct Line {
        buffer: [u16; 160],
        used: usize,
    }
    impl Write for Line {
        fn write_str(&mut self, text: &str) -> fmt::Result {
            for byte in text.bytes() {
                *self.buffer[..159].get_mut(self.used).ok_or(fmt::Error)? = u16::from(byte);
                self.used += 1;
            }
            Ok(())
        }
    }
    let mut line = Line {
        buffer: [0; 160],
        used: 0,
    };
    write!(line, "{message}\r\n").map_err(|_| Status::BAD_BUFFER_SIZE)?;
    let console = unsafe { (*system).stdout };
    check(unsafe { ((*console).output_string)(console, line.buffer.as_ptr()) })
}
