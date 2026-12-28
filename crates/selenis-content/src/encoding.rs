// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{c_prefix, invalid, require, MAX_SCRIPT_BYTES};
use encoding_rs::{Encoding, EUC_JP, ISO_2022_JP, SHIFT_JIS, UTF_8};
use std::io::{Error, Result};

#[derive(Default, Clone, Copy, Debug, PartialEq, Eq, Hash)]
#[repr(i32)]
pub enum EngineCharset {
    Cp932 = 0,
    #[default]
    Utf8 = 2,
}
impl TryFrom<i32> for EngineCharset {
    type Error = Error;
    fn try_from(n: i32) -> Result<Self> {
        match n {
            0 => Ok(Self::Cp932),
            2 => Ok(Self::Utf8),
            _ => Err(invalid("expected charset 0 or 2")),
        }
    }
}
impl EngineCharset {
    fn encoding(self) -> &'static Encoding {
        match self {
            Self::Utf8 => UTF_8,
            Self::Cp932 => SHIFT_JIS,
        }
    }
    pub fn decode(self, source: &[u8]) -> Result<String> {
        engine_to_utf8(self, source)
    }
    pub fn encode(self, text: &str) -> Result<Vec<u8>> {
        engine_from_utf8(self, text)
    }
}
fn codec(name: &str) -> Result<&'static Encoding> {
    match name {
        "sjis" | "cp932" => Ok(SHIFT_JIS),
        "utf8" => Ok(UTF_8),
        "jis" => Ok(ISO_2022_JP),
        "euc" => Ok(EUC_JP),
        _ => Err(invalid("unsupported encoding name")),
    }
}
fn check(len: usize) -> Result<()> {
    require(
        len <= MAX_SCRIPT_BYTES,
        "text conversion exceeds byte budget",
    )
}

