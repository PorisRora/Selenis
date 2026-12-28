// SPDX-License-Identifier: GPL-3.0-or-later
use super::fields::{Input, Output};
use super::*;

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct BowGlyphSnapshot {
    pub enabled: bool,
    pub rp_enabled: bool,
    pub homing: bool,
    pub layer: String,
    pub rp_layer: String,
    pub left: i32,
    pub top: i32,
    pub rp_left: i32,
    pub rp_top: i32,
}
pub type BowGlyphMap = BTreeMap<String, BowGlyphSnapshot>;
pub fn decode_bow_glyph_map_section(s: &BowSaveSection) -> Result<BowGlyphMap> {
    let mut r = Input::new(s)?;
    let mut result = BTreeMap::new();
    for _ in 0..r.frame_count(8)? {
        let key = r.string()?;
        let f = r.frame()?;
        let g = BowGlyphSnapshot {
            enabled: r.flag(f, 1)?,
            rp_enabled: r.flag(f, 2)?,
            homing: r.flag(f, 3)?,
            layer: r.optional_string(f, 4)?,
            rp_layer: r.optional_string(f, 5)?,
            left: r.optional_i32(f, 6, 0)?,
            top: r.optional_i32(f, 7, 0)?,
            rp_left: r.optional_i32(f, 8, 0)?,
            rp_top: r.optional_i32(f, 9, 0)?,
        };
        result.entry(key).or_insert(g);
    }
    Ok(result)
}
pub fn encode_bow_glyph_map_section(tag: u32, values: &BowGlyphMap) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(values.len())?;
    for (key, g) in values {
        w.string(key)?;
        let mut f = w.frame();
        w.tag(&mut f, 1);
        w.byte(g.enabled as u8);
        w.tag(&mut f, 2);
        w.byte(g.rp_enabled as u8);
        w.tag(&mut f, 3);
        w.byte(g.homing as u8);
        w.tag(&mut f, 4);
        w.string(&g.layer)?;
        w.tag(&mut f, 5);
        w.string(&g.rp_layer)?;
        w.tag(&mut f, 6);
        w.number(g.left);
        w.tag(&mut f, 7);
        w.number(g.top);
        w.tag(&mut f, 8);
        w.number(g.rp_left);
        w.tag(&mut f, 9);
        w.number(g.rp_top);
        w.end(f)?;
    }
    w.finish()
}

#[derive(Clone, Debug, PartialEq, Eq, Default)]
pub struct BowBacklogIcon {
    pub enabled: bool,
    pub layer: String,
}
pub type BowBacklogIcons = BTreeMap<String, BowBacklogIcon>;
fn check_text(s: &str, maximum: usize) -> Result<()> {
    let bytes = lossless_bytes(s);
    require(
        bytes.len() <= maximum && !bytes.contains(&0),
        "invalid BOW font or message name",
    )
}
pub fn decode_bow_backlog_icons(s: &BowSaveSection) -> Result<BowBacklogIcons> {
    let mut r = Input::new(s)?;
    let count = r.frame_count(9)?;
    require(count <= 512, "too many BOW backlog icons")?;
    let mut out = BTreeMap::new();
    for _ in 0..count {
        let name = r.string()?;
        check_text(&name, 256)?;
        let f = r.frame()?;
        r.field(f, 1)?;
        let enabled = r.r.u8()? != 0;
        r.field(f, 2)?;
        let layer = r.string()?;
        check_text(&layer, 256)?;
        require(
            out.insert(name, BowBacklogIcon { enabled, layer })
                .is_none(),
            "duplicate BOW icon",
        )?;
    }
    r.r.finish()?;
    Ok(out)
}
pub fn encode_bow_backlog_icons(icons: &BowBacklogIcons) -> Result<BowSaveSection> {
    let mut w = Output::new(20);
    require(icons.len() <= 512, "too many BOW icons")?;
    w.count(icons.len())?;
    for (name, icon) in icons {
        check_text(name, 256)?;
        check_text(&icon.layer, 256)?;
        w.string(name)?;
        let mut f = w.frame();
        w.tag(&mut f, 1);
        w.byte(icon.enabled as u8);
        w.tag(&mut f, 2);
        w.string(&icon.layer)?;
        w.end(f)?;
    }
    w.finish()
}

