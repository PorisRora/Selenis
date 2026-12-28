// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;

/// A native script block persists only these three fields. The map is
/// borrowed until the host needs to inject a canonical layer ID.
pub struct BowBlockView<'a> {
    pub line: i32,
    pub name: &'a str,
    pub parameters: std::borrow::Cow<'a, BTreeMap<String, String>>,
}
impl<'a> From<&'a ScriptTag> for BowBlockView<'a> {
    fn from(t: &'a ScriptTag) -> Self {
        Self {
            line: t.line,
            name: &t.name,
            parameters: std::borrow::Cow::Borrowed(&t.parameters),
        }
    }
}
pub(super) struct Input<'a> {
    pub r: Reader<'a>,
    frames: BTreeMap<u32, &'a BowSubframe>,
    work: usize,
    items: usize,
}
impl<'a> Input<'a> {
    pub fn new(section: &'a BowSaveSection) -> Result<Self> {
        let size = section.payload.len();
        require(
            size <= MAX_RAW && section.subframes.len() <= MAX_COUNT,
            "oversized BOW section",
        )?;
        let mut frames = BTreeMap::new();
        for frame in &section.subframes {
            require(
                frame.rel_offset as usize <= size
                    && frame.tags.iter().all(|&(_, n)| n as usize <= size),
                "BOW subframe offset exceeds section",
            )?;
            require(
                frames.insert(frame.rel_offset, frame).is_none(),
                "duplicate BOW frame offset",
            )?;
        }
        Ok(Self {
            r: Reader::new(&section.payload),
            frames,
            work: 0,
            items: 0,
        })
    }
    pub fn frame(&self) -> Result<&'a BowSubframe> {
        self.frames
            .get(&(self.r.pos as u32))
            .copied()
            .ok_or_else(|| invalid("missing BOW subframe"))
    }
    pub fn seek(&mut self, frame: &BowSubframe, id: u32) -> bool {
        if let Some(&(_, pos)) = frame.tags.iter().find(|&&(k, _)| k == id) {
            self.r.pos = pos as usize;
            true
        } else {
            false
        }
    }
    pub fn field(&mut self, frame: &BowSubframe, id: u32) -> Result<()> {
        require(self.seek(frame, id), "required BOW field missing")
    }
    pub fn count(&mut self, min_bytes: usize) -> Result<usize> {
        let n = self.r.count(MAX_COUNT, min_bytes)?;
        self.items += n;
        require(
            self.items <= MAX_COUNT * 2,
            "BOW section element budget exceeded",
        )?;
        Ok(n)
    }
    pub fn frame_count(&mut self, min_bytes: usize) -> Result<usize> {
        let n = self.count(min_bytes)?;
        require(n <= self.frames.len(), "BOW count exceeds indexed frames")?;
        Ok(n)
    }
    pub fn string(&mut self) -> Result<String> {
        let bytes = self.r.blob(MAX_RAW)?;
        self.work += bytes.len();
        require(self.work <= MAX_RAW, "BOW string budget exceeded")?;
        Ok(lossless_text(bytes))
    }
    pub fn pairs(&mut self) -> Result<BowPairs> {
        let count = self.count(8)?;
        (0..count)
            .map(|_| Ok((self.string()?, self.string()?)))
            .collect()
    }
    pub fn optional_i32(&mut self, f: &BowSubframe, id: u32, fallback: i32) -> Result<i32> {
        if self.seek(f, id) {
            self.r.i32()
        } else {
            Ok(fallback)
        }
    }
    pub fn optional_u32(&mut self, f: &BowSubframe, id: u32, fallback: u32) -> Result<u32> {
        if self.seek(f, id) {
            self.r.u32()
        } else {
            Ok(fallback)
        }
    }
    pub fn flag(&mut self, f: &BowSubframe, id: u32) -> Result<bool> {
        if self.seek(f, id) {
            Ok(self.r.u8()? != 0)
        } else {
            Ok(false)
        }
    }
    pub fn optional_string(&mut self, f: &BowSubframe, id: u32) -> Result<String> {
        if self.seek(f, id) {
            self.string()
        } else {
            Ok(String::new())
        }
    }
    /// Rev3294 writes tags 2-4. Older records can place a print discriminator
    /// (tag 1) first or last. Keep the cursor at the end of the entire block.
    pub fn block(&mut self, raw_tail: bool, parent: Option<&BowSubframe>) -> Result<ScriptTag> {
        let f = self.frame()?;
        let mut tag = ScriptTag::default();
        let mut end = self.r.pos;
        let marker = f
            .tags
            .iter()
            .find(|&&(id, _)| id == 1)
            .map(|&(_, n)| n as usize);
        for id in 2..=4 {
            if !self.seek(f, id) {
                continue;
            }
            let start = self.r.pos;
            match id {
                2 => tag.line = self.r.i32()?,
                3 => tag.name = self.string()?,
                _ => {
                    let count = self.count(8)?;
                    for _ in 0..count {
                        let key = self.string()?;
                        let value = self.string()?;
                        tag.parameters.entry(key).or_insert(value);
                    }
                }
            }
            require(
                !marker.is_some_and(|m| (start..self.r.pos).contains(&m)),
                "BOW block overlaps discriminator",
            )?;
            end = end.max(self.r.pos);
        }
        if let Some(start) = marker {
            self.r.pos = start;
            let kind = self.r.i32()?;
            let next = f
                .tags
                .iter()
                .filter(|&&(id, n)| id != 1 && n as usize >= start)
                .map(|&(_, n)| n as usize)
                .min();
            if let Some(next) = next {
                require(
                    self.r.pos == next,
                    "invalid interior BOW block discriminator",
                )?;
            } else if !raw_tail {
                let pos = self.r.pos as u32;
                require(
                    self.r.remaining() == 0
                        || self.frames.contains_key(&pos)
                        || [Some(f), parent]
                            .into_iter()
                            .flatten()
                            .any(|p| p.tags.iter().any(|&(_, n)| n == pos)),
                    "invalid trailing BOW block discriminator",
                )?;
            }
            self.r.pos = self.r.pos.max(end);
            if kind == 0 {
                tag.parameters.insert(
                    "data".into(),
                    std::mem::replace(&mut tag.name, "print".into()),
                );
            }
        }
        Ok(tag)
    }
    fn caret(&mut self) -> Result<BowCaretSnapshot> {
        let f = self.frame()?;
        let mut out = BowCaretSnapshot {
            field1: self.optional_i32(f, 1, 0)?,
            already_read: self.optional_i32(f, 2, 0)?,
            path: self.optional_string(f, 3)?,
            block_index: self.optional_i32(f, 4, 0)?,
            ..Default::default()
        };
        if self.seek(f, 5) {
            out.deadline = Some(self.r.u32()?);
        }
        if self.seek(f, 6) {
            let n = self.frame_count(12)?;
            for _ in 0..n {
                out.macro_blocks.push(self.block(false, Some(f))?);
            }
        }
        out.macro_block_index = self.optional_i32(f, 7, -1)?;
        if self.seek(f, 8) {
            out.block = self.block(false, Some(f))?;
        }
        Ok(out)
    }
}

