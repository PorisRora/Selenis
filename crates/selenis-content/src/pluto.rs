// SPDX-License-Identifier: GPL-3.0-or-later
//! Plain Pluto 5.1 data graphs. No Lua VM, callbacks, bytecode, special
//! persistence or metatables. Table slots are 0-based and may form cycles.
use crate::{invalid, require, wire::Reader};
use std::{
    collections::{HashMap, HashSet},
    io::Result,
};

const MAX_BYTES: usize = 8 << 20;
const MAX_REFERENCED_BYTES: usize = 32 << 20;
/// Upper bound on owned strings while projecting a Lua graph before encoding.
pub const PLUTO_STRING_BUDGET: usize = MAX_BYTES + MAX_REFERENCED_BYTES;
const MAX_STRING: usize = 1 << 20;
const MAX_TABLES: usize = 16_384;
const MAX_ENTRIES: usize = 65_536;
const MAX_PERMANENTS: usize = 4096;
const MAX_IDS: usize = 2 * MAX_ENTRIES + MAX_TABLES + MAX_PERMANENTS + 1;
const DEPTH: usize = 64;

#[derive(Default, Clone, Debug, PartialEq)]
pub enum PlutoValue {
    #[default]
    Nil,
    Bool(bool),
    Number(f64),
    String(Vec<u8>),
    Table(usize),
    Permanent(Box<PlutoValue>),
}
#[derive(Default, Clone, Debug, PartialEq)]
pub struct PlutoGraph {
    pub root: PlutoValue,
    pub tables: Vec<Vec<(PlutoValue, PlutoValue)>>,
}

#[derive(PartialEq, Eq, Hash)]
// The decoder must own keys until it has assembled the graph. During
// encoding that graph is already immutable, so both indices borrow its bytes.
enum Identity<B> {
    Bool(bool),
    Number(u64),
    Bytes(B),
    Table(usize),
    Permanent(Box<Identity<B>>),
}
fn identity<'a, B: From<&'a [u8]>>(value: &'a PlutoValue) -> Result<Identity<B>> {
    Ok(match value {
        PlutoValue::Nil => return Err(invalid("nil Pluto key or value")),
        PlutoValue::Number(n) => {
            require(n.is_finite(), "non-finite Pluto number")?;
            Identity::Number(if *n == 0. { 0 } else { n.to_bits() })
        }
        PlutoValue::String(s) => {
            require(s.len() <= MAX_STRING, "Pluto string too large")?;
            Identity::Bytes(B::from(s.as_slice()))
        }
        PlutoValue::Bool(b) => Identity::Bool(*b),
        PlutoValue::Table(n) => Identity::Table(*n),
        PlutoValue::Permanent(value) => {
            require(scalar(value), "Pluto permanent needs a scalar identifier")?;
            Identity::Permanent(Box::new(identity(value)?))
        }
    })
}
fn scalar(v: &PlutoValue) -> bool {
    matches!(
        v,
        PlutoValue::Bool(_) | PlutoValue::Number(_) | PlutoValue::String(_)
    )
}
fn bytes_owned(v: &PlutoValue) -> usize {
    match v {
        PlutoValue::String(s) => s.len(),
        PlutoValue::Permanent(p) => bytes_owned(p),
        _ => 0,
    }
}

// Wire references are cheap, but the decoded owner stores an independent
// value at each occurrence. Do not emit a graph our own reader must reject.
fn charge_reference(used: &mut usize, value: &PlutoValue) -> Result<()> {
    let cost = bytes_owned(value);
    require(
        cost <= MAX_REFERENCED_BYTES - *used,
        "Pluto referenced values exceed memory budget",
    )?;
    *used += cost;
    Ok(())
}