#[derive(Debug, Clone, PartialEq)]
pub struct BowTextTweenSnapshot {
    pub property: i32,
    pub entire: bool,
    pub ease: i32,
    pub delta: f32,
    pub duration: u32,
    pub delay: u32,
    pub random_delay: bool,
    pub repeat: i32,
    pub to_offset: bool,
}
impl Default for BowTextTweenSnapshot {
    fn default() -> Self {
        Self {
            property: 6,
            entire: false,
            ease: 31,
            delta: 0.,
            duration: 0,
            delay: 0,
            random_delay: false,
            repeat: 0,
            to_offset: false,
        }
    }
}
pub type BowTextTweenMap = BTreeMap<String, Vec<BowTextTweenSnapshot>>;
fn read_tweens(r: &mut Input<'_>, max: usize) -> Result<Vec<BowTextTweenSnapshot>> {
    let n = r.frame_count(1)?;
    require(n <= max, "BOW text tween count exceeds limit")?;
    let mut out = Vec::new();
    for _ in 0..n {
        let f = r.frame()?;
        let version = r.optional_u32(f, 10, 0)?;
        let property = r.optional_i32(f, 5, 6)?;
        let entire = r.flag(f, 8)?;
        let ease = r.optional_i32(f, 4, 31)?;
        let bits = r.optional_u32(f, 3, 0)?;
        let delta = if version != 0 {
            f32::from_bits(bits)
        } else if property == 2 {
            (bits as i32) as f32 / 255.
        } else if matches!(property, 3 | 4) {
            let neg = bits.wrapping_neg();
            let frac = if neg as i32 >= 0 {
                (neg & 0xffff).wrapping_neg()
            } else {
                bits & 0xffff
            };
            let hundredths = (frac.wrapping_mul(100) as i32) >> 16;
            (((bits as i32 >> 16) * 100) + hundredths) as f32 / 100.
        } else {
            (bits as i32) as f32
        };
        out.push(BowTextTweenSnapshot {
            property,
            entire,
            ease,
            delta,
            duration: r.optional_u32(f, 7, 0)?,
            delay: r.optional_u32(f, 6, 0)?,
            random_delay: r.flag(f, 9)?,
            repeat: r.optional_i32(f, 2, 0)?,
            to_offset: r.flag(f, 1)?,
        });
    }
    Ok(out)
}
fn write_tweens(w: &mut Output, tweens: &[BowTextTweenSnapshot]) -> Result<()> {
    w.count(tweens.len())?;
    for t in tweens {
        let mut f = w.frame();
        w.tag(&mut f, 10);
        w.word(1);
        w.tag(&mut f, 5);
        w.number(t.property);
        w.tag(&mut f, 8);
        w.byte(t.entire as u8);
        w.tag(&mut f, 4);
        w.number(t.ease);
        w.tag(&mut f, 3);
        w.word(t.delta.to_bits());
        w.tag(&mut f, 7);
        w.word(t.duration);
        w.tag(&mut f, 6);
        w.word(t.delay);
        w.tag(&mut f, 9);
        w.byte(t.random_delay as u8);
        w.tag(&mut f, 2);
        w.number(t.repeat);
        w.tag(&mut f, 1);
        w.byte(t.to_offset as u8);
        w.end(f)?;
    }
    Ok(())
}
pub fn decode_bow_text_tween_map_section(s: &BowSaveSection) -> Result<BowTextTweenMap> {
    let mut r = Input::new(s)?;
    let mut out = BTreeMap::new();
    for _ in 0..r.count(8)? {
        out.entry(r.string()?)
            .or_insert(read_tweens(&mut r, MAX_COUNT)?);
    }
    Ok(out)
}
pub fn encode_bow_text_tween_map_section(
    tag: u32,
    values: &BowTextTweenMap,
) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(values.len())?;
    for (key, bank) in values {
        w.string(key)?;
        write_tweens(&mut w, bank)?;
    }
    w.finish()
}

