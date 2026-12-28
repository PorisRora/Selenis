// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;
use flate2::{Decompress, FlushDecompress, Status};
use zlib_rs::{Deflate, DeflateFlush};

pub fn is_native_bow_magic(bytes: &[u8], expected_magic: &str) -> bool {
    if bytes.len() < 16 || &bytes[..4] != expected_magic.as_bytes() {
        return false;
    }
    let mut r = Reader::new(&bytes[4..]);
    r.u32().is_ok_and(|version| version == BOW_VERSION)
        && r.u32()
            .is_ok_and(|size| (8..=MAX_RAW).contains(&(size as usize)))
}

fn unpack(data: &[u8], expected: &str) -> Result<Vec<u8>> {
    require(
        is_native_bow_magic(data, expected),
        "invalid BOW header, version or size",
    )?;
    let size = Reader::new(&data[8..]).u32()? as usize;
    let mut decoder = Decompress::new(true);
    let mut raw = vec![0u8; size + 1];
    let status = decoder
        .decompress(&data[12..], &mut raw, FlushDecompress::Finish)
        .map_err(|_| invalid("BOW zlib decompression failed"))?;
    require(
        status == Status::StreamEnd
            && decoder.total_out() == size as u64
            && decoder.total_in() == (data.len() - 12) as u64,
        "incomplete or oversized BOW payload",
    )?;
    raw.truncate(size);
    Ok(raw)
}
fn unique_tags(tags: &[(u32, u32)]) -> Result<()> {
    if tags.len() <= 16 {
        for (i, (id, _)) in tags.iter().enumerate() {
            require(
                !tags[..i].iter().any(|(k, _)| k == id),
                "duplicate BOW field",
            )?;
        }
    } else {
        let mut keys = BTreeSet::new();
        require(
            tags.iter().all(|(k, _)| keys.insert(*k)),
            "duplicate BOW field",
        )?;
    }
    Ok(())
}
pub fn decode_bow_archive(bytes: &[u8], expected_magic: &str) -> Result<BowSaveArchive> {
    let raw = unpack(bytes, expected_magic)?;
    let end = raw.len() - 4;
    let tail = Reader::new(&raw[end..]).u32()? as usize;
    require(tail <= end - 4, "invalid BOW frame table offset")?;
    let mut table = Reader::new(&raw[tail..end]);
    let count = table.count(MAX_COUNT, 8)?;
    require(count != 0, "missing BOW root frame")?;
    let mut frames = Vec::with_capacity(count);
    for _ in 0..count {
        let offset = table.u32()?;
        require(offset as usize <= tail, "BOW frame offset outside payload")?;
        let count = table.count(MAX_COUNT, 8)?;
        let mut tags = Vec::with_capacity(count);
        for _ in 0..count {
            let tag = table.u32()?;
            let offset = table.u32()?;
            require(offset as usize <= tail, "BOW tag outside payload")?;
            tags.push((tag, offset));
        }
        unique_tags(&tags)?;
        frames.push(BowSubframe {
            rel_offset: offset,
            tags,
        });
    }
    table.finish()?;
    let mut root = frames
        .pop()
        .ok_or_else(|| invalid("missing BOW root"))?
        .tags;
    root.sort_by_key(|(_, offset)| *offset);
    let mut sections = Vec::with_capacity(root.len());
    for (i, &(tag, base)) in root.iter().enumerate() {
        let limit = root.get(i + 1).map_or(tail, |(_, n)| *n as usize);
        sections.push(BowSaveSection {
            tag,
            payload: raw[base as usize..limit].to_vec(),
            subframes: vec![],
        });
    }
    // Locate the owning root range once per frame. Keep child-before-parent
    // order, even when indexed objects are interleaved on disk.
    for mut frame in frames {
        let slot = root.partition_point(|(_, offset)| *offset <= frame.rel_offset);
        if slot == 0 || frame.rel_offset as usize == tail {
            continue;
        }
        let section = &mut sections[slot - 1];
        let base = root[slot - 1].1;
        frame.rel_offset -= base;
        for (_, off) in &mut frame.tags {
            require(
                *off >= base && (*off - base) as usize <= section.payload.len(),
                "BOW field crosses section",
            )?;
            *off -= base;
        }
        section.subframes.push(frame);
    }
    Ok(BowSaveArchive {
        magic: expected_magic.into(),
        version: BOW_VERSION,
        sections,
    })
}

