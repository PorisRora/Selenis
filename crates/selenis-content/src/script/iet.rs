// SPDX-License-Identifier: GPL-3.0-or-later
//! Native-profile IET scanner. Offsets are measured in the original source
//! charset. Command strings are decoded only after lexical boundaries are known.
use super::*;
use crate::{
    c_prefix, engine_character_size, invalid, require, resource_key, MAX_BLOCKS, MAX_LABELS,
};
use std::rc::Rc;

const TOKEN: usize = 16 << 10;
const PAYLOAD: usize = 16 << 20;
type Fields = BTreeMap<String, String>;
type Body = Rc<[u8]>;

#[derive(Default)]
struct Hooks {
    blank: Option<Body>,
    head: Option<Body>,
    tail: Option<Body>,
    suffix: BTreeMap<String, Body>,
}
struct Conditional {
    condition: usize,
    exits: Vec<usize>,
    has_else: bool,
    start: usize,
}
struct Parser<'a> {
    doc: ScriptDocument,
    charset: EngineCharset,
    aliases: Option<&'a IniDocument>,
    conditionals: Vec<Conditional>,
    decoded: usize,
    warning_bytes: usize,
    work: usize,
    hooks: Hooks,
    automatic: bool,
    prefix: Option<u8>,
}
struct Cursor<'a> {
    input: &'a [u8],
    charset: EngineCharset,
    pos: usize,
    line: i32,
    head: bool,
    injected_at: Option<usize>,
}
impl<'a> Cursor<'a> {
    fn end(&self) -> bool {
        self.pos == self.input.len()
    }
    fn current(&self) -> u8 {
        self.input.get(self.pos).copied().unwrap_or(0)
    }
    fn at(&self, literal: &[u8]) -> bool {
        self.input[self.pos..].starts_with(literal)
    }
    fn offset(&self) -> usize {
        self.injected_at.unwrap_or(self.pos)
    }
    fn advance(&mut self, n: usize) {
        self.head = n == 1 && self.current() == b'\n';
        if self.head {
            self.line += 1;
        }
        self.pos += n;
    }
    fn character(&mut self) -> Result<&'a [u8]> {
        let start = self.pos;
        let n = engine_character_size(self.charset, self.input, start)?;
        require(n != 0, "missing IET character")?;
        self.advance(n);
        Ok(&self.input[start..self.pos])
    }
    fn space(&mut self, spaces: bool, lines: bool) -> Result<bool> {
        let start = self.pos;
        while !self.end() {
            match self.current() {
                b'\t' | b'\r' => self.pos += 1,
                b' ' if spaces => self.advance(1),
                b'\n' if lines => self.advance(1),
                b';' | b'/' if self.current() == b';' || self.at(b"//") => {
                    while !self.end() && self.current() != b'\n' {
                        self.character()?;
                    }
                }
                b'/' if self.at(b"/*") => {
                    self.advance(2);
                    while !self.end() && !self.at(b"*/") {
                        self.character()?;
                    }
                    require(!self.end(), "unterminated IET comment")?;
                    self.advance(2);
                }
                _ => break,
            }
        }
        Ok(self.pos != start)
    }
    fn operand(&mut self, delimiters: &[u8], literal: bool) -> Result<String> {
        let mut bytes = Vec::new();
        while !self.end() && !delimiters.contains(&self.current()) {
            if !literal && (matches!(self.current(), b' ' | b'\n') || self.space(false, false)?) {
                break;
            }
            if self.current() == b'\\' {
                self.advance(1);
            }
            bytes.extend_from_slice(self.character()?);
            require(bytes.len() <= TOKEN, "IET operand exceeds 16 KiB")?;
        }
        self.charset.decode(&bytes)
    }
}
impl Parser<'_> {
    fn warning(&mut self, c: &Cursor<'_>, start: usize, code: &str, message: String) -> Result<()> {
        self.warning_bytes += code.len() + message.len();
        require(
            self.doc.warnings.len() < 256 && self.warning_bytes <= TOKEN,
            "too many IET warnings",
        )?;
        self.doc.warnings.push(IetWarning {
            line: c.line,
            byte_offset: start,
            code: code.to_owned(),
            message,
        });
        Ok(())
    }
    fn charge(&mut self, n: usize) -> Result<()> {
        self.decoded += n;
        require(self.decoded <= PAYLOAD, "decoded IET exceeds 16 MiB")
    }
    fn physical_len(&self, s: &str) -> Result<usize> {
        if self.charset == EngineCharset::Utf8 || s.is_ascii() {
            Ok(s.len())
        } else {
            self.charset.encode(s).map(|data| data.len())
        }
    }
    fn check_name(&self, name: &str) -> Result<()> {
        require(
            !name.is_empty()
                && !name.bytes().any(|b| b.is_ascii_control())
                && self.physical_len(name)? <= 128,
            "invalid IET identifier",
        )
    }
    fn publish(&mut self, tag: ScriptTag, start: usize) -> Result<usize> {
        let index = self.doc.blocks.len();
        require(
            index + self.doc.labels.len() < MAX_BLOCKS,
            "too many IET records",
        )?;
        require(tag.parameters.len() <= 128, "too many IET parameters")?;
        let mut bytes = tag.source.len() + self.physical_len(&tag.name)?;
        for (k, v) in &tag.parameters {
            if k != CONDITIONAL_INDEX_KEY {
                self.check_name(k)?;
            }
            require(
                v.bytes().take_while(|&b| b == b'$').count() <= 32,
                "too many expansion passes",
            )?;
            let value_len = self.physical_len(v)?;
            require(value_len <= TOKEN, "IET value exceeds 16 KiB")?;
            bytes += self.physical_len(k)? + value_len;
        }
        require(bytes <= 64 << 10, "IET tag exceeds 64 KiB")?;
        self.charge(bytes)?;
        self.doc.blocks.push(tag);
        self.doc.record_offsets.push(start);
        Ok(index)
    }
    fn patch(&mut self, index: usize, destination: usize) -> Result<()> {
        let value = destination.to_string();
        self.charge(value.len() - 1)?;
        let tag = &mut self.doc.blocks[index];
        tag.parameters.insert(CONDITIONAL_INDEX_KEY.into(), value);
        Ok(())
    }
    fn emit(&mut self, name: String, parameters: Fields, line: i32, start: usize) -> Result<()> {
        self.check_name(&name)?;
        let mut tag = ScriptTag {
            name,
            parameters,
            line,
            source: self.doc.source.clone(),
            string_charset: self.charset,
            ..Default::default()
        };
        match tag.name.as_str() {
            "loop" | "/loop" => return Err(invalid("unsupported structural IET loop")),
            "if" => {
                tag.parameters
                    .insert(CONDITIONAL_INDEX_KEY.into(), "0".into());
                let condition = self.publish(tag, start)?;
                self.conditionals.push(Conditional {
                    condition,
                    exits: vec![],
                    has_else: false,
                    start,
                });
            }
            "elseif" | "else" => {
                let mut layer = self
                    .conditionals
                    .pop()
                    .ok_or_else(|| invalid("IET branch without if"))?;
                require(!layer.has_else, "IET branch after else")?;
                let goto = ScriptTag {
                    name: CONDITIONAL_GOTO_NAME.into(),
                    source: self.doc.source.clone(),
                    parameters: BTreeMap::from([(CONDITIONAL_INDEX_KEY.into(), "0".into())]),
                    line: 0,
                    string_charset: self.charset,
                    ..Default::default()
                };
                layer.exits.push(self.publish(goto, start)?);
                self.patch(layer.condition, self.doc.blocks.len())?;
                if tag.name == "elseif" {
                    tag.parameters
                        .insert(CONDITIONAL_INDEX_KEY.into(), "0".into());
                    layer.condition = self.publish(tag, start)?;
                } else {
                    layer.has_else = true;
                }
                self.conditionals.push(layer);
            }
            "/if" => {
                let layer = self
                    .conditionals
                    .pop()
                    .ok_or_else(|| invalid("unmatched IET /if"))?;
                let end = self.doc.blocks.len();
                if !layer.has_else {
                    self.patch(layer.condition, end)?;
                }
                for index in layer.exits {
                    self.patch(index, end)?;
                }
            }
            _ => {
                self.publish(tag, start)?;
            }
        }
        Ok(())
    }
    fn command(
        &mut self,
        name: String,
        fields: Fields,
        c: &Cursor<'_>,
        start: usize,
    ) -> Result<()> {
        let value = |key: &str| fields.get(key).map_or("", String::as_str);
        let body = |s: &str| -> Result<Body> { Ok(Rc::from(self.charset.encode(s)?)) };
        match name.as_str() {
            "" => self.warning(c, start, "iet_empty_command", "empty IET command".into()),
            "&linetag" => {
                let s = value("allow").trim_start_matches([' ', '\t', '\r', '\n']);
                let sign = usize::from(s.starts_with(['+', '-']));
                let n = s[sign..].bytes().take_while(u8::is_ascii_digit).count();
                let allow = n != 0
                    && s[..sign + n]
                        .parse::<i32>()
                        .map_err(|_| invalid("linetag integer overflow"))?
                        != 0;
                self.prefix = if allow {
                    self.charset.encode(value("prefix"))?.first().copied()
                } else {
                    None
                };
                self.automatic = allow && self.prefix.is_none();
                Ok(())
            }
            "&autoinsert" => {
                let new_body = if value("command").is_empty() {
                    None
                } else {
                    Some(body(value("command"))?)
                };
                match value("target") {
                    "blankline" => self.hooks.blank = new_body,
                    "linehead" => self.hooks.head = new_body,
                    "lineend" => self.hooks.tail = new_body,
                    _ => {}
                }
                Ok(())
            }
            "&scpsupport" => {
                let mode = value("mode");
                if fields.is_empty() || mode == "init" {
                    self.hooks.suffix.clear();
                } else if matches!(mode, "add" | "addsp") {
                    let command = value("command");
                    let script = if command.starts_with('@') {
                        body("@")?
                    } else {
                        body(&format!("[{command}]"))?
                    };
                    let key = value("char");
                    require(
                        self.hooks.suffix.len() < 128 || self.hooks.suffix.contains_key(key),
                        "too many IET suffixes",
                    )?;
                    self.hooks.suffix.insert(key.to_owned(), script);
                } else {
                    self.warning(
                        c,
                        start,
                        "iet_preprocessing_mode",
                        "unsupported &scpsupport mode".into(),
                    )?;
                }
                Ok(())
            }
            _ if name.starts_with('&') => self.warning(
                c,
                start,
                "iet_preprocessing_unknown",
                format!("unknown preprocessing command: {name}"),
            ),
            _ => self.emit(name, fields, c.line, start),
        }
    }
    fn bracket(&mut self, c: &mut Cursor<'_>) -> Result<()> {
        let start = c.offset();
        c.advance(1);
        c.space(true, false)?;
        let name = c.operand(b"]", false)?;
        require(
            self.physical_len(&name)? <= 128,
            "IET command name exceeds 128 bytes",
        )?;
        let mut fields = Fields::new();
        let mut positional = 0usize;
        loop {
            c.space(true, true)?;
            require(!c.end(), "unterminated IET tag")?;
            if c.current() == b']' {
                c.advance(1);
                break;
            }
            let mut key = c.operand(b"=]", false)?;
            c.space(true, true)?;
            let value = if c.current() == b'=' {
                c.advance(1);
                c.space(true, true)?;
                if c.current() == b'"' {
                    c.advance(1);
                    let data = c.operand(b"\"", true)?;
                    require(!c.end(), "unterminated IET quote")?;
                    c.advance(1);
                    data
                } else {
                    c.operand(b"]", false)?
                }
            } else {
                let data = key;
                key = positional.to_string();
                positional += 1;
                data
            };
            self.check_name(&key)?;
            fields.insert(key, value);
            require(fields.len() <= 128, "IET parameter count exceeds 128")?;
        }
        if name == "lua" {
            require(fields.is_empty(), "raw Lua header cannot take parameters")?;
            let begin = c.pos;
            let len = c.input[begin..]
                .windows(6)
                .position(|w| w == b"[/lua]")
                .ok_or_else(|| invalid("missing raw Lua terminator"))?;
            require(len <= TOKEN, "IET Lua body exceeds 16 KiB")?;
            fields.insert(
                "script".into(),
                self.charset.decode(&c.input[begin..begin + len])?,
            );
            while c.pos < begin + len + 6 {
                c.advance(1);
            }
        } else {
            require(name != "/lua", "unexpected raw Lua terminator")?;
        }
        self.command(name, fields, c, start)
    }
    fn line_command(&mut self, c: &mut Cursor<'_>, consume_prefix: bool) -> Result<()> {
        let start = c.offset();
        let prefix = c.current();
        if consume_prefix {
            c.advance(1);
        }
        c.space(true, false)?;
        let name = c.operand(b"", false)?;
        require(
            self.physical_len(&name)? <= 128,
            "IET line name exceeds 128 bytes",
        )?;
        c.space(true, false)?;
        let mut operands = Vec::new();
        while !c.end() && c.current() != b'\n' {
            if c.current() == b',' {
                c.advance(1);
            }
            require(operands.len() < 128, "too many IET line operands")?;
            operands.push(c.operand(b",\n", true)?);
        }
        if c.current() == b'\n' {
            c.advance(1);
        }
        if name.is_empty() {
            return Ok(());
        }
        if prefix == b'*' {
            if !self.doc.labels.contains_key(&name) {
                require(
                    self.doc.labels.len() < MAX_LABELS
                        && self.doc.labels.len() + self.doc.blocks.len() < MAX_BLOCKS,
                    "too many IET labels",
                )?;
                self.charge(self.physical_len(&name)?)?;
            }
            self.doc.labels.insert(name, self.doc.blocks.len());
            return Ok(());
        }
        let mut fields = Fields::new();
        for (i, value) in operands.into_iter().enumerate() {
            let Some(aliases) = self.aliases else {
                return self.warning(
                    c,
                    start,
                    "iet_tag_configuration_missing",
                    "line command operands require tag.ini".into(),
                );
            };
            let alias = aliases.get_string(&name, &i.to_string(), "");
            if alias.is_empty() {
                return self.warning(
                    c,
                    start,
                    "iet_line_alias_missing",
                    format!("line operand alias missing for {name}"),
                );
            }
            self.check_name(&alias)?;
            fields.insert(alias, value);
        }
        self.command(name, fields, c, start)
    }
    fn inject(&mut self, c: &mut Cursor<'_>, start: usize, body: Option<Body>) -> Result<()> {
        if c.injected_at.is_some() {
            return Ok(());
        }
        let Some(body) = body else {
            return Ok(());
        };
        self.work += body.len();
        require(self.work <= 32 << 20, "IET hook work budget exceeded")?;
        let mut inner = Cursor {
            input: c_prefix(&body),
            charset: c.charset,
            pos: 0,
            line: c.line,
            head: true,
            injected_at: Some(start),
        };
        self.records(&mut inner)?;
        // Injection restores the outer cursor but the LF counter stays live.
        c.line = inner.line;
        Ok(())
    }
    fn text(&mut self, c: &mut Cursor<'_>) -> Result<()> {
        let start = c.offset();
        if c.head {
            self.inject(c, start, self.hooks.head.clone())?;
        }
        let mut bytes = Vec::new();
        let mut first = None;
        let mut last = &[][..];
        while !c.end() && !matches!(c.current(), b'\n' | b'@' | b'[') {
            if c.space(false, false)? {
                continue;
            }
            let quoted = c.current() == b'\\';
            if quoted {
                c.advance(1);
            }
            if first.is_none() && (quoted || c.current() != b' ') {
                first = Some(bytes.len());
            }
            last = c.character()?;
            bytes.extend_from_slice(last);
            require(bytes.len() <= TOKEN, "IET text exceeds 16 KiB")?;
        }
        if let Some(begin) = first {
            let data = self.charset.decode(&bytes[begin..])?;
            self.emit(
                "print".into(),
                Fields::from([("data".into(), data)]),
                c.line,
                start,
            )?;
        }
        if c.current() == b'\n' {
            if !self.hooks.suffix.is_empty() {
                let tail = self.charset.decode(last)?;
                let hook = self
                    .hooks
                    .suffix
                    .get(&tail)
                    .or_else(|| self.hooks.suffix.get(""))
                    .cloned();
                self.inject(c, start, hook)?;
            }
            self.inject(c, start, self.hooks.tail.clone())?;
            c.advance(1);
        }
        Ok(())
    }
    fn records(&mut self, c: &mut Cursor<'_>) -> Result<()> {
        while !c.end() {
            c.space(false, false)?;
            if c.end() {
                break;
            }
            let start = c.offset();
            let before = c.pos;
            match c.current() {
                b'\n' => {
                    self.inject(c, start, self.hooks.blank.clone())?;
                    c.advance(1);
                }
                b'@' => {
                    c.advance(1);
                    self.emit("@".into(), Fields::new(), c.line, start)?;
                }
                b'[' => self.bracket(c)?,
                b if c.head && (b == b'*' || self.prefix == Some(b)) => {
                    self.line_command(c, true)?
                }
                b if c.head && self.automatic && (b.is_ascii_alphabetic() || b == b'&') => {
                    self.line_command(c, false)?
                }
                _ => self.text(c)?,
            }
            require(c.pos > before, "IET scanner stalled")?;
        }
        Ok(())
    }
}