// Scalar bit patterns, optional slots and native field order survive round trips.
const FONT_ORDER: &[usize] = &[
    35, 3, 4, 5, 6, 10, 7, 8, 9, 11, 12, 13, 14, 15, 16, 17, 18, 19, 1, 2, 20, 37, 38, 21, 39, 40,
    22, 23, 24, 33, 34, 25, 26, 27, 28, 29, 30, 31, 36,
];
fn byte_field(tag: usize, version: u32) -> bool {
    matches!(tag, 9 | 15 | 30 | 31) || (version < 2 && matches!(tag, 20 | 21))
}
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BowFontProperty {
    pub words: [u32; 41],
    pub present: [bool; 41],
    pub face: String,
    pub ruby_face: String,
}
impl Default for BowFontProperty {
    fn default() -> Self {
        Self {
            words: [0; 41],
            present: [false; 41],
            face: String::new(),
            ruby_face: String::new(),
        }
    }
}
impl BowFontProperty {
    pub fn native_defaults() -> Self {
        let mut out = Self::default();
        for &id in FONT_ORDER {
            out.present[id] = true;
        }
        out.words[35] = 2;
        out.words[5] = 640f32.to_bits();
        out.words[6] = 480f32.to_bits();
        for i in [10, 11, 12, 16, 17, 18] {
            out.words[i] = 1f32.to_bits();
        }
        for i in [9, 15, 31] {
            out.words[i] = 1;
        }
        out.words[20] = 24;
        out.words[21] = 8;
        out.words[25] = 0xffffff;
        out
    }
}
pub type BowFontTable = BTreeMap<String, Vec<BowFontProperty>>;
fn read_font(r: &mut Input<'_>) -> Result<BowFontProperty> {
    let mut font = BowFontProperty::default();
    let f = r.frame()?;
    for &tag in FONT_ORDER {
        if !r.seek(f, tag as u32) {
            continue;
        }
        font.present[tag] = true;
        match tag {
            1 | 2 => {
                let text = r.string()?;
                check_text(&text, 1024)?;
                if tag == 1 {
                    font.face = text;
                } else {
                    font.ruby_face = text;
                }
            }
            35 => {
                font.words[35] = r.r.u32()?;
                require(font.words[35] <= 2, "unsupported BOW font version")?;
            }
            n if byte_field(n, font.words[35]) => font.words[n] = r.r.u8()? as u32,
            n => font.words[n] = r.r.u32()?,
        }
    }
    Ok(font)
}
fn write_font(w: &mut Output, font: &BowFontProperty) -> Result<()> {
    let mut f = w.frame();
    let version = if font.present[35] { font.words[35] } else { 0 };
    require(version <= 2, "unsupported BOW font version")?;
    for &tag in FONT_ORDER {
        if !font.present[tag] {
            continue;
        }
        w.tag(&mut f, tag as u32);
        match tag {
            1 | 2 => {
                let text = if tag == 1 {
                    &font.face
                } else {
                    &font.ruby_face
                };
                check_text(text, 1024)?;
                w.string(text)?;
            }
            n if byte_field(n, version) => w.byte(font.words[n] as u8),
            n => w.word(font.words[n]),
        }
    }
    require(!f.tags.is_empty(), "BOW font has no fields")?;
    w.end(f)
}
/// Section 25 can contain many copies of the same style for one message.
/// Retain the original bound for independent styles and for history pages.
pub const MAX_MESSAGE_FONT_RUNS: usize = 256;
/// Maximum logical pushes for one active message, including repetitions.
pub const MAX_MESSAGE_FONT_DEPTH: usize = 4096;
/// The previous aggregate limit across 512 messages stays in force.
pub const MAX_MESSAGE_FONT_TOTAL: usize = 512 * MAX_MESSAGE_FONT_RUNS;

