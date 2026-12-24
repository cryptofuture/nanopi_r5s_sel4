//! RTL8125B interrupt mode 2. The ITS distinguishes ports by requester ID.

use super::{dma::InboundWindow, mac::Registers, pcie::{self, conventional_capability, ConfigIo, DirectEndpoint, EndpointConfig, ProbeError}};

pub const PCI_CAP_ID_MSIX: u8 = 0x11;
pub const R5S_ITS_TRANSLATER: u64 = 0xfd45_0040;
pub const TABLE_BAR: u64 = 0x10000;
const TABLE_BYTES: u32 = 0x4000;
const FUNCTION_MASK: u32 = 1 << 30;
const ENABLE: u32 = 1 << 31;
pub const IRQ_CLEAR: u64 = 0xd00;
pub const IRQ_STATUS: u64 = 0xd04;
pub const IRQ_SET: u64 = 0xd0c;

#[derive(Default)]
pub struct RxDrain {
    masked: u32,
}

impl RxDrain {
    pub fn begin<I: ConfigIo>(&mut self, io: &mut I, bar: u64, vectors: u32) -> Result<(), I::Error> {
        let rx = vectors & 0xffff;
        if self.masked == 0 {
            io.write32(bar + IRQ_CLEAR, rx)?;
            self.masked = rx;
        }
        io.write32(bar + IRQ_STATUS, rx)
    }

    pub fn rearm<I: ConfigIo>(&mut self, io: &mut I, bar: u64) -> Result<bool, I::Error> {
        if self.masked == 0 { return Ok(false); }
        io.write32(bar + IRQ_SET, self.masked)?;
        self.masked = 0;
        Ok(true)
    }
}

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

pub fn find_msix<E: EndpointConfig>(io: &mut E) -> Option<u16> {
    conventional_capability(|offset| io.read_dword(offset).ok(), PCI_CAP_ID_MSIX)
        .filter(|&cap| cap <= 0xf4)
}

pub fn vector_mask(rx: usize, tx: usize) -> Option<u32> {
    if !matches!(rx, 1 | 2 | 4) || !matches!(tx, 1 | 2) { return None; }
    Some(((1 << rx) - 1) | (1 << 16) | if tx == 2 { 1 << 18 } else { 0 })
}

fn table_offset(control: u32, table: u32, pba: u32) -> Option<u64> {
    let count = MsixControl::decode(control).table_size;
    let table = MsixTableBar::decode(table);
    let pba = MsixTableBar::decode(pba);
    if count != 32 || table.bir != 4 || pba.bir != 4
        || table.offset > 4096 - 512 || pba.offset > TABLE_BYTES - 8
        || (pba.offset < table.offset + 512 && table.offset < pba.offset + 8) {
        return None;
    }
    Some(u64::from(table.offset))
}

fn program_table<I: ConfigIo>(io: &mut I, base: u64, vectors: u32) -> Result<(), ProbeError<I::Error>> {
    for index in 0..32 {
        let entry = base + index * 16;
        let selected = vectors & (1 << index) != 0;
        let mut words = MsixEntry::its_event(u32::from(index >= 16)).encode();
        if selected { words[3] = 0; }
        io.write32(entry + 12, 1).map_err(ProbeError::Io)?;
        if selected {
            for (i, word) in words.iter().enumerate() {
                io.write32(entry + i as u64 * 4, *word).map_err(ProbeError::Io)?;
            }
        }
        for (i, word) in words.iter().enumerate() {
            if (selected || i == 3) && io.read32(entry + i as u64 * 4).map_err(ProbeError::Io)? != *word {
                return Err(ProbeError::InvalidLayout);
            }
        }
    }
    Ok(())
}

fn set_mode<I: Registers>(io: &mut I, bar: u64, enable: bool) -> Result<(), ProbeError<I::Error>> {
    let current = io.read8(bar + 0x34).map_err(ProbeError::Io)?;
    let mode = (current & !1) | u8::from(enable);
    if mode == current { return Ok(()); }
    // INT_CFG0 is configured inside the RTL8125B Cfg9346 write window.
    io.write8(bar + 0x50, 0xc0).map_err(ProbeError::Io)?;
    let written = io.write8(bar + 0x34, mode);
    io.write8(bar + 0x50, 0).map_err(ProbeError::Io)?;
    written.map_err(ProbeError::Io)?;
    if io.read8(bar + 0x50).map_err(ProbeError::Io)? & 0xc0 != 0
        || io.read8(bar + 0x34).map_err(ProbeError::Io)? & 1 != mode & 1 {
        return Err(ProbeError::InvalidLayout);
    }
    Ok(())
}

