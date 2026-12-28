// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{invalid, require};
use std::io::Result;

/// Little-endian, length-delimited cursor. A failed read never advances past EOF.
#[derive(Clone, Copy)]
pub(crate) struct Reader<'a> {
    pub data: &'a [u8],
    pub pos: usize,
}
impl<'a> Reader<'a> {
    pub fn new(data: &'a [u8]) -> Self {
        Self { data, pos: 0 }
    }
    pub fn remaining(&self) -> usize {
        self.data.len() - self.pos
    }
    pub fn take(&mut self, len: usize) -> Result<&'a [u8]> {
        let end = self
            .pos
            .checked_add(len)
            .ok_or_else(|| invalid("wire offset overflow"))?;
        let value = self
            .data
            .get(self.pos..end)
            .ok_or_else(|| invalid("truncated binary field"))?;
        self.pos = end;
        Ok(value)
    }
    pub fn u8(&mut self) -> Result<u8> {
        Ok(self.take(1)?[0])
    }
    pub fn u32(&mut self) -> Result<u32> {
        let b = self.take(4)?;
        Ok(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    pub fn i32(&mut self) -> Result<i32> {
        Ok(self.u32()? as i32)
    }
    pub fn count(&mut self, maximum: usize, minimum_record: usize) -> Result<usize> {
        let n = self.u32()? as usize;
        require(
            n <= maximum && (minimum_record == 0 || n <= self.remaining() / minimum_record),
            "record count exceeds payload or limit",
        )?;
        Ok(n)
    }
    pub fn blob(&mut self, maximum: usize) -> Result<&'a [u8]> {
        let n = self.count(maximum, 1)?;
        self.take(n)
    }
    pub fn finish(&self) -> Result<()> {
        require(self.remaining() == 0, "trailing binary data")
    }
}