fn check_message_runs(fonts: &[BowFontProperty]) -> Result<()> {
    if fonts.len() > MAX_MESSAGE_FONT_RUNS {
        let breaks = fonts.windows(2).filter(|pair| pair[0] != pair[1]).count();
        require(
            breaks < MAX_MESSAGE_FONT_RUNS,
            "BOW font stack exceeds limit",
        )?;
    }
    Ok(())
}
fn read_fonts(r: &mut Input<'_>, limit: usize) -> Result<Vec<BowFontProperty>> {
    let n = r.frame_count(1)?;
    require(n <= limit, "BOW font stack exceeds limit")?;
    let fonts = (0..n).map(|_| read_font(r)).collect::<Result<Vec<_>>>()?;
    check_message_runs(&fonts)?;
    Ok(fonts)
}
fn write_fonts(w: &mut Output, fonts: &[BowFontProperty], limit: usize) -> Result<()> {
    require(fonts.len() <= limit, "BOW font stack exceeds limit")?;
    check_message_runs(fonts)?;
    w.count(fonts.len())?;
    for f in fonts {
        write_font(w, f)?;
    }
    Ok(())
}
pub fn decode_bow_font_defaults(s: &BowSaveSection) -> Result<BowFontProperty> {
    let mut r = Input::new(s)?;
    let value = read_font(&mut r)?;
    r.r.finish()?;
    Ok(value)
}
pub fn encode_bow_font_defaults(value: &BowFontProperty) -> Result<BowSaveSection> {
    let mut w = Output::new(63);
    write_font(&mut w, value)?;
    w.finish()
}
pub fn decode_bow_message_fonts(s: &BowSaveSection) -> Result<BowFontTable> {
    let mut r = Input::new(s)?;
    let n = r.count(8)?;
    require(n <= 512, "too many BOW font messages")?;
    let mut table = BTreeMap::new();
    let mut remaining = MAX_MESSAGE_FONT_TOTAL;
    for _ in 0..n {
        let key = r.string()?;
        check_text(&key, 256)?;
        let fonts = read_fonts(&mut r, MAX_MESSAGE_FONT_DEPTH.min(remaining))?;
        remaining -= fonts.len();
        require(
            table.insert(key, fonts).is_none(),
            "duplicate BOW font message",
        )?;
    }
    r.r.finish()?;
    Ok(table)
}
pub fn encode_bow_message_fonts(table: &BowFontTable) -> Result<BowSaveSection> {
    let mut remaining = MAX_MESSAGE_FONT_TOTAL;
    let mut w = Output::new(25);
    require(table.len() <= 512, "too many BOW font messages")?;
    w.count(table.len())?;
    for (key, stack) in table {
        check_text(key, 256)?;
        w.string(key)?;
        write_fonts(&mut w, stack, MAX_MESSAGE_FONT_DEPTH.min(remaining))?;
        remaining -= stack.len();
    }
    w.finish()
}

#[derive(Clone, Debug, Default, PartialEq)]
pub struct BowBacklogPage {
    pub rectangle: [f32; 4],
    pub annotation: String,
    pub fonts: Vec<BowFontProperty>,
    pub blocks: Vec<ScriptTag>,
}
#[derive(Clone, Debug, Default, PartialEq)]
pub struct BowBacklogData {
    pub pages: Vec<BowBacklogPage>,
    pub directional: [Vec<BowTextTweenSnapshot>; 4],
}
pub fn decode_bow_backlog(s: &BowSaveSection) -> Result<BowBacklogData> {
    let mut r = Input::new(s)?;
    let root = r.frame()?;
    r.field(root, 7)?;
    let n = r.frame_count(20)?;
    require(n <= 101, "too many BOW backlog pages")?;
    let mut result = BowBacklogData::default();
    for _ in 0..n {
        let mut page = BowBacklogPage::default();
        let f = r.frame()?;
        for (id, coord) in page.rectangle.iter_mut().enumerate() {
            r.field(f, id as u32)?;
            *coord = f32::from_bits(r.r.u32()?);
            require(coord.is_finite(), "non-finite BOW rectangle")?;
        }
        r.field(f, 4)?;
        page.annotation = r.string()?;
        require(
            lossless_bytes(&page.annotation).len() <= 16 << 10,
            "BOW annotation exceeds limit",
        )?;
        result.pages.push(page);
    }
    r.field(root, 1)?;
    require(r.count(4)? == n, "BOW backlog fonts and page count differ")?;
    for page in &mut result.pages {
        page.fonts = read_fonts(&mut r, MAX_MESSAGE_FONT_RUNS)?;
    }
    r.field(root, 2)?;
    require(r.count(4)? == n, "BOW backlog blocks and page count differ")?;
    for (i, page) in result.pages.iter_mut().enumerate() {
        let count = r.frame_count(12)?;
        require(count <= 1024, "too many BOW backlog blocks")?;
        for j in 0..count {
            page.blocks
                .push(r.block(j + 1 == count && i + 1 < n, Some(root))?);
        }
    }
    for (i, bank) in result.directional.iter_mut().enumerate() {
        r.field(root, 3 + i as u32)?;
        *bank = read_tweens(&mut r, 8)?;
    }
    r.r.finish()?;
    Ok(result)
}
pub struct BowBacklogView<'a> {
    pub rectangle: [f32; 4],
    pub annotation: &'a str,
    pub fonts: &'a [BowFontProperty],
    pub blocks: Vec<BowBlockView<'a>>,
}