pub fn convert_encoding(from: &str, to: &str, input: &[u8]) -> Result<Vec<u8>> {
    check(input.len())?;
    let (from, to) = (codec(from)?, codec(to)?);
    if from == to {
        return Ok(input.to_vec());
    }
    let text = from
        .decode_without_bom_handling_and_without_replacement(input)
        .ok_or_else(|| invalid("invalid text in source encoding"))?;
    check(text.len())?;
    let (output, _, errors) = to.encode(&text);
    require(!errors, "text cannot be represented in target encoding")?;
    check(output.len())?;
    Ok(output.into_owned())
}
pub fn engine_to_utf8(charset: EngineCharset, source: &[u8]) -> Result<String> {
    check(source.len())?;
    let text = charset
        .encoding()
        .decode_without_bom_handling_and_without_replacement(source)
        .ok_or_else(|| invalid("invalid encoded input"))?;
    check(text.len())?;
    Ok(text.into_owned())
}
pub fn engine_from_utf8(charset: EngineCharset, source: &str) -> Result<Vec<u8>> {
    check(source.len())?;
    let (data, _, errors) = charset.encoding().encode(source);
    require(!errors, "unrepresentable text in engine charset")?;
    check(data.len())?;
    Ok(data.into_owned())
}
fn multibyte(charset: EngineCharset, byte: u8) -> bool {
    match charset {
        EngineCharset::Cp932 => matches!(byte, 0x81..=0x9f | 0xe0..=0xfc),
        EngineCharset::Utf8 => byte >= 0x80,
    }
}
/// The byte-oriented script utilities size a character from the lead byte.
/// Strict validation and Unicode conversion are separate operations.
pub fn engine_character_size(charset: EngineCharset, source: &[u8], at: usize) -> Result<usize> {
    require(at <= source.len(), "character offset outside input")?;
    if at == source.len() || source[at] == 0 {
        return Ok(0);
    }
    let lead = source[at];
    let n = if !multibyte(charset, lead) {
        1
    } else if charset == EngineCharset::Cp932 {
        2
    } else {
        lead.leading_ones() as usize
    };
    require(
        n <= source.len() - at && !source[at..at + n].contains(&0),
        "truncated character span",
    )?;
    Ok(n)
}
pub fn engine_multibyte_index(charset: EngineCharset, bytes: &[u8], index: i32) -> Result<i32> {
    if index < 0 {
        return Ok(-1);
    }
    let mut at = 0;
    let index = index as usize;
    while at < bytes.len() && bytes[at] != 0 {
        let n = engine_character_size(charset, bytes, at)?;
        if index < at + n {
            return Ok(if multibyte(charset, bytes[at]) {
                (index - at + 1) as i32
            } else {
                0
            });
        }
        at += n;
    }
    Ok(-1)
}
pub fn engine_string_length(charset: EngineCharset, bytes: &[u8]) -> Result<usize> {
    check(bytes.len())?;
    let (mut count, mut at) = (0, 0);
    while at < bytes.len() && bytes[at] != 0 {
        at += engine_character_size(charset, bytes, at)?;
        count += 1;
    }
    Ok(count)
}
pub fn engine_substring(
    charset: EngineCharset,
    bytes: &[u8],
    position: i32,
    count: i32,
) -> Result<Vec<u8>> {
    check(bytes.len())?;
    let bytes = c_prefix(bytes);
    let jump = |mut at: usize, mut n: i32| -> Result<usize> {
        while at < bytes.len() && n != 0 {
            at += engine_character_size(charset, bytes, at)?;
            if n > 0 {
                n -= 1;
            }
        }
        Ok(at)
    };
    let begin = jump(0, position)?;
    Ok(bytes[begin..jump(begin, count)?].to_vec())
}
pub fn engine_explode(
    charset: EngineCharset,
    bytes: &[u8],
    delimiter: &[u8],
    skip: &[u8],
) -> Result<Vec<Vec<u8>>> {
    check(bytes.len())?;
    let bytes = c_prefix(bytes);
    let delimiter = c_prefix(delimiter);
    require(!delimiter.is_empty(), "empty delimiter")?;
    let mut parts = Vec::new();
    let mut current = Vec::new();
    let mut at = 0;
    while at < bytes.len() {
        let n = delimiter.len().min(bytes.len() - at);
        if skip.contains(&bytes[at]) {
            at += 1;
            require(at < bytes.len(), "dangling split escape")?;
            if bytes[at] != b'\n' {
                current.push(bytes[at]);
                at += 1;
            }
        } else if bytes[at..at + n] == delimiter[..n] {
            require(parts.len() < 4095, "too many split parts")?;
            parts.push(std::mem::take(&mut current));
            at += n;
        } else {
            let span = engine_character_size(charset, bytes, at)?;
            current.extend_from_slice(&bytes[at..at + span]);
            at += span;
        }
    }
    parts.push(current);
    Ok(parts)
}

/// Reversible transport for Lua and native BOW strings, which are byte sequences.
/// The private tag is escaped when it occurs literally, including as valid UTF-8.
const RAW: &str = "\u{f0000}\u{f0001}";
pub fn lossless_text(bytes: &[u8]) -> String {
    if let Ok(s) = std::str::from_utf8(bytes) {
        if !s.starts_with(RAW) {
            return s.to_owned();
        }
    }
    let mut text = String::from(RAW);
    text.reserve(bytes.len().saturating_mul(3));
    for &b in bytes {
        // The full byte range fits in BMP private use characters.
        if let Some(c) = char::from_u32(0xe000 + u32::from(b)) {
            text.push(c);
        }
    }
    text
}
pub fn lossless_bytes(text: &str) -> Vec<u8> {
    wire_bytes(text).into_owned()
}

// Normal text can be written directly. Only escaped raw engine bytes
// require reconstruction; literal Unicode private-use markers are preserved.
pub(crate) fn wire_bytes(text: &str) -> std::borrow::Cow<'_, [u8]> {
    if let Some(raw) = text.strip_prefix(RAW) {
        if raw.chars().all(|c| ('\u{e000}'..='\u{e0ff}').contains(&c)) {
            return std::borrow::Cow::Owned(
                raw.chars().map(|c| (u32::from(c) - 0xe000) as u8).collect(),
            );
        }
    }
    std::borrow::Cow::Borrowed(text.as_bytes())
}