fn u32_le(writer: &mut Vec<u8>, n: usize) -> Result<()> {
    writer.extend_from_slice(
        &u32::try_from(n)
            .map_err(|_| invalid("BOW offset overflow"))?
            .to_le_bytes(),
    );
    Ok(())
}
pub fn encode_bow_archive(archive: &BowSaveArchive) -> Result<Vec<u8>> {
    require(
        archive.version == BOW_VERSION
            && matches!(archive.magic.as_str(), "BOWS" | "BOWG" | "BOWX"),
        "unsupported BOW magic or version",
    )?;
    require(archive.sections.len() <= MAX_COUNT, "too many BOW sections")?;
    let mut order = Vec::with_capacity(archive.sections.len());
    // Older Windows readers consume the sound body immediately after its flag.
    let sound = if archive.magic == "BOWS" && archive.find_section(28).is_some() {
        archive.find_section(29)
    } else {
        None
    };
    for s in &archive.sections {
        if sound.is_some_and(|selected| std::ptr::eq(s, selected)) {
            continue;
        }
        order.push(s);
        if s.tag == 28 {
            if let Some(audio) = sound {
                order.push(audio);
            }
        }
    }
    let mut roots = Vec::with_capacity(order.len());
    let mut tail = 0usize;
    let mut frame_count = 1usize;
    let mut table_len = 16 + order.len() * 8;
    for section in &order {
        require(
            section.payload.len() <= MAX_RAW && section.subframes.len() <= MAX_COUNT,
            "oversized BOW section",
        )?;
        roots.push((section.tag, tail as u32));
        tail += section.payload.len();
        frame_count += section.subframes.len();
        require(
            frame_count <= MAX_COUNT && tail + table_len <= MAX_RAW,
            "BOW archive exceeds limit",
        )?;
        for f in &section.subframes {
            require(
                (f.rel_offset as usize) < section.payload.len() && f.tags.len() <= MAX_COUNT,
                "BOW frame outside section",
            )?;
            table_len += 8 + 8 * f.tags.len();
            require(
                tail + table_len <= MAX_RAW,
                "BOW frame directory exceeds limit",
            )?;
            require(
                f.tags
                    .iter()
                    .all(|&(_, offset)| offset as usize <= section.payload.len()),
                "invalid BOW field",
            )?;
            unique_tags(&f.tags)?;
        }
    }
    unique_tags(&roots)?;
    require(tail + table_len <= MAX_RAW, "BOW payload limit exceeded")?;
    let mut bytes = Vec::with_capacity(12);
    bytes.extend_from_slice(archive.magic.as_bytes());
    bytes.extend_from_slice(&BOW_VERSION.to_le_bytes());
    u32_le(&mut bytes, tail + table_len)?;
    let mut table = Vec::with_capacity(table_len);
    u32_le(&mut table, frame_count)?;
    for (s, &(_, base)) in order.iter().zip(&roots) {
        for frame in &s.subframes {
            table.extend_from_slice(&(base + frame.rel_offset).to_le_bytes());
            u32_le(&mut table, frame.tags.len())?;
            for &(tag, offset) in &frame.tags {
                table.extend_from_slice(&tag.to_le_bytes());
                table.extend_from_slice(&(base + offset).to_le_bytes());
            }
        }
    }
    u32_le(&mut table, 0)?;
    u32_le(&mut table, roots.len())?;
    for (tag, offset) in roots {
        table.extend_from_slice(&tag.to_le_bytes());
        table.extend_from_slice(&offset.to_le_bytes());
    }
    u32_le(&mut table, tail)?;
    require(table.len() == table_len, "BOW directory size mismatch")?;
    deflate_sections(
        bytes,
        order.into_iter().map(|s| s.payload.as_slice()),
        &table,
        tail + table_len,
    )
}

// A single zlib stream, in wire order. Feed borrowed sections without building a
// second raw archive, and finish once on the mandatory frame table. The reader
// remains independent and requires exact input and output consumption.
fn deflate_sections<'a>(
    mut bytes: Vec<u8>,
    parts: impl Iterator<Item = &'a [u8]>,
    table: &'a [u8],
    total: usize,
) -> Result<Vec<u8>> {
    const CHUNK: usize = 32 * 1024;
    let mut codec = Deflate::new(1, true, 15);
    let mut written = bytes.len();
    let bound = written + zlib_rs::compress_bound(total) + 1;
    let body = parts
        .filter(|p| !p.is_empty())
        .map(|p| (p, DeflateFlush::NoFlush));
    for (mut data, flush) in body.chain(std::iter::once((table, DeflateFlush::Finish))) {
        loop {
            if written == bytes.len() {
                require(written < bound, "BOW compression size exceeded")?;
                bytes.resize(bound.min(written + CHUNK), 0);
            }
            let (input, output) = (codec.total_in(), codec.total_out());
            let state = codec
                .compress(data, &mut bytes[written..], flush)
                .map_err(|_| invalid("cannot compress BOW"))?;
            let used = (codec.total_in() - input) as usize;
            let produced = (codec.total_out() - output) as usize;
            data = &data[used..];
            written += produced;
            if state == zlib_rs::Status::StreamEnd {
                require(
                    data.is_empty()
                        && flush == DeflateFlush::Finish
                        && codec.total_in() == total as u64,
                    "incomplete BOW compression",
                )?;
                bytes.truncate(written);
                return Ok(bytes);
            }
            require(used != 0 || produced != 0, "stalled BOW compressor")?;
            if data.is_empty() && flush == DeflateFlush::NoFlush {
                break;
            }
        }
    }
    Err(invalid("missing BOW terminator"))
}

#[cfg(test)]
mod compression_tests {
    use super::*;
    #[test]
    fn dense_and_incompressible_sections_round_trip_with_independent_decoder() {
        let mut x = 0x973d_ce18u32;
        let random: Vec<u8> = (0..225_001)
            .map(|_| {
                x = x.wrapping_mul(1664525).wrapping_add(1013904223);
                (x >> 24) as u8
            })
            .collect();
        for magic in ["BOWS", "BOWG", "BOWX"] {
            let mut a = BowSaveArchive {
                magic: magic.into(),
                ..Default::default()
            };
            for (i, b) in [
                vec![],
                vec![0; 320_000],
                random.clone(),
                vec![1; 300],
                vec![2; 7],
            ]
            .into_iter()
            .enumerate()
            {
                a.sections.push(BowSaveSection {
                    tag: 101 + i as u32,
                    payload: b,
                    ..Default::default()
                });
            }
            let mut z = encode_bow_archive(&a).unwrap();
            assert_eq!(a, decode_bow_archive(&z, magic).unwrap());
            z.push(0);
            assert!(decode_bow_archive(&z, magic).is_err());
        }
    }
}