pub fn decode_iet(bytes: &[u8], source: &str) -> Result<ScriptDocument> {
    decode_iet_with_config(bytes, source, EngineCharset::Utf8, None)
}
pub fn decode_iet_with_config(
    bytes: &[u8],
    source: &str,
    charset: EngineCharset,
    aliases: Option<&IniDocument>,
) -> Result<ScriptDocument> {
    require(bytes.len() <= 8 << 20, "IET physical source exceeds 8 MiB")?;
    let input = c_prefix(bytes);
    if charset == EngineCharset::Utf8 {
        std::str::from_utf8(input)
            .map_err(|e| invalid(format!("{source}: invalid UTF-8 at {}", e.valid_up_to())))?;
    }
    let doc = ScriptDocument {
        source: resource_key(source)?,
        ..Default::default()
    };
    let mut parser = Parser {
        decoded: doc.source.len(),
        doc,
        charset,
        aliases,
        conditionals: Vec::new(),
        warning_bytes: 0,
        work: input.len(),
        hooks: Hooks::default(),
        automatic: true,
        prefix: None,
    };
    let pos = if charset == EngineCharset::Utf8 && input.starts_with(b"\xef\xbb\xbf") {
        3
    } else {
        0
    };
    let mut cursor = Cursor {
        input,
        charset,
        pos,
        line: 1,
        head: true,
        injected_at: None,
    };
    parser.records(&mut cursor).map_err(|e| {
        invalid(format!(
            "{source} line {} byte {}: {e}",
            cursor.line, cursor.pos
        ))
    })?;
    if let Some(layer) = parser.conditionals.last() {
        return Err(invalid(format!(
            "{source}: unclosed if at byte {}",
            layer.start
        )));
    }
    parser.doc.serialized_record_count = parser.doc.blocks.len() + parser.doc.labels.len();
    Ok(parser.doc)
}