struct Decoder<'a> {
    r: Reader<'a>,
    width: usize,
    ids: HashMap<u32, Option<PlutoValue>>,
    tables: Vec<Vec<(PlutoValue, PlutoValue)>>,
    entries: usize,
    permanents: usize,
    referenced_bytes: usize,
}
impl Decoder<'_> {
    fn value(&mut self, depth: usize, identifier: bool) -> Result<PlutoValue> {
        let first = self.r.u32()?;
        let id = self.r.u32()?;
        require(first <= 1 && id <= i32::MAX as u32, "invalid Pluto header")?;
        if first == 0 {
            if id == 0 {
                require(!identifier, "nil permanent identifier")?;
                return Ok(PlutoValue::Nil);
            }
            let value = self
                .ids
                .get(&id)
                .and_then(Option::as_ref)
                .ok_or_else(|| invalid("forward Pluto reference"))?;
            require(
                !identifier || scalar(value),
                "non-scalar permanent identifier",
            )?;
            charge_reference(&mut self.referenced_bytes, value)?;
            return Ok(value.clone());
        }
        require(
            id != 0 && self.ids.len() < MAX_IDS && self.ids.insert(id, None).is_none(),
            "invalid Pluto identity",
        )?;
        let kind = self.r.u32()?;
        require(
            !identifier || matches!(kind, 1 | 3 | 4),
            "non-scalar permanent identifier",
        )?;
        let value = match kind {
            1 => {
                let b = self.r.u32()?;
                require(b <= 1, "invalid Pluto boolean")?;
                PlutoValue::Bool(b != 0)
            }
            3 => {
                let bytes = self
                    .r
                    .take(8)?
                    .try_into()
                    .map_err(|_| invalid("invalid Pluto number"))?;
                let value = f64::from_le_bytes(bytes);
                require(value.is_finite(), "non-finite Pluto number")?;
                PlutoValue::Number(value)
            }
            4 => {
                let len = self.r.u32()? as usize;
                require(
                    len <= MAX_STRING && (self.width == 4 || self.r.u32()? == 0),
                    "invalid Pluto string length",
                )?;
                PlutoValue::String(self.r.take(len)?.to_vec())
            }
            5 => {
                require(
                    depth <= DEPTH && self.tables.len() < MAX_TABLES && self.r.u32()? == 0,
                    "invalid table count, depth or special Pluto table",
                )?;
                let index = self.tables.len();
                self.tables.push(Vec::new());
                // Publish the shell before descending, including for cyclic keys.
                self.ids.insert(id, Some(PlutoValue::Table(index)));
                require(
                    self.value(depth + 1, false)? == PlutoValue::Nil,
                    "unsupported Pluto metatable",
                )?;
                let mut keys = HashSet::<Identity<Vec<u8>>>::new();
                loop {
                    let key = self.value(depth + 1, false)?;
                    if key == PlutoValue::Nil {
                        break;
                    }
                    self.entries += 1;
                    require(
                        self.entries <= MAX_ENTRIES && keys.insert(identity(&key)?),
                        "duplicate or excessive Pluto keys",
                    )?;
                    let value = self.value(depth + 1, false)?;
                    require(value != PlutoValue::Nil, "nil Pluto table value")?;
                    self.tables[index].push((key, value));
                }
                return Ok(PlutoValue::Table(index));
            }
            101 => {
                self.permanents += 1;
                require(
                    self.permanents <= MAX_PERMANENTS,
                    "too many Pluto permanents",
                )?;
                PlutoValue::Permanent(Box::new(self.value(depth + 1, true)?))
            }
            _ => return Err(invalid("unsupported Pluto object type")),
        };
        self.ids.insert(id, Some(value.clone()));
        Ok(value)
    }
}
pub fn decode_pluto_with_width(bytes: &[u8], width: usize) -> Result<PlutoGraph> {
    require(
        matches!(width, 4 | 8) && bytes.len() <= MAX_BYTES,
        "invalid Pluto width or size",
    )?;
    let mut decoder = Decoder {
        r: Reader::new(bytes),
        width,
        ids: HashMap::new(),
        tables: Vec::new(),
        entries: 0,
        permanents: 0,
        referenced_bytes: 0,
    };
    let root = decoder.value(1, false)?;
    decoder.r.finish()?;
    Ok(PlutoGraph {
        root,
        tables: decoder.tables,
    })
}
pub fn decode_pluto(bytes: &[u8]) -> Result<PlutoGraph> {
    decode_pluto_with_width(bytes, 8).or_else(|_| decode_pluto_with_width(bytes, 4))
}
pub fn is_native_saved_table(bytes: &[u8]) -> bool {
    if bytes.len() < 32
        || !bytes.starts_with(&1u32.to_le_bytes())
        || &bytes[8..16] != b"\x05\0\0\0\0\0\0\0"
    {
        return false;
    }
    decode_pluto(bytes).is_ok_and(|graph| {
        matches!(graph.root, PlutoValue::Table(_))
            && graph.tables.iter().flatten().all(|(k, v)| {
                !matches!(k, PlutoValue::Permanent(_)) && !matches!(v, PlutoValue::Permanent(_))
            })
    })
}

