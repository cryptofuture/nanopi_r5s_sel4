//! RTL8125 MSI-X capability programming (GICv3 ITS doorbell).
//!
//! PCI MSI-X (capability ID 0x11) table is programmed with:
//!   address = GITS_TRANSLATER (0xfd450000 on R5S)
//!   data    = EventID (LPI = 8192 + EventID)
//! DeviceID is the PCIe requester ID; the kernel ITS pre-binds RIDs.

use super::pcie::{conventional_capability, EndpointConfig};

pub const PCI_CAP_ID_MSIX: u8 = 0x11;
pub const R5S_ITS_TRANSLATER: u64 = 0xfd45_0000;
pub const LPI_BASE: u32 = 8192;

/// MSI-X message control bits (offset +2 of the capability).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MsixControl {
    pub table_size: u16,
    pub function_mask: bool,
    pub enable: bool,
}

impl MsixControl {
    /// Decode message-control halfword (PCIe cap+2).
    pub fn from_msg_ctrl(msg_ctrl: u16) -> Self {
        Self {
            table_size: (msg_ctrl & 0x7ff) + 1,
            function_mask: msg_ctrl & (1 << 14) != 0,
            enable: msg_ctrl & (1 << 15) != 0,
        }
    }

    /// Decode capability DWORD (bits 31:16 are message control).
    pub fn decode(cap_dword: u32) -> Self {
        Self::from_msg_ctrl((cap_dword >> 16) as u16)
    }

    /// Message-control halfword (PCIe cap+2).
    pub fn encode_msg_ctrl(&self) -> u16 {
        let mut ctrl = (self.table_size.saturating_sub(1)) & 0x7ff;
        if self.function_mask {
            ctrl |= 1 << 14;
        }
        if self.enable {
            ctrl |= 1 << 15;
        }
        ctrl
    }

    pub fn encode(&self) -> u32 {
        u32::from(self.encode_msg_ctrl()) << 16
    }
}

/// MSI-X table BIR + offset from the capability DWORD at cap+4.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MsixTableBar {
    pub bir: u8,
    pub offset: u32,
}

impl MsixTableBar {
    pub fn decode(value: u32) -> Self {
        Self { bir: (value & 7) as u8, offset: value & !7 }
    }
}

/// One MSI-X table entry (16 bytes): address, data, vector control.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct MsixEntry {
    pub address: u64,
    pub data: u32,
    pub masked: bool,
}

impl MsixEntry {
    pub fn its_event(event: u32) -> Self {
        Self {
            address: R5S_ITS_TRANSLATER,
            data: event,
            masked: true,
        }
    }

    pub fn encode(&self) -> [u32; 4] {
        [
            self.address as u32,
            (self.address >> 32) as u32,
            self.data,
            if self.masked { 1 } else { 0 },
        ]
    }

    pub fn decode(words: [u32; 4]) -> Self {
        Self {
            address: u64::from(words[0]) | (u64::from(words[1]) << 32),
            data: words[2],
            masked: words[3] & 1 != 0,
        }
    }
}

/// LPI INTID for an EventID under the R5S ITS mapping.
pub fn lpi_for_event(event: u32) -> u32 {
    LPI_BASE + event
}

/// EventIDs for a LAN port (0 = LAN1, 1 = LAN2): (rx, tx).
/// MicroKit IRQs: LAN1 8192/8193, LAN2 8194/8195.
pub fn events_for_port(port: u8) -> (u32, u32) {
    let base = u32::from(port) * 2;
    (base, base + 1)
}

/// Program RX/TX MSI-X vectors for one port and enable MSI-X.
/// `table` is the MSI-X table offset in config space (from `MsixTableBar`).
/// BIR is assumed to be the already-mapped BAR the driver owns.
pub fn bringup_msix<E: EndpointConfig>(
    io: &mut E, cap: u16, table_offset: u16, port: u8,
) -> Result<(u32, u32), E::Error> {
    let (rx_event, tx_event) = events_for_port(port);
    program_entry(io, table_offset, 0, &MsixEntry::its_event(rx_event))?;
    program_entry(io, table_offset, 1, &MsixEntry::its_event(tx_event))?;
    enable_msix(io, cap)?;
    Ok((lpi_for_event(rx_event), lpi_for_event(tx_event)))
}

/// Locate MSI-X capability (id 0x11) in conventional config space.
pub fn find_msix<E: EndpointConfig>(io: &mut E) -> Option<u16> {
    let mut read = |offset: u16| io.read_dword(offset).ok();
    conventional_capability(&mut read, PCI_CAP_ID_MSIX)
}

/// Program one MSI-X entry (masked until the queue is armed).
pub fn program_entry<E: EndpointConfig>(
    io: &mut E, table_base: u16, index: u16, entry: &MsixEntry,
) -> Result<(), E::Error> {
    let words = entry.encode();
    let base = table_base.wrapping_add(index.wrapping_mul(16));
    for (i, word) in words.iter().enumerate() {
        io.write_dword(base.wrapping_add(i as u16 * 4), *word)?;
    }
    Ok(())
}

/// Enable MSI-X in the capability (clears function mask, sets enable).
pub fn enable_msix<E: EndpointConfig>(io: &mut E, cap: u16) -> Result<(), E::Error> {
    let control = io.read_dword(cap)?;
    let mut msix = MsixControl::decode(control);
    msix.enable = true;
    msix.function_mask = false;
    io.write_dword(cap, (control & 0xffff) | msix.encode())
}

/// Parse MSI-X control + table BAR from the capability block.
pub fn parse_msix_block(control: u32, table: u32) -> (MsixControl, MsixTableBar) {
    (MsixControl::decode(control), MsixTableBar::decode(table))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encodes_its_doorbell_entry() {
        let e = MsixEntry::its_event(3);
        assert_eq!(e.address, 0xfd45_0000);
        assert_eq!(e.data, 3);
        assert_eq!(e.masked, true);
        let w = e.encode();
        assert_eq!(MsixEntry::decode(w), e);
        assert_eq!(lpi_for_event(3), 8195);
    }

    #[test]
    fn control_roundtrip() {
        let c = MsixControl { table_size: 8, function_mask: true, enable: true };
        let enc = c.encode();
        let dec = MsixControl::decode(enc);
        assert_eq!(dec, c);
        assert_eq!(MsixControl::from_msg_ctrl(c.encode_msg_ctrl()), c);
    }

    #[test]
    fn table_bar_decode() {
        let b = MsixTableBar::decode(0x0000_0024); // bir 4, offset 0x20
        assert_eq!(b.bir, 4);
        assert_eq!(b.offset, 0x20);
    }

    #[test]
    fn finds_capability_in_config_list() {
        // cap list at 0x34 -> 0x50, 0x50 is MSI-X 0x11
        struct Fake;
        impl EndpointConfig for Fake {
            type Error = ();
            fn read_dword(&mut self, offset: u16) -> Result<u32, ()> {
                Ok(match offset {
                    0x34 => 0x50,
                    0x50 => 0x0000_2011, // id 0x11, next 0x20
                    _ => 0,
                })
            }
            fn write_dword(&mut self, _offset: u16, _value: u32) -> Result<(), ()> {
                Ok(())
            }
            fn disable_decode(&mut self) -> Result<(), ()> {
                Ok(())
            }
        }
        assert_eq!(find_msix(&mut Fake), Some(0x50));
    }
}
