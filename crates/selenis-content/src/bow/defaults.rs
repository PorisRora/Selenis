// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;

/// Native section order is observable by older readers, including the empty
/// collections. No game or runtime state participates in this template.
pub fn make_default_bows_archive() -> BowSaveArchive {
    use std::sync::OnceLock;
    static EMPTY: OnceLock<BowSaveArchive> = OnceLock::new();
    EMPTY
        .get_or_init(|| {
            // All fields here are fixed, bounded literals.
            template().expect("static BOWS v1003 defaults must fit the format limits")
        })
        .clone()
}
fn template() -> Result<BowSaveArchive> {
    const ORDER: &[u32] = &[
        1, 72, 19, 2, 73, 74, 36, 71, 3, 4, 6, 51, 7, 8, 5, 9, 39, 57, 58, 35, 68, 81, 82, 11, 12,
        63, 13, 14, 59, 60, 15, 16, 62, 52, 61, 17, 37, 20, 18, 79, 56, 78, 40, 41, 42, 43, 44, 45,
        46, 47, 48, 49, 83, 77, 33, 34, 38, 50, 69, 70, 84, 80, 24, 25, 66, 67, 75, 76, 26, 53, 28,
        65, 30, 64, 31,
    ];
    let mut archive = BowSaveArchive::default();
    for &tag in ORDER {
        let section = match tag {
            1 | 72 | 2 | 73 | 74 | 6 | 7 | 15 | 52 | 17 | 28 => encode_bow_u8_section(tag, 0)?,
            71 | 57 | 58 | 68 | 61 => encode_bow_u8_section(tag, 1)?,
            3 => encode_bow_caret_section(tag, &BowCaretSnapshot::default())?,
            35 | 12 => encode_bow_string_vec_section(tag, &[String::new()])?,
            63 => encode_bow_font_defaults(&BowFontProperty::native_defaults())?,
            79 => encode_bow_i32_section(tag, 5000)?,
            40..=49 | 77 | 33 => encode_bow_block_section(tag, &ScriptTag::default())?,
            65 => encode_bow_key_config_section(tag, &BowKeyConfig::new())?,
            30 => encode_bow_variables_section(tag, &BowVariablesSnapshot::default())?,
            31 => encode_bow_backlog(&BowBacklogData::default())?,
            // Zero i32, zero count, and zero-length text have identical wire bytes.
            _ => encode_bow_i32_section(tag, 0)?,
        };
        archive.sections.push(section);
    }
    Ok(archive)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn default_template_stops_auto_on_click() {
        let slot = make_default_bows_archive();
        assert_eq!(
            decode_bow_u8_section(slot.find_section(57).unwrap()).unwrap(),
            1
        );
    }
}