struct Encoder<'a> {
    wire: Vec<u8>,
    width: usize,
    ids: HashMap<Identity<&'a [u8]>, u32>,
    entries: usize,
    permanents: usize,
    high_water: u32,
    referenced_bytes: usize,
}
impl<'a> Encoder<'a> {
    fn put(&mut self, bytes: &[u8]) -> Result<()> {
        require(
            bytes.len() <= MAX_BYTES - self.wire.len(),
            "Pluto byte limit exceeded",
        )?;
        self.wire.extend_from_slice(bytes);
        Ok(())
    }
    fn word(&mut self, n: u32) -> Result<()> {
        self.put(&n.to_le_bytes())
    }
    fn next_id(high_water: &mut u32) -> Result<u32> {
        *high_water += 1;
        require(*high_water as usize <= MAX_IDS, "too many Pluto objects")?;
        Ok(*high_water)
    }
    fn reference(&mut self, id: u32) -> Result<()> {
        self.word(0)?;
        self.word(id)
    }
    fn header(&mut self, id: u32, kind: u32) -> Result<()> {
        self.word(1)?;
        self.word(id)?;
        self.word(kind)
    }
    fn write_scalar(&mut self, id: u32, v: &PlutoValue) -> Result<()> {
        match v {
            PlutoValue::Bool(b) => {
                self.header(id, 1)?;
                self.word(*b as u32)
            }
            PlutoValue::Number(x) => {
                require(x.is_finite(), "non-finite Pluto number")?;
                self.header(id, 3)?;
                self.put(&x.to_le_bytes())
            }
            PlutoValue::String(bytes) => {
                require(bytes.len() <= MAX_STRING, "oversized Pluto string")?;
                self.header(id, 4)?;
                self.word(bytes.len() as u32)?;
                if self.width == 8 {
                    self.word(0)?;
                }
                self.put(bytes)
            }
            _ => Err(invalid("Pluto scalar required")),
        }
    }
    fn value(&mut self, graph: &'a PlutoGraph, v: &'a PlutoValue, depth: usize) -> Result<()> {
        use std::collections::hash_map::Entry;
        if matches!(v, PlutoValue::Nil) {
            return self.reference(0);
        }
        let id = match self.ids.entry(identity(v)?) {
            Entry::Occupied(existing) => {
                charge_reference(&mut self.referenced_bytes, v)?;
                let id = *existing.get();
                return self.reference(id);
            }
            Entry::Vacant(slot) => *slot.insert(Self::next_id(&mut self.high_water)?),
        };
        match v {
            PlutoValue::Table(index) => {
                require(depth <= DEPTH, "Pluto depth limit")?;
                let table = graph
                    .tables
                    .get(*index)
                    .ok_or_else(|| invalid("missing Pluto table"))?;
                self.header(id, 5)?;
                self.word(0)?;
                self.reference(0)?;
                let mut keys = HashSet::<Identity<&[u8]>>::with_capacity(table.len().min(512));
                for (k, v) in table {
                    self.entries += 1;
                    require(
                        self.entries <= MAX_ENTRIES
                            && !matches!(v, PlutoValue::Nil)
                            && keys.insert(identity(k)?),
                        "invalid or duplicate Pluto entry",
                    )?;
                    self.value(graph, k, depth + 1)?;
                    self.value(graph, v, depth + 1)?;
                }
                self.reference(0)
            }
            PlutoValue::Permanent(key) => {
                self.permanents += 1;
                require(
                    self.permanents <= MAX_PERMANENTS,
                    "too many Pluto permanents",
                )?;
                self.header(id, 101)?;
                let identifier = Self::next_id(&mut self.high_water)?;
                self.write_scalar(identifier, key)
            }
            _ => self.write_scalar(id, v),
        }
    }
}
pub fn encode_pluto(graph: &PlutoGraph, width: usize) -> Result<Vec<u8>> {
    require(
        matches!(width, 4 | 8) && graph.tables.len() <= MAX_TABLES,
        "invalid Pluto width or table count",
    )?;
    let hint = graph
        .tables
        .iter()
        .map(|t| t.len())
        .sum::<usize>()
        .min(4096);
    let mut encoder = Encoder {
        wire: Vec::with_capacity(hint * 32),
        width,
        ids: HashMap::with_capacity(hint),
        entries: 0,
        permanents: 0,
        high_water: 0,
        referenced_bytes: 0,
    };
    encoder.value(graph, &graph.root, 1)?;
    Ok(encoder.wire)
}

#[test]
fn encoder_borrows_binary_keys_and_keeps_cycles_distinct_from_duplicate_entries() {
    use PlutoValue::{Number, String as Bytes, Table};
    let binary = Bytes(vec![0, 255, 254, 0, 32]);
    let identity: Identity<&[u8]> = identity(&binary).unwrap();
    let Identity::Bytes(borrowed) = identity else {
        panic!()
    };
    let Bytes(original) = &binary else { panic!() };
    assert_eq!(borrowed.as_ptr(), original.as_ptr());
    let mut graph = PlutoGraph {
        root: Table(0),
        tables: vec![vec![
            (binary.clone(), Table(0)),
            (Number(4.5), binary.clone()),
        ]],
    };
    for w in [4, 8] {
        let bytes = encode_pluto(&graph, w).unwrap();
        let restored = decode_pluto_with_width(&bytes, w).unwrap();
        assert_eq!(restored, graph);
        assert_eq!(encode_pluto(&restored, w).unwrap(), bytes);
    }
    graph.tables[0].push((binary, Number(1.)));
    assert!(encode_pluto(&graph, 8).is_err());
}
