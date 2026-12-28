// SPDX-License-Identifier: GPL-3.0-or-later
use crate::{c_prefix, c_str, invalid, require, EngineCharset, Resources, MAX_SCRIPT_BYTES};
use std::{collections::BTreeMap, io::Result};

type Fields = BTreeMap<String, String>;
type Sections = BTreeMap<String, Fields>;
const MAX_TOKEN: usize = 16 << 10;
const MAX_ENTRIES: usize = 4096;
const MAX_INI: usize = 8 << 20;
const SPACES: [char; 4] = [' ', '\t', '\n', '\r'];

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct IniDocument {
    sections: Sections,
    charset: EngineCharset,
    storage: usize,
    entries: usize,
    limit: usize,
    max_sections: usize,
}
impl Default for IniDocument {
    fn default() -> Self {
        Self::new(EngineCharset::Utf8)
    }
}
impl IniDocument {
    pub fn new(charset: EngineCharset) -> Self {
        Self {
            sections: BTreeMap::new(),
            charset,
            storage: 0,
            entries: 0,
            limit: MAX_INI,
            max_sections: 256,
        }
    }
    pub fn charset(&self) -> EngineCharset {
        self.charset
    }
    pub fn set_charset(&mut self, charset: EngineCharset) {
        self.charset = charset;
    }
    pub fn parse(bytes: &[u8], charset: EngineCharset) -> Result<Self> {
        require(bytes.len() <= MAX_INI, "INI source exceeds byte limit")?;
        let text = charset.decode(c_prefix(bytes))?;
        Self::new(charset).parse_text(&text)
    }
    fn parse_text(mut self, text: &str) -> Result<Self> {
        require(text.len() <= self.limit, "decoded INI exceeds byte limit")?;
        let mut input = text.chars().peekable();
        let mut section = String::new();
        let mut headers = 0;
        let mut records = 0;
        self.sections.insert(String::new(), Fields::new());
        while let Some(first) = input.next() {
            if SPACES.contains(&first) {
                continue;
            }
            if first == ';' {
                for ch in input.by_ref() {
                    if ch == '\n' {
                        break;
                    }
                }
                continue;
            }
            let header = first == '[';
            let mut token = String::new();
            if header {
                headers += 1;
                require(headers <= 256, "too many INI headers")?;
            } else {
                records += 1;
                require(records <= MAX_ENTRIES, "too many INI fields")?;
                token.push(first);
            }
            let mut terminated = false;
            while let Some(ch) = input.next() {
                if ch == if header { ']' } else { '=' } {
                    terminated = true;
                    break;
                }
                match ch {
                    '\r' => continue,
                    '\\' => token.push(input.next().ok_or_else(|| invalid("dangling INI escape"))?),
                    _ => token.push(ch),
                }
                require(token.len() <= MAX_TOKEN, "INI token too long")?;
            }
            if header {
                require(terminated, "unterminated INI section")?;
                section = token;
                if let Some(old) = self.sections.insert(section.clone(), Fields::new()) {
                    self.entries -= old.len();
                    self.storage -= old.iter().map(|(k, v)| k.len() + v.len()).sum::<usize>();
                } else {
                    self.storage += section.len();
                }
                require(
                    self.sections.len() <= self.max_sections && self.storage <= self.limit,
                    "INI section limit",
                )?;
            } else {
                let mut value = String::new();
                if terminated {
                    for ch in input.by_ref() {
                        if ch == '\n' {
                            break;
                        }
                        if ch != '\r' {
                            value.push(ch);
                        }
                        require(value.len() <= MAX_TOKEN, "INI value too long")?;
                    }
                }
                self.set_string(
                    &section,
                    token.trim_matches(SPACES),
                    value.trim_matches(SPACES),
                )?;
            }
        }
        Ok(self)
    }
    pub fn sections(&self) -> &BTreeMap<String, BTreeMap<String, String>> {
        &self.sections
    }
    pub fn section_list(&self) -> Vec<String> {
        self.sections.keys().cloned().collect()
    }
    pub fn key_list(&self, section: &str) -> Vec<String> {
        self.sections
            .get(c_str(section))
            .map(|f| f.keys().cloned().collect())
            .unwrap_or_default()
    }
    pub fn find_string(&self, section: &str, key: &str) -> Option<&str> {
        self.sections
            .get(c_str(section))?
            .get(c_str(key))
            .map(String::as_str)
    }
    pub fn get_string(&self, section: &str, key: &str, fallback: &str) -> String {
        self.find_string(section, key)
            .unwrap_or(fallback)
            .to_owned()
    }
    pub fn get_integer(&self, section: &str, key: &str, fallback: i32) -> Result<i32> {
        let Some(field) = self.find_string(section, key).filter(|s| !s.is_empty()) else {
            return Ok(fallback);
        };
        let value =
            c_str(field).trim_start_matches(|c: char| c.is_ascii_whitespace() || c == '\u{b}');
        let sign = usize::from(value.starts_with(['+', '-']));
        let n = value[sign..].bytes().take_while(u8::is_ascii_digit).count();
        if n == 0 {
            return Ok(0);
        }
        value[..n + sign]
            .parse()
            .map_err(|_| invalid("INI integer overflow"))
    }
    pub fn get_boolean(&self, section: &str, key: &str, fallback: bool) -> Result<bool> {
        Ok(self.get_integer(section, key, i32::from(fallback))? != 0)
    }
    /// Check accounting before mutation. A setter touches only the selected field.
    pub fn set_string(&mut self, section: &str, key: &str, value: &str) -> Result<()> {
        let (section, key) = (c_str(section), c_str(key));
        require(
            section.len().max(key.len()).max(value.len()) <= MAX_TOKEN,
            "INI token too long",
        )?;
        let fields = self.sections.get(section);
        let prev = fields.and_then(|f| f.get(key));
        let count = self.entries + usize::from(prev.is_none());
        let size = self.storage
            + value.len()
            + if fields.is_none() { section.len() } else { 0 }
            + if prev.is_none() { key.len() } else { 0 }
            - prev.map_or(0, String::len);
        require(
            count <= MAX_ENTRIES
                && size <= self.limit
                && (fields.is_some() || self.sections.len() < self.max_sections),
            "INI storage limit",
        )?;
        self.sections
            .entry(section.to_owned())
            .or_default()
            .insert(key.to_owned(), value.to_owned());
        self.entries = count;
        self.storage = size;
        Ok(())
    }
    pub fn set_integer(&mut self, section: &str, key: &str, value: i32) -> Result<()> {
        self.set_string(section, key, &value.to_string())
    }
    pub fn set_boolean(&mut self, section: &str, key: &str, value: bool) -> Result<()> {
        self.set_integer(section, key, i32::from(value))
    }
    pub fn encode(&self) -> Result<Vec<u8>> {
        let mut out = Vec::new();
        for (name, fields) in &self.sections {
            if !name.is_empty() {
                out.push(b'[');
                out.extend(self.charset.encode(name)?);
                out.extend_from_slice(b"]\r\n");
            }
            let rows = fields
                .iter()
                .map(|(k, v)| self.charset.encode(k).map(|b| (b, v)))
                .collect::<Result<Vec<_>>>()?;
            let width = rows.iter().map(|(key, _)| key.len()).max().unwrap_or(0);
            for (key, value) in rows {
                let value = self.charset.encode(value)?;
                require(
                    out.len() + width + value.len() + 5 <= self.limit,
                    "encoded INI exceeds limit",
                )?;
                out.extend_from_slice(&key);
                out.resize(out.len() + width - key.len(), b' ');
                out.extend_from_slice(b" = ");
                out.extend(value);
                out.extend_from_slice(b"\r\n");
            }
            require(out.len() + 2 <= self.limit, "encoded INI exceeds limit")?;
            out.extend_from_slice(b"\r\n");
        }
        Ok(out)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SystemIniConfiguration {
    pub width: i32,
    pub height: i32,
    pub side_cut: bool,
    pub side_picture: String,
    pub surface_cache_size: i32,
    pub font_cache_size: i32,
    pub power_saving: i32,
    pub boot: String,
    pub charset: String,
    pub no_save: bool,
    pub debug_mode: i32,
    pub debug_level: i32,
    pub script_charset: EngineCharset,
}
impl Default for SystemIniConfiguration {
    fn default() -> Self {
        Self {
            width: 0,
            height: 0,
            side_cut: false,
            side_picture: String::new(),
            surface_cache_size: 0,
            font_cache_size: 8 << 20,
            power_saving: 0,
            boot: "main.iet".to_owned(),
            charset: "SHIFT_JIS".to_owned(),
            no_save: false,
            debug_mode: 0,
            debug_level: 0,
            script_charset: EngineCharset::Cp932,
        }
    }
}
pub fn read_system_ini_section(doc: &IniDocument, section: &str) -> Result<SystemIniConfiguration> {
    read_system_ini_over(doc, section, SystemIniConfiguration::default())
}
pub fn read_system_ini_over(
    doc: &IniDocument,
    section: &str,
    mut c: SystemIniConfiguration,
) -> Result<SystemIniConfiguration> {
    c.width = doc.get_integer(section, "WIDTH", c.width)?;
    c.height = doc.get_integer(section, "HEIGHT", c.height)?;
    c.side_cut = doc.get_boolean(section, "SIDECUT", c.side_cut)?;
    c.side_picture = doc.get_string(section, "SIDE_PICTURE", &c.side_picture);
    c.surface_cache_size = doc.get_integer(section, "SURFACE_CACHE_SIZE", c.surface_cache_size)?;
    c.font_cache_size = doc.get_integer(section, "FONT_CACHE_SIZE", c.font_cache_size)?;
    c.power_saving = doc.get_integer(section, "POWER_SAVING", c.power_saving)?;
    c.boot = doc.get_string(section, "BOOT", &c.boot);
    c.charset = c_str(&doc.get_string(section, "CHARSET", &c.charset)).to_ascii_uppercase();
    c.script_charset = if c.charset == "UTF-8" {
        EngineCharset::Utf8
    } else {
        EngineCharset::Cp932
    };
    c.no_save = doc.get_boolean(section, "NO_SAVE", c.no_save)?;
    c.debug_mode = doc.get_integer(section, "DEBUG_MODE", c.debug_mode)?;
    c.debug_level = doc.get_integer(section, "DEBUG_LEVEL", c.debug_level)?;
    Ok(c)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SystemIniSourceEncoding {
    Ascii,
    Utf8,
    ShiftJis,
    Cp932,
}
pub fn parse_system_ini(input: &[u8], encoding: SystemIniSourceEncoding) -> Result<IniDocument> {
    require(
        input.len() <= MAX_SCRIPT_BYTES,
        "system.ini exceeds byte limit",
    )?;
    let bytes = c_prefix(input);
    require(
        !bytes.starts_with(b"\xef\xbb\xbf")
            && !bytes.starts_with(b"\xff\xfe")
            && !bytes.starts_with(b"\xfe\xff"),
        "unsupported system.ini BOM",
    )?;
    let text = match encoding {
        SystemIniSourceEncoding::Ascii => {
            require(
                bytes.is_ascii(),
                "explicit source encoding required for system.ini",
            )?;
            EngineCharset::Utf8.decode(bytes)?
        }
        SystemIniSourceEncoding::Utf8 => EngineCharset::Utf8.decode(bytes)?,
        SystemIniSourceEncoding::ShiftJis | SystemIniSourceEncoding::Cp932 => {
            EngineCharset::Cp932.decode(bytes)?
        }
    };
    require(
        text.bytes()
            .all(|b| !b.is_ascii_control() || matches!(b, b'\t' | b'\r' | b'\n')),
        "unsupported system.ini control character",
    )?;
    IniDocument {
        limit: MAX_SCRIPT_BYTES,
        max_sections: 257,
        ..Default::default()
    }
    .parse_text(&text)
}

#[derive(Clone, Debug)]
pub struct SystemConfigurationReadResult {
    pub configuration: SystemIniConfiguration,
    pub resource_present: bool,
    pub source_encoding: SystemIniSourceEncoding,
    pub selected_section: String,
    pub document: IniDocument,
}
pub fn read_system_configuration(
    resources: &Resources,
    section: &str,
    encoding: SystemIniSourceEncoding,
) -> Result<SystemConfigurationReadResult> {
    require(
        (1..=128).contains(&section.len()) && section.bytes().all(|b| (32..=126).contains(&b)),
        "system.ini needs an explicit printable section",
    )?;
    let bytes = resources.read("system.ini")?;
    let document = match &bytes {
        Some(b) => parse_system_ini(b, encoding)?,
        None => IniDocument::default(),
    };
    let configuration = read_system_ini_section(&document, section)?;
    check_system_paths(&configuration, encoding)?;
    Ok(SystemConfigurationReadResult {
        configuration,
        resource_present: bytes.is_some(),
        source_encoding: encoding,
        selected_section: section.to_owned(),
        document,
    })
}
pub(crate) fn check_system_paths(
    config: &SystemIniConfiguration,
    source: SystemIniSourceEncoding,
) -> Result<()> {
    if !config.boot.is_ascii() || !config.side_picture.is_ascii() {
        let expected = match source {
            SystemIniSourceEncoding::Utf8 => EngineCharset::Utf8,
            _ => EngineCharset::Cp932,
        };
        require(
            config.script_charset == expected,
            "system.ini path and script encodings differ",
        )?;
    }
    Ok(())
}