pub(super) struct Output {
    section: BowSaveSection,
}
impl Output {
    pub fn new(tag: u32) -> Self {
        Self {
            section: BowSaveSection {
                tag,
                ..Default::default()
            },
        }
    }
    pub fn frame(&self) -> BowSubframe {
        BowSubframe {
            rel_offset: self.section.payload.len() as u32,
            tags: vec![],
        }
    }
    pub fn tag(&self, frame: &mut BowSubframe, id: u32) {
        frame.tags.push((id, self.section.payload.len() as u32));
    }
    pub fn end(&mut self, frame: BowSubframe) -> Result<()> {
        require(
            self.section.subframes.len() < MAX_COUNT && self.section.payload.len() <= MAX_RAW,
            "oversized BOW subframe",
        )?;
        self.section.subframes.push(frame);
        Ok(())
    }
    pub fn finish(self) -> Result<BowSaveSection> {
        require(
            self.section.payload.len() <= MAX_RAW,
            "BOW section too large",
        )?;
        Ok(self.section)
    }
    pub fn byte(&mut self, n: u8) {
        self.section.payload.push(n);
    }
    pub fn word(&mut self, n: u32) {
        self.section.payload.extend_from_slice(&n.to_le_bytes());
    }
    pub fn number(&mut self, n: i32) {
        self.word(n as u32);
    }
    pub fn count(&mut self, n: usize) -> Result<()> {
        require(
            n <= MAX_COUNT && self.section.payload.len() <= MAX_RAW - 4,
            "invalid BOW element count",
        )?;
        self.word(n as u32);
        Ok(())
    }
    pub fn string(&mut self, text: &str) -> Result<()> {
        require(text.len() <= MAX_RAW * 3 + 8, "oversized BOW string")?;
        let bytes = crate::encoding::wire_bytes(text);
        require(
            self.section.payload.len() + bytes.len() + 4 <= MAX_RAW,
            "BOW string exceeds section limit",
        )?;
        self.word(bytes.len() as u32);
        self.section.payload.extend_from_slice(&bytes);
        Ok(())
    }
    pub fn block(&mut self, block: &ScriptTag) -> Result<()> {
        self.block_view(&block.into())
    }
    pub fn block_view(&mut self, block: &BowBlockView<'_>) -> Result<()> {
        let mut f = self.frame();
        self.tag(&mut f, 2);
        self.number(block.line.max(0));
        self.tag(&mut f, 3);
        self.string(block.name)?;
        self.tag(&mut f, 4);
        self.count(block.parameters.len())?;
        for (k, v) in block.parameters.iter() {
            self.string(k)?;
            self.string(v)?;
        }
        self.end(f)
    }
    fn caret(&mut self, caret: &BowCaretSnapshot) -> Result<()> {
        let mut f = self.frame();
        self.tag(&mut f, 1);
        self.number(caret.field1);
        self.tag(&mut f, 2);
        self.number(caret.already_read);
        self.tag(&mut f, 3);
        self.string(&caret.path)?;
        self.tag(&mut f, 4);
        self.number(caret.block_index);
        // Native write omits the legacy absolute clock (tag 5).
        self.tag(&mut f, 6);
        self.count(caret.macro_blocks.len())?;
        for block in &caret.macro_blocks {
            self.block(block)?;
        }
        if caret.macro_block_index >= 0 {
            self.tag(&mut f, 7);
            self.number(caret.macro_block_index);
        }
        self.tag(&mut f, 8);
        self.block(&caret.block)?;
        self.end(f)
    }
}

