#![cfg_attr(target_os = "uefi", no_std)]
#![cfg_attr(target_os = "uefi", no_main)]
#![deny(unsafe_op_in_unsafe_fn)]

mod firmware;
mod pci;
#[cfg(test)]
mod tests;

use core::fmt;
use firmware::{Console, Firmware};
use uefi_raw::{Handle, Status, table::system::SystemTable};

#[cfg(target_os = "uefi")]
const SOURCE: &str = env!("STELA_SCOUT_SOURCE");
#[cfg(not(target_os = "uefi"))]
const SOURCE: &str = "hosted fixture";

#[cfg(target_os = "uefi")]
#[unsafe(no_mangle)]
extern "efiapi" fn efi_main(image: Handle, system: *const SystemTable) -> Status {
    // SAFETY: the UEFI loader supplies its live image handle and system table.
    unsafe { entry(image, system) }
}

#[cfg(target_os = "uefi")]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo<'_>) -> ! {
    // Firmware and discovery errors return Status. Any Rust invariant failure
    // traps rather than falling through to another entry or spinning in firmware.
    unsafe { core::arch::asm!("ud2", options(noreturn, nomem, nostack)) }
}

#[cfg(not(any(target_os = "uefi", test)))]
fn main() {
    compile_error!(
        "Stela Scout is an x86-64 UEFI application. Use cargo test for hosted fixtures."
    );
}

/// # Safety
/// The image handle and all non-null table/protocol pointers are supplied by
/// the calling UEFI environment and remain live until the application returns.
unsafe fn entry(image: Handle, system: *const SystemTable) -> Status {
    let (firmware, console) = match unsafe { Firmware::from_entry(image, system) } {
        Ok(entry) => entry,
        Err(status) => return refusal_status(status),
    };
    let result = discover(&firmware, &console);
    let status = match result {
        Ok(()) => Status::SUCCESS,
        Err(failure) => {
            // The original failure takes priority over any output failure.
            let _ = console.line(format_args!(
                "{} {}: {} ({:?})",
                failure.stage, failure.kind, failure.detail, failure.status
            ));
            failure.status
        }
    };
    let final_output = console.line(format_args!(
        "BOOT SERVICES RETAINED\nGPU OWNERSHIP UNCHANGED\nRETURNING TO FIRMWARE"
    ));
    match (status, final_output) {
        (Status::SUCCESS, Ok(())) => Status::SUCCESS,
        (Status::SUCCESS, Err(error)) => {
            let _ = console.line(format_args!(
                "RETURN FAIL: console output unavailable ({error:?})"
            ));
            refusal_status(error)
        }
        _ => refusal_status(status),
    }
}

fn refusal_status(status: Status) -> Status {
    // A caller using EFI_ERROR must see every failed discovery as a refusal.
    // Keep the original status for stage diagnostics and protocol handling.
    if status.is_error() {
        status
    } else {
        Status::ABORTED
    }
}

#[derive(Clone, Copy)]
struct Failure {
    stage: &'static str,
    kind: &'static str,
    detail: &'static str,
    status: Status,
}

impl Failure {
    fn error(stage: &'static str, detail: &'static str, status: Status) -> Self {
        Self {
            stage,
            kind: "FAIL",
            detail,
            status,
        }
    }

    fn refuse(detail: &'static str, status: Status) -> Self {
        Self {
            stage: "D04",
            kind: "REFUSE",
            detail,
            status,
        }
    }
}

struct Stage<'a> {
    id: &'static str,
    console: &'a Console,
}

impl Stage<'_> {
    fn line(&self, args: fmt::Arguments<'_>) -> Result<(), Failure> {
        self.console
            .line(args)
            .map_err(|status| Failure::error(self.id, "console output unavailable", status))
    }
}

fn discover(firmware: &Firmware, console: &Console) -> Result<(), Failure> {
    Stage { id: "D00", console }.line(format_args!(
        "D00 PASS: EFI entry | Stela Scout {} | discovery-only\nSource revision: {SOURCE}",
        env!("CARGO_PKG_VERSION")
    ))?;
    Stage { id: "D01", console }.line(format_args!(
        "D01 PASS: Firmware console active\nBoot services active. GPU ownership stays with firmware.\nHardware configuration and storage are read-only. No native graphics driver."
    ))?;

    let stage = Stage { id: "D02", console };
    firmware.report_cpu(&stage)?;
    let memory = firmware.memory()?;
    stage.line(format_args!(
        "UEFI memory categories present (4 KiB pages):"
    ))?;
    for (category, pages) in firmware::MEMORY_CATEGORIES.iter().zip(memory.pages) {
        if pages != 0 {
            stage.line(format_args!("  {category:<18} {pages}"))?;
        }
    }
    stage.line(format_args!(
        "DMA isolation unverified. No IOMMU inspection."
    ))?;
    stage.line(format_args!(
        "D02 PASS: CPU and memory discovery | {} descriptors, {} MiB conventional",
        memory.descriptors,
        memory.pages[7] / 256
    ))?;

    let stage = Stage { id: "D03", console };
    let (count, candidates) = pci::discover(firmware, &stage)?;
    stage.line(format_args!(
        "D03 PASS: PCI enumeration | {count} firmware PCI I/O handles"
    ))?;

    let stage = Stage { id: "D04", console };
    let target = candidates.identify()?;
    let profile_comparison = match target.subsystem {
        Some((0x1043, 0x17f3)) if target.revision == 0xc9 => "match",
        Some(_) => "differ",
        None => "subsystem unavailable",
    };
    stage.line(format_args!(
        "Live PCI revision/subsystem vs saved Fedora profile: {profile_comparison}",
    ))?;
    stage.line(format_args!(
        "Saved Fedora reference only: ASUS ROG Ally RC71L, Ryzen Z1,\nRadeon 740M, Phoenix2, GFX1103, four compute units."
    ))?;
    stage.line(format_args!(
        "D04 PASS: Expected AMD display device 1002:15c8 at {}\nDISCOVERY COMPLETE",
        target.address
    ))
}
