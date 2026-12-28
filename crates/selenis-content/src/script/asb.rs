// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;
use crate::{
    c_prefix, invalid, lossless_text, require, resource_key, wire::Reader, MAX_BLOCKS, MAX_LABELS,
    MAX_SCRIPT_BYTES,
};

fn text(
    r: &mut Reader<'_>,
    is_value: bool,
    opaque_names: bool,
    reserved: Option<&str>,
) -> Result<String> {
    let raw = r.blob(if is_value { 16 << 10 } else { 128 })?;
    require(r.u8()? == 0, "ASB field lacks final NUL")?;
    let value = c_prefix(raw);
    if !is_value {
        require(!value.is_empty(), "empty ASB identifier")?;
        if reserved.is_some_and(|s| s.as_bytes() == value) {
            return Ok(lossless_text(value));
        }
    }
    require(
        value
            .iter()
            .all(|&b| !b.is_ascii_control() || (is_value && matches!(b, b'\t' | b'\r' | b'\n'))),
        "control character in ASB field",
    )?;
    if !is_value && opaque_names {
        Ok(lossless_text(value))
    } else {
        EngineCharset::Utf8.decode(value)
    }
}

pub fn decode_asb(bytes: &[u8], source: &str) -> Result<ScriptDocument> {
    parse(bytes, source, false)
}
/// Native packages may contain opaque identifier bytes. Parameter values
/// retain the ASB UTF-8 text contract, independently of the IET charset.
pub fn decode_asb_preserving_identifiers(bytes: &[u8], source: &str) -> Result<ScriptDocument> {
    parse(bytes, source, true)
}
fn parse(bytes: &[u8], source: &str, opaque: bool) -> Result<ScriptDocument> {
    require(
        bytes.len() <= MAX_SCRIPT_BYTES && bytes.starts_with(b"ASB\0\0"),
        "invalid ASB header or size",
    )?;
    require(source.is_ascii(), "ASB source key must be printable ASCII")?;
    let mut doc = ScriptDocument {
        source: resource_key(source)?,
        ..Default::default()
    };
    let mut reader = Reader::new(bytes);
    reader.take(5)?;
    doc.serialized_record_count = reader.count(MAX_BLOCKS, 10)?;
    let mut payload = doc.source.len();
    for i in 0..doc.serialized_record_count {
        let pos = reader.pos;
        let mut record = || -> Result<()> {
            let kind = reader.u32()?;
            require(kind <= 1, "unsupported ASB kind")?;
            let name = text(
                &mut reader,
                false,
                opaque,
                (kind == 0).then_some(CONDITIONAL_GOTO_NAME),
            )?;
            if kind == 1 {
                if !doc.labels.contains_key(&name) {
                    require(doc.labels.len() < MAX_LABELS, "too many ASB labels")?;
                    payload += name.len();
                }
                doc.labels.insert(name, doc.blocks.len());
            } else {
                let line = reader.i32()?;
                require(line >= -1, "invalid ASB source line")?;
                let count = reader.count(128, 11)?;
                let conditional = matches!(
                    name.as_str(),
                    "if" | "elseif" | "loop" | CONDITIONAL_GOTO_NAME
                );
                let mut tag = ScriptTag {
                    name,
                    line,
                    source: doc.source.clone(),
                    ..Default::default()
                };
                let mut size = tag.source.len() + tag.name.len();
                for _ in 0..count {
                    let key = text(
                        &mut reader,
                        false,
                        opaque,
                        conditional.then_some(CONDITIONAL_INDEX_KEY),
                    )?;
                    let value = text(&mut reader, true, false, None)?;
                    if let std::collections::btree_map::Entry::Vacant(slot) =
                        tag.parameters.entry(key)
                    {
                        require(
                            value.bytes().take_while(|&b| b == b'$').count() <= 32,
                            "ASB dollar prefix exceeds 32 passes",
                        )?;
                        size += slot.key().len() + value.len();
                        require(size <= 64 << 10, "ASB block exceeds 64 KiB")?;
                        slot.insert(value);
                    }
                }
                payload += size;
                doc.record_offsets.push(pos);
                doc.blocks.push(tag);
            }
            require(payload <= 16 << 20, "ASB decoded data exceeds 16 MiB")
        };
        record().map_err(|e| invalid(format!("{source} ASB record {i} at byte {pos}: {e}")))?;
    }
    reader.finish()?;
    Ok(doc)
}