pub fn decode_bow_i32_section(s: &BowSaveSection) -> Result<i32> {
    Reader::new(&s.payload).i32()
}
pub fn encode_bow_i32_section(tag: u32, n: i32) -> Result<BowSaveSection> {
    Ok(BowSaveSection {
        tag,
        payload: n.to_le_bytes().to_vec(),
        subframes: vec![],
    })
}
pub fn decode_bow_u8_section(s: &BowSaveSection) -> Result<u8> {
    Reader::new(&s.payload).u8()
}
pub fn encode_bow_u8_section(tag: u32, n: u8) -> Result<BowSaveSection> {
    Ok(BowSaveSection {
        tag,
        payload: vec![n],
        subframes: vec![],
    })
}
pub fn decode_bow_string_section(s: &BowSaveSection) -> Result<String> {
    Input::new(s)?.string()
}
pub fn encode_bow_string_section(tag: u32, s: &str) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.string(s)?;
    w.finish()
}
pub fn decode_bow_string_vec_section(s: &BowSaveSection) -> Result<Vec<String>> {
    let mut r = Input::new(s)?;
    (0..r.count(4)?).map(|_| r.string()).collect()
}
pub fn encode_bow_string_vec_section(tag: u32, data: &[String]) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(data.len())?;
    for v in data {
        w.string(v)?;
    }
    w.finish()
}
pub fn decode_bow_block_section(s: &BowSaveSection) -> Result<ScriptTag> {
    Input::new(s)?.block(false, None)
}
pub fn encode_bow_block_section(tag: u32, data: &ScriptTag) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.block(data)?;
    w.finish()
}
pub fn decode_bow_caret_section(s: &BowSaveSection) -> Result<BowCaretSnapshot> {
    Input::new(s)?.caret()
}
pub fn encode_bow_caret_section(tag: u32, data: &BowCaretSnapshot) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.caret(data)?;
    w.finish()
}
pub fn decode_bow_caret_vec_section(s: &BowSaveSection) -> Result<Vec<BowCaretSnapshot>> {
    let mut r = Input::new(s)?;
    (0..r.frame_count(20)?).map(|_| r.caret()).collect()
}
pub fn encode_bow_caret_vec_section(tag: u32, data: &[BowCaretSnapshot]) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(data.len())?;
    for c in data {
        w.caret(c)?;
    }
    w.finish()
}
/// Borrow simple filenames from the section-26 command index to warm a
/// fixed image while the full state is being read. Hints never replace
/// validated replay. Ambiguous or unfamiliar records simply yield nothing.
pub fn bow_layer_image_hints(section: &BowSaveSection) -> impl Iterator<Item = &str> {
    fn hint<'a>(bytes: &'a [u8], frame: &BowSubframe) -> Option<&'a str> {
        if frame.tags.len() > 4 {
            return None;
        }
        let field = |tag| {
            let (_, pos) = frame.tags.iter().find(|(k, _)| *k == tag)?;
            Some(Reader::new(bytes.get(*pos as usize..)?))
        };
        if field(3)?.blob(16).ok()? != b"lyc" {
            return None;
        }
        let mut params = field(4)?;
        let mut file = None;
        for _ in 0..params.count(32, 8).ok()? {
            let key = params.blob(96).ok()?;
            let val = params.blob(1024).ok()?;
            if key == b"file" {
                if file.is_some() {
                    return None;
                }
                file = Some(std::str::from_utf8(val).ok()?);
            }
        }
        file.filter(|x| !x.is_empty() && !x.contains('\0'))
    }
    section
        .subframes
        .iter()
        .take(if section.tag == 26 { 1024 } else { 0 })
        .filter_map(|frame| hint(&section.payload, frame))
        .take(128)
}

