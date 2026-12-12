use super::*;
use alloc::{vec, vec::Vec};
use core::cell::RefCell;

const RSDP: u64 = 0x1000;
const XSDT: u64 = 0x2000;
const TABLE: u64 = 0x3000;
const REGISTERS: u64 = 0xfed9_0000;

fn seal(data: &mut [u8], at: usize) {
    data[at] = 0;
    data[at] = 0u8.wrapping_sub(data.iter().fold(0u8, |sum, byte| sum.wrapping_add(*byte)));
}

fn table(signature: &[u8; 4], length: usize) -> Vec<u8> {
    let mut data = vec![0; length];
    data[..4].copy_from_slice(signature);
    data[4..8].copy_from_slice(&(length as u32).to_le_bytes());
    data
}

struct Firmware {
    root: Vec<u8>,
    directory: Vec<u8>,
    unit: Vec<u8>,
}

impl Firmware {
    fn new(amd: bool) -> Self {
        let mut root = vec![0; HEADER];
        root[..8].copy_from_slice(b"RSD PTR ");
        root[15] = 2;
        root[20..24].copy_from_slice(&(HEADER as u32).to_le_bytes());
        root[24..32].copy_from_slice(&XSDT.to_le_bytes());
        seal(&mut root[..20], 8);
        seal(&mut root, 32);
        let mut directory = table(b"XSDT", HEADER + 8);
        directory[HEADER..].copy_from_slice(&TABLE.to_le_bytes());
        seal(&mut directory, 9);
        let mut unit = if amd {
            let mut data = table(b"IVRS", 72);
            data[8] = 2;
            data[48] = 0x10;
            data[50..52].copy_from_slice(&24u16.to_le_bytes());
            data[54] = 0x40;
            data
        } else {
            let mut data = table(b"DMAR", 64);
            data[36] = 47;
            data[50..52].copy_from_slice(&16u16.to_le_bytes());
            data[52] = 1; // include-all DRHD
            data
        };
        unit[56..64].copy_from_slice(&REGISTERS.to_le_bytes());
        seal(&mut unit, 9);
        Self {
            root,
            directory,
            unit,
        }
    }

    fn read(&self, address: u64, out: &mut [u8]) -> Result<(), Refusal> {
        let data = match address {
            RSDP => &self.root,
            XSDT => &self.directory,
            TABLE => &self.unit,
            _ => return Err(Refusal::FirmwareMemory),
        };
        out.copy_from_slice(data.get(..out.len()).ok_or(Refusal::FirmwareMemory)?);
        Ok(())
    }
}

#[test]
fn active_amd_and_intel_remain_firmware_owned() {
    for (amd, reason) in [
        (true, Refusal::AmdOwnershipUnproven),
        (false, Refusal::IntelOwnershipUnproven),
    ] {
        let firmware = Firmware::new(amd);
        let reads = RefCell::new(Vec::new());
        // Register states from the Phase 3D model, plus inactive and
        // unreadable states. Any attempt even to observe MMIO is recorded.
        let states = if amd {
            [0, 1, 1 | (1 << 12), u64::MAX]
        } else {
            [0, 1 << 31, (1 << 31) | (1 << 26), u32::MAX as u64]
        };
        for control in states {
            let registers = control.to_le_bytes();
            let result = verify(RSDP, |address, bytes| {
                reads.borrow_mut().push((address, bytes.len()));
                if address == REGISTERS + if amd { 0x18 } else { 0x1c } {
                    bytes.copy_from_slice(
                        registers
                            .get(..bytes.len())
                            .ok_or(Refusal::FirmwareMemory)?,
                    );
                    Ok(())
                } else {
                    firmware.read(address, bytes)
                }
            });
            assert_eq!(result.unwrap_err(), reason);
            assert_eq!(
                reads.take(),
                [
                    (RSDP, HEADER),
                    (XSDT, HEADER),
                    (XSDT, HEADER + 8),
                    (TABLE, HEADER),
                    (TABLE, firmware.unit.len())
                ]
            );
        }
    }
}