fn write_table<I: ConfigIo>(io: &mut I, dbi: u64, table: u64, offset: u64, vectors: u32)
    -> Result<(), ProbeError<I::Error>>
{
    // Borrow the idle CFG window for one aligned translation. BAR2 stays live in region 0.
    let atu = dbi + 0x300200;
    let result = pcie::map_outbound(io, atu, table, table, 0x10000)
        .and_then(|()| program_table(io, table + offset, vectors));
    pcie::set_enabled(io, atu + 4, false)?;
    result
}

pub fn prepare<I: Registers>(ep: &mut DirectEndpoint<'_, I>, bar: u64, rx: usize, tx: usize)
    -> Result<(u32, u32), ProbeError<I::Error>>
{
    let Some(cap) = find_msix(ep) else { return Ok((0, 1)); };
    let ctrl = ep.read_dword(cap)?;
    if ep.read_dword(4)? & 7 != 2 || ctrl & ENABLE != 0 {
        return Err(ProbeError::InvalidLayout);
    }
    if let Some(msi) = conventional_capability(|off| ep.read_dword(off).ok(), 5) {
        if ep.read_dword(msi)? & (1 << 16) != 0 { return Err(ProbeError::InvalidLayout); }
    }
    let Some(offset) = table_offset(ctrl, ep.read_dword(cap + 4)?, ep.read_dword(cap + 8)?) else {
        return Ok((0, 2));
    };
    let vectors = vector_mask(rx, tx).ok_or(ProbeError::InvalidLayout)?;
    let table = bar + TABLE_BAR;
    let low = ep.read_dword(0x20)?;
    if low & !15 != table as u32 || !matches!(low & 7, 0 | 4) || (low & 6 == 4 && ep.read_dword(0x24)? != 0) {
        return Err(ProbeError::InvalidLayout);
    }
    let region = ep.dbi + 0x300304;
    if ep.io.read32(region).map_err(ProbeError::Io)? & ENABLE != 0 {
        return Err(ProbeError::InvalidLayout);
    }
    let mut stage = 3;
    let setup = (|| {
        let page = R5S_ITS_TRANSLATER & !0xfff;
        let window = InboundWindow { physical: page, bus: page, size: 4096 };
        match pcie::map_inbound_region(ep.io, ep.dbi, &window, 1) {
            Err(ProbeError::InboundAlignment) => {
                pcie::map_inbound_region(ep.io, ep.dbi, &InboundWindow { size: 65536, ..window }, 1)?;
            }
            result => { result?; }
        }
        stage = 4;
        ep.write_dword(cap, ctrl | FUNCTION_MASK | ENABLE)?;
        if ep.read_dword(cap)? != ctrl | FUNCTION_MASK | ENABLE { return Err(ProbeError::InvalidLayout); }
        stage = 5;
        write_table(ep.io, ep.dbi, table, offset, vectors)?;
        stage = 6;
        set_mode(ep.io, bar, true)?;
        ep.io.write32(bar + IRQ_CLEAR, u32::MAX).map_err(ProbeError::Io)?;
        ep.io.write32(bar + IRQ_STATUS, u32::MAX).map_err(ProbeError::Io)?;
        stage = 7;
        ep.write_dword(cap, (ctrl | ENABLE) & !FUNCTION_MASK)?;
        if ep.read_dword(cap)? != (ctrl | ENABLE) & !FUNCTION_MASK { return Err(ProbeError::InvalidLayout); }
        Ok(())
    })();
    match setup {
        Ok(()) => Ok((vectors, 0)),
        Err(error) => {
            disable(ep, bar, cap)?;
            if matches!(error, ProbeError::Io(_)) { return Err(error); }
            if ep.read_dword(4)? & 7 != 2 || ep.io.read32(bar + 0x38).map_err(ProbeError::Io)? != 0
                || ep.io.read8(bar + 0x50).map_err(ProbeError::Io)? & 0xc0 != 0 {
                return Err(ProbeError::InvalidLayout);
            }
            Ok((0, stage))
        }
    }
}

fn disable<I: Registers>(ep: &mut DirectEndpoint<'_, I>, bar: u64, cap: u16) -> Result<(), ProbeError<I::Error>> {
    ep.io.write32(bar + IRQ_CLEAR, u32::MAX).map_err(ProbeError::Io)?;
    let ctrl = ep.read_dword(cap)?;
    ep.write_dword(cap, (ctrl | FUNCTION_MASK) & !ENABLE)?;
    if ep.read_dword(cap)? & ENABLE != 0 { return Err(ProbeError::InvalidLayout); }
    set_mode(ep.io, bar, false)?;
    pcie::set_enabled(ep.io, ep.dbi + 0x300304, false)
}

pub fn stop<I: Registers>(ep: &mut DirectEndpoint<'_, I>, bar: u64) -> Result<(), ProbeError<I::Error>> {
    let cap = find_msix(ep).ok_or(ProbeError::InvalidLayout)?;
    disable(ep, bar, cap)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rx_burst_masks_only_rx_and_rearms_once() {
        extern crate std;
        const BAR: u64 = 0xf4200000;
        struct Trace(std::vec::Vec<(u64, u32)>, bool);
        impl ConfigIo for Trace {
            type Error = ();
            fn read32(&mut self, _: u64) -> Result<u32, ()> { unreachable!() }
            fn write32(&mut self, addr: u64, bits: u32) -> Result<(), ()> {
                if self.1 { return Err(()); }
                self.0.push((addr - BAR, bits));
                Ok(())
            }
            fn delay_us(&mut self, _: u32) {}
        }
        for queues in [1, 2, 4] {
            let mut io = Trace(std::vec::Vec::new(), false);
            let mut drain = RxDrain::default();
            let vectors = vector_mask(queues, 2).unwrap();
            let rx = (1 << queues) - 1;
            assert_eq!(drain.rearm(&mut io, BAR), Ok(false));
            drain.begin(&mut io, BAR, vectors).unwrap();
            drain.begin(&mut io, BAR, vectors).unwrap();
            assert_eq!(io.0, [(IRQ_CLEAR, rx), (IRQ_STATUS, rx), (IRQ_STATUS, rx)]);
            io.1 = true;
            assert_eq!(drain.rearm(&mut io, BAR), Err(()));
            io.1 = false;
            assert_eq!(drain.rearm(&mut io, BAR), Ok(true));
            assert_eq!(drain.rearm(&mut io, BAR), Ok(false));
            assert_eq!(&io.0[3..], &[(IRQ_SET, rx)]);
        }
    }

    #[test]
    fn aligned_windows_and_locked_mac_start_or_roll_back_before_bus_master() {
        extern crate std;
        use std::collections::BTreeMap;
        const DBI: u64 = 0x3c0000000;
        const CFG: u64 = 0xf4000000;
        const BAR: u64 = 0xf4200000;
        const TABLE: u64 = BAR + TABLE_BAR;
        const ATU: u64 = DBI + 0x300000;
        struct Model {
            regs: BTreeMap<u64, u32>,
            fail: u32,
        }
        impl ConfigIo for Model {
            type Error = ();
            fn read32(&mut self, addr: u64) -> Result<u32, ()> {
                if addr == DBI + 0x900 { return Ok(u32::MAX); }
                if addr == TABLE && self.fail == 5 { return Ok(0); }
                Ok(*self.regs.get(&addr).unwrap_or(&0))
            }
            fn write32(&mut self, addr: u64, mut value: u32) -> Result<(), ()> {
                if addr == ATU + 0x10 || addr == ATU + 0x210 || addr == ATU + 0x310 {
                    value |= 0xffff;
                }
                if (TABLE..TABLE+512).contains(&addr) {
                    assert_eq!(self.regs[&(ATU + 0x204)], ENABLE);
                    assert_eq!(self.regs[&(ATU + 0x208)], TABLE as u32);
                    assert_eq!(self.regs[&(ATU + 0x210)], TABLE as u32 + 0xffff);
                    assert_eq!(self.regs[&(CFG + 0xb0)] & (ENABLE | FUNCTION_MASK), ENABLE | FUNCTION_MASK);
                }
                if addr == ATU + 0x304 && self.fail == 3 && value != 0 { return Ok(()); }
                if addr == CFG + 0xb0 && self.fail == 7 && value & FUNCTION_MASK == 0 { return Ok(()); }
                assert_ne!(addr, CFG + 4);
                self.regs.insert(addr, value);
                Ok(())
            }
            fn delay_us(&mut self, _: u32) {}
        }
        impl Registers for Model {
            fn read8(&mut self, addr: u64) -> Result<u8, ()> { Ok(self.read32(addr)? as u8) }
            fn write8(&mut self, addr: u64, value: u8) -> Result<(), ()> {
                if addr == BAR + 0x34 {
                    assert_eq!(self.regs[&(BAR + 0x50)], 0xc0);
                    if self.fail == 6 { return Ok(()); }
                }
                self.write32(addr, value.into())
            }
            fn read16(&mut self, _: u64) -> Result<u16, ()> { unreachable!() }
            fn write16(&mut self, _: u64, _: u16) -> Result<(), ()> { unreachable!() }
        }
        for fail in [0, 3, 5, 6, 7] {
            let mut io = Model { fail, regs: BTreeMap::from([
                (CFG + 4, 2), (CFG + 0x34, 0xb0), (CFG + 0xb0, 0x001f0011),
                (CFG + 0xb4, 4), (CFG + 0xb8, 0x804), (CFG + 0x20, TABLE as u32 | 4),
            ]) };
            assert_eq!(pcie::map_memory(&mut io, DBI, BAR, BAR, 0x14000), Err(ProbeError::InvalidLayout));
            pcie::map_memory(&mut io, DBI, BAR, BAR, 0x10000).unwrap();
            let mut ep = DirectEndpoint { io: &mut io, dbi: DBI, config_aperture: (CFG, 0x100000), buses: (0, 15) };
            let result = prepare(&mut ep, BAR, 1, 2).unwrap();
            if fail == 0 {
                assert_eq!(result, (0x50001, 0));
                assert_eq!(ep.io.read8(BAR + 0x34), Ok(1));
                assert_eq!(ep.io.read8(BAR + 0x50), Ok(0));
                stop(&mut ep, BAR).unwrap();
            } else {
                assert_eq!(result, (0, fail));
            }
            assert_eq!(io.read8(BAR + 0x34), Ok(0));
            assert_eq!(io.read8(BAR + 0x50), Ok(0));
            assert_eq!(io.regs[&(CFG + 0xb0)] & ENABLE, 0);
            assert_eq!(io.regs[&(ATU + 0x304)], 0);
            assert_eq!(io.regs[&(ATU + 0x204)], 0);
            assert_eq!(io.regs[&(ATU + 4)], ENABLE);
            assert_eq!(io.regs[&(ATU + 0x10)], BAR as u32 + 0xffff);
        }
    }

    #[test]
    fn rejects_unmapped_or_overlapping_structures() {
        let control = 31 << 16;
        assert_eq!(table_offset(control, 4, 0x804), Some(0));
        for (ctrl, table, pba) in [(0, 4, 0x804), (control, 2, 0x804), (control, 4, 0x802),
            (control, 4, 0x104), (control, 0xe0c, 4), (control, 4, 0x4004)] {
            assert_eq!(table_offset(ctrl, table, pba), None);
        }
        assert_eq!(vector_mask(3, 1), None);
        assert_eq!(vector_mask(1, 1), Some(0x10001));
    }

    #[test]
    fn writes_only_selected_vectors_under_mask_and_checks_readback() {
        const BASE: u64 = 0xf4210000;
        struct Table([u32; 128], bool);
        impl ConfigIo for Table {
            type Error = ();
            fn read32(&mut self, addr: u64) -> Result<u32, ()> {
                Ok(self.0[((addr - BASE) / 4) as usize] ^ u32::from(self.1))
            }
            fn write32(&mut self, addr: u64, value: u32) -> Result<(), ()> {
                let i = ((addr - BASE) / 4) as usize;
                if i % 4 != 3 { assert_eq!(self.0[i | 3], 1); }
                self.0[i] = value;
                Ok(())
            }
            fn delay_us(&mut self, _: u32) {}
        }
        let mut table = Table([0; 128], false);
        let vectors = vector_mask(4, 2).unwrap();
        program_table(&mut table, BASE, vectors).unwrap();
        for (index, words) in table.0.chunks_exact(4).enumerate() {
            match index {
                0..=3 => assert_eq!(words, [0xfd450040, 0, 0, 0]),
                16 | 18 => assert_eq!(words, [0xfd450040, 0, 1, 0]),
                _ => assert_eq!(words, [0, 0, 0, 1]),
            }
        }
        table.1 = true;
        assert_eq!(program_table(&mut table, BASE, vectors), Err(ProbeError::InvalidLayout));
    }

    #[test]
    fn encodes_its_doorbell_entry() {
        let e = MsixEntry::its_event(3);
        assert_eq!(e.address, 0xfd45_0040);
        assert_eq!(e.data, 3);
        assert_eq!(e.masked, true);
        let w = e.encode();
        assert_eq!(MsixEntry::decode(w), e);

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