pub fn decode_bow_map_string_block_vec_section(
    s: &BowSaveSection,
) -> Result<BTreeMap<String, Vec<ScriptTag>>> {
    let mut r = Input::new(s)?;
    let mut result = BTreeMap::new();
    let count = r.count(8)?;
    for i in 0..count {
        let key = r.string()?;
        let n = r.frame_count(12)?;
        let mut blocks = Vec::new();
        for j in 0..n {
            blocks.push(r.block(j + 1 == n && i + 1 < count, None)?);
        }
        result.entry(key).or_insert(blocks);
    }
    Ok(result)
}
pub fn encode_bow_map_string_block_vec_section(
    tag: u32,
    data: &BTreeMap<String, Vec<ScriptTag>>,
) -> Result<BowSaveSection> {
    encode_bow_block_groups(
        tag,
        data.iter()
            .map(|(key, blocks)| (key.as_str(), blocks.iter().map(BowBlockView::from))),
    )
}

/// The caller supplies groups in native key order.
pub fn encode_bow_block_groups<'a, B: ExactSizeIterator<Item = BowBlockView<'a>>>(
    tag: u32,
    data: impl ExactSizeIterator<Item = (&'a str, B)>,
) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(data.len())?;
    for (key, blocks) in data {
        w.string(key)?;
        w.count(blocks.len())?;
        for b in blocks {
            w.block_view(&b)?;
        }
    }
    w.finish()
}
pub fn decode_bow_map_string_block_section(
    s: &BowSaveSection,
) -> Result<BTreeMap<String, ScriptTag>> {
    let mut r = Input::new(s)?;
    let mut result = BTreeMap::new();
    let n = r.frame_count(16)?;
    for i in 0..n {
        let key = r.string()?;
        result.entry(key).or_insert(r.block(i + 1 < n, None)?);
    }
    Ok(result)
}
pub fn encode_bow_map_string_block_section(
    tag: u32,
    data: &BTreeMap<String, ScriptTag>,
) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(data.len())?;
    for (key, block) in data {
        w.string(key)?;
        w.block(block)?;
    }
    w.finish()
}
pub fn decode_bow_map_i32_block_section(s: &BowSaveSection) -> Result<BTreeMap<i32, ScriptTag>> {
    let mut r = Input::new(s)?;
    let mut result = BTreeMap::new();
    let n = r.frame_count(16)?;
    for i in 0..n {
        let key = r.r.i32()?;
        result.entry(key).or_insert(r.block(i + 1 < n, None)?);
    }
    Ok(result)
}
pub fn encode_bow_map_i32_block_section(
    tag: u32,
    data: &BTreeMap<i32, ScriptTag>,
) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(data.len())?;
    for (key, block) in data {
        w.number(*key);
        w.block(block)?;
    }
    w.finish()
}

#[cfg(test)]
mod hints {
    use super::*;

    #[test]
    fn hints_borrow_only_ordinary_image_names_and_ignore_corrupt_offsets() {
        let mut cmd = ScriptTag {
            name: "lyc".into(),
            ..ScriptTag::default()
        };
        cmd.parameters.insert("file".into(), ":art/sky".into());
        cmd.parameters.insert("id".into(), "4".into());
        let mut other = cmd.clone();
        other.name = "text".into();
        let map = BTreeMap::from([("4".into(), vec![cmd, other])]);
        let mut section = encode_bow_map_string_block_vec_section(26, &map).unwrap();
        assert_eq!(
            bow_layer_image_hints(&section).collect::<Vec<_>>(),
            [":art/sky"]
        );
        section.tag = 53;
        assert_eq!(bow_layer_image_hints(&section).count(), 0);
        section.tag = 26;
        for item in &mut section.subframes {
            for (_, offset) in &mut item.tags {
                *offset = u32::MAX;
            }
        }
        assert_eq!(bow_layer_image_hints(&section).count(), 0);
        assert!(decode_bow_map_string_block_vec_section(&section).is_err());
    }
}