#[test]
fn incomplete_capture_refuses_at_each_read() {
    use core::cell::Cell;
    for amd in [true, false] {
        let firmware = Firmware::new(amd);
        for fail in 0..5 {
            let index = Cell::new(0);
            let result = verify(RSDP, |address, bytes| {
                let step = index.replace(index.get() + 1);
                if step == fail {
                    Err(Refusal::FirmwareMemory)
                } else {
                    firmware.read(address, bytes)
                }
            });
            assert_eq!(result.unwrap_err(), Refusal::FirmwareMemory);
            assert_eq!(index.get(), fail + 1);
        }
    }
}

#[test]
fn missing_ambiguous_and_corrupt_descriptions_refuse() {
    for amd in [true, false] {
        let mut fw = Firmware::new(amd);
        let refuse = |fw: &Firmware| verify(RSDP, |a, n| fw.read(a, n)).unwrap_err();
        fw.unit[9] ^= 1;
        assert_eq!(
            refuse(&fw),
            if amd {
                Refusal::InvalidIvrs
            } else {
                Refusal::InvalidDmar
            }
        );
        fw.directory = table(b"XSDT", HEADER + 16);
        fw.directory[HEADER..HEADER + 8].copy_from_slice(&TABLE.to_le_bytes());
        fw.directory[HEADER + 8..].copy_from_slice(&TABLE.to_le_bytes());
        seal(&mut fw.directory, 9);
        assert_eq!(refuse(&fw), Refusal::AmbiguousRemapper);
        fw.directory = table(b"XSDT", HEADER);
        seal(&mut fw.directory, 9);
        assert_eq!(refuse(&fw), Refusal::MissingRemapper);
        fw.root[8] ^= 1;
        assert_eq!(refuse(&fw), Refusal::RootTable);
    }
}

/// Hardware events live in process memory. The synthetic terminal callback
/// unwinds to the test harness; native code halts with loader owners retained.
#[test]
fn refusal_precedes_exit_with_multiple_masters_and_pending_work() {
    use core::cell::Cell;
    use std::panic::{AssertUnwindSafe, catch_unwind, panic_any};

    #[derive(Debug, PartialEq)]
    enum Event {
        TableRead(u64),
        Refused(Refusal),
        ExitAttempt,
        FirmwareCompletion(u16),
    }
    struct Requester {
        rid: Option<u16>,
        mastering: bool,
        outstanding: usize,
    }

    for (amd, reason) in [
        (true, Refusal::AmdOwnershipUnproven),
        (false, Refusal::IntelOwnershipUnproven),
    ] {
        let firmware = Firmware::new(amd);
        let events = RefCell::new(Vec::new());
        let firmware_owns_buffers = Cell::new(true);
        let mut sources = [
            Requester {
                rid: Some(0x900),
                mastering: true,
                outstanding: 2,
            },
            Requester {
                rid: None,
                mastering: true,
                outstanding: 1,
            },
            Requester {
                rid: Some(0x901),
                mastering: false,
                outstanding: 1,
            },
        ];
        // The third function has lost BME but still has a pending write.
        let outcome = catch_unwind(AssertUnwindSafe(|| {
            let result = verify(RSDP, |address, buffer| {
                events.borrow_mut().push(Event::TableRead(address));
                firmware.read(address, buffer)
            });
            let _owner = require(result, |why| {
                events.borrow_mut().push(Event::Refused(why));
                panic_any(why)
            });
            events.borrow_mut().push(Event::ExitAttempt);
            firmware_owns_buffers.set(false);
        }));
        assert_eq!(
            outcome.unwrap_err().downcast_ref::<Refusal>(),
            Some(&reason)
        );
        assert_eq!(
            *events.borrow(),
            [
                Event::TableRead(RSDP),
                Event::TableRead(XSDT),
                Event::TableRead(XSDT),
                Event::TableRead(TABLE),
                Event::TableRead(TABLE),
                Event::Refused(reason)
            ]
        );
        // Deliver a delayed completion against the original retained owner.
        for source in &mut sources {
            if let Some(rid) = source.rid
                && source.outstanding != 0
            {
                assert!(firmware_owns_buffers.get());
                source.outstanding -= 1;
                events.borrow_mut().push(Event::FirmwareCompletion(rid));
            }
        }
        assert_eq!(sources.iter().filter(|s| s.mastering).count(), 2);
        assert_eq!(sources.map(|s| s.outstanding), [1, 1, 0]);
    }
}