pub fn encode_bow_backlog(history: &BowBacklogData) -> Result<BowSaveSection> {
    require(history.pages.len() <= 101, "too many BOW backlog pages")?;
    require(
        history.pages.iter().all(|p| p.blocks.len() <= 1024),
        "too many BOW blocks in backlog page",
    )?;
    let pages: Vec<_> = history
        .pages
        .iter()
        .map(|p| BowBacklogView {
            rectangle: p.rectangle,
            annotation: &p.annotation,
            fonts: &p.fonts,
            blocks: p.blocks.iter().map(BowBlockView::from).collect(),
        })
        .collect();
    encode_bow_backlog_views(&pages, &history.directional)
}

pub fn encode_bow_backlog_views(
    pages: &[BowBacklogView<'_>],
    directional: &[Vec<BowTextTweenSnapshot>; 4],
) -> Result<BowSaveSection> {
    let mut w = Output::new(31);
    let mut root = w.frame();
    let count = pages.len();
    require(count <= 101, "too many BOW backlog pages")?;
    w.tag(&mut root, 7);
    w.count(count)?;
    for page in pages {
        let mut f = w.frame();
        for (i, x) in page.rectangle.iter().enumerate() {
            require(x.is_finite(), "non-finite BOW rectangle")?;
            w.tag(&mut f, i as u32);
            w.word(x.to_bits());
        }
        require(
            crate::encoding::wire_bytes(page.annotation).len() <= 16 << 10,
            "BOW annotation exceeds limit",
        )?;
        w.tag(&mut f, 4);
        w.string(page.annotation)?;
        w.end(f)?;
    }
    w.tag(&mut root, 1);
    w.count(count)?;
    for page in pages {
        write_fonts(&mut w, page.fonts, MAX_MESSAGE_FONT_RUNS)?;
    }
    w.tag(&mut root, 2);
    w.count(count)?;
    for page in pages {
        require(
            page.blocks.len() <= 1024,
            "too many BOW blocks in backlog page",
        )?;
        w.count(page.blocks.len())?;
        for b in &page.blocks {
            w.block_view(b)?;
        }
    }
    for (i, bank) in directional.iter().enumerate() {
        require(bank.len() <= 8, "too many backlog tweens")?;
        w.tag(&mut root, 3 + i as u32);
        write_tweens(&mut w, bank)?;
    }
    w.end(root)?;
    w.finish()
}

#[cfg(test)]
mod font_stack_limits {
    use super::*;

    #[test]
    fn repeated_styles_remain_explicit_in_section_25() {
        let mut row = vec![BowFontProperty::native_defaults(); 400];
        row[15].face = "serif".into();
        let table = BowFontTable::from([("pane".into(), row)]);
        let section = encode_bow_message_fonts(&table).unwrap();
        assert_eq!(section.subframes.len(), 400);
        assert_eq!(decode_bow_message_fonts(&section).unwrap(), table);
    }

    #[test]
    fn row_and_history_limits_are_independent() {
        let mut row = vec![BowFontProperty::native_defaults(); 257];
        assert!(write_fonts(&mut Output::new(31), &row, MAX_MESSAGE_FONT_RUNS).is_err());
        for (i, font) in row.iter_mut().enumerate() {
            font.words[25] = i as u32;
        }
        let table = BowFontTable::from([("pane".into(), row.clone())]);
        assert!(encode_bow_message_fonts(&table).is_err());
        // An independently formed table must fail at read as well as write.
        let mut raw = Output::new(25);
        raw.count(1).unwrap();
        raw.string("pane").unwrap();
        raw.count(row.len()).unwrap();
        for style in row {
            write_font(&mut raw, &style).unwrap();
        }
        assert!(decode_bow_message_fonts(&raw.finish().unwrap()).is_err());
        let too_deep = vec![BowFontProperty::native_defaults(); MAX_MESSAGE_FONT_DEPTH + 1];
        assert!(
            encode_bow_message_fonts(&BowFontTable::from([("deep".into(), too_deep)])).is_err()
        );
    }
}
