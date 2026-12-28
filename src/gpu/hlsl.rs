// SPDX-License-Identifier: GPL-3.0-or-later
//! Bounded fragment-only profile for the layer shader ABI. Only parsed,
//! type-checked operations reach GLSL. No file lookup or source substitution.
use std::collections::{BTreeMap, BTreeSet};

const INPUT: usize = 256 * 1024;
const OUTPUT: usize = 512 * 1024;
const TOKENS: usize = 65_536;
const UNIFORMS: usize = 128;
const VALUES: usize = 4096;
const LEX_DEPTH: usize = 64;
const EXPR_DEPTH: usize = 32;
const BLOCK_DEPTH: usize = 24;
const MAX_STEPS: usize = 65_536;
const MAX_LOOP: usize = 64;
const MAX_TAPS: usize = 256;
const MAX_FUNCTIONS: usize = 64;
type Check<T> = Result<T, String>;
type Names = BTreeSet<String>;
type States = BTreeMap<String, String>;

fn invalid<T>(reason: &str) -> Check<T> {
    Err(format!("HLSL: {reason}"))
}
fn push(output: &mut String, part: &str) -> Check<()> {
    if part.len() > OUTPUT.saturating_sub(output.len()) {
        return invalid("translated source exceeds 512 KiB");
    }
    output.push_str(part);
    Ok(())
}
fn identifier(s: &str) -> bool {
    let mut chars = s.bytes();
    chars
        .next()
        .is_some_and(|b| b == b'_' || b.is_ascii_alphabetic())
        && chars.all(|b| b == b'_' || b.is_ascii_alphanumeric())
        && s.len() <= 128
}
fn number(s: &str) -> bool {
    s.as_bytes()
        .first()
        .is_some_and(|b| b.is_ascii_digit() || *b == b'.')
        && s != "."
}
fn valid_uniform(s: &str) -> bool {
    !s.starts_with("gl_")
        && !s.starts_with("slp_")
        && !s.contains("__")
        && !matches!(
            s,
            "resultCoord0"
                | "resultCoord1"
                | "main"
                | "attribute"
                | "const"
                | "uniform"
                | "varying"
                | "break"
                | "continue"
                | "do"
                | "for"
                | "while"
                | "if"
                | "else"
                | "in"
                | "out"
                | "inout"
                | "float"
                | "int"
                | "void"
                | "bool"
                | "true"
                | "false"
                | "lowp"
                | "mediump"
                | "highp"
                | "precision"
                | "invariant"
                | "discard"
                | "return"
                | "struct"
                | "vec2"
                | "vec3"
                | "vec4"
                | "mat2"
                | "mat3"
                | "mat4"
                | "ivec2"
                | "ivec3"
                | "ivec4"
                | "bvec2"
                | "bvec3"
                | "bvec4"
                | "sampler2D"
                | "samplerCube"
                | "asm"
                | "class"
                | "union"
                | "enum"
                | "typedef"
                | "template"
                | "this"
                | "packed"
                | "goto"
                | "switch"
                | "default"
                | "inline"
                | "noinline"
                | "volatile"
                | "public"
                | "static"
                | "extern"
                | "external"
                | "interface"
                | "long"
                | "short"
                | "double"
                | "half"
                | "fixed"
                | "unsigned"
                | "input"
                | "output"
                | "namespace"
                | "using"
                | "texture2D"
                | "mix"
                | "clamp"
                | "inversesqrt"
                | "fract"
        )
}
fn lex(input: &str) -> Check<Vec<&str>> {
    if input.is_empty() || input.len() > INPUT || input.as_bytes().contains(&0) {
        return invalid("invalid source length or NUL");
    }
    let src = input.strip_prefix('\u{feff}').unwrap_or(input);
    let b = src.as_bytes();
    let mut out = Vec::new();
    let mut brackets = Vec::new();
    let mut defines = BTreeMap::new();
    let (mut at, mut expanded, mut line_start) = (0usize, 0usize, true);
    while at < b.len() {
        let first = at;
        let c = b[at];
        if c.is_ascii_whitespace() {
            if c == b'\n' || c == b'\r' {
                line_start = true;
            }
            at += 1;
            continue;
        }
        if b[at..].starts_with(b"//") {
            while at < b.len() && !matches!(b[at], b'\r' | b'\n') {
                at += 1;
            }
            continue;
        }
        if b[at..].starts_with(b"/*") {
            let rest = &src[at + 2..];
            let len = rest.find("*/").ok_or("HLSL: unclosed block comment")?;
            line_start |= rest[..len].contains(['\n', '\r']);
            at += len + 4;
            continue;
        }
        if c == b'#' && line_start {
            let line = src[at + 1..].split(['\r', '\n']).next().unwrap_or_default();
            let parts: Vec<_> = line
                .split("//")
                .next()
                .unwrap_or_default()
                .split_ascii_whitespace()
                .collect();
            let ["define", name, value] = parts.as_slice() else {
                return invalid("only numeric object defines are supported");
            };
            if !identifier(name)
                || !number(value)
                || !valid_literal(value)
                || defines.len() >= 128
                || defines.insert(*name, *value).is_some()
            {
                return invalid("invalid or duplicate numeric define");
            }
            at += 1 + line.len();
            continue;
        }
        line_start = false;
        if c == b'_' || c.is_ascii_alphabetic() {
            at += 1;
            while at < b.len() && (b[at] == b'_' || b[at].is_ascii_alphanumeric()) {
                at += 1;
            }
            if at - first > 128 {
                return invalid("identifier exceeds 128 bytes");
            }
        } else if c.is_ascii_digit() || (c == b'.' && b.get(at + 1).is_some_and(u8::is_ascii_digit))
        {
            while b.get(at).is_some_and(u8::is_ascii_digit) {
                at += 1;
            }
            if b.get(at) == Some(&b'.') {
                at += 1;
                while b.get(at).is_some_and(u8::is_ascii_digit) {
                    at += 1;
                }
            }
            if matches!(b.get(at), Some(b'e' | b'E')) {
                at += 1;
                if matches!(b.get(at), Some(b'+' | b'-')) {
                    at += 1;
                }
                let start = at;
                while b.get(at).is_some_and(u8::is_ascii_digit) {
                    at += 1;
                }
                if start == at {
                    return invalid("empty numeric exponent");
                }
            }
            if matches!(b.get(at), Some(b'f' | b'F' | b'h' | b'H')) {
                at += 1;
            }
            if !valid_literal(&src[first..at]) {
                return invalid("invalid numeric literal");
            }
        } else {
            at += 1;
            match c {
                b'(' => brackets.push(b')'),
                b'[' => brackets.push(b']'),
                b'{' => brackets.push(b'}'),
                b')' | b']' | b'}' => {
                    if brackets.pop() != Some(c) {
                        return invalid("mismatched delimiter");
                    }
                }
                b';' | b',' | b'.' | b':' | b'?' => (),
                b'+' | b'-' | b'*' | b'/' | b'=' | b'!' | b'<' | b'>' | b'%' | b'&' | b'|' => {
                    if b.get(at) == Some(&b'=')
                        || (matches!(c, b'+' | b'-' | b'&' | b'|') && b.get(at) == Some(&c))
                    {
                        at += 1;
                    }
                }
                _ => return invalid("unsupported character or preprocessor directive"),
            }
            if brackets.len() > LEX_DEPTH {
                return invalid("lexical nesting limit");
            }
        }
        let token = &src[first..at];
        let token = defines.get(token).copied().unwrap_or(token);
        expanded += token.len() + 1;
        if expanded > OUTPUT || out.len() >= TOKENS {
            return invalid("expanded token budget");
        }
        out.push(token);
    }
    if !brackets.is_empty() {
        return invalid("unclosed delimiter");
    }
    Ok(out)
}
fn valid_literal(s: &str) -> bool {
    if s.len() > 48 {
        return false;
    }
    let t = s.strip_suffix(['f', 'F', 'h', 'H']).unwrap_or(s);
    !t.is_empty() && t.parse::<f32>().is_ok_and(|x| x.is_finite())
}

#[derive(Clone, Copy)]
struct Cursor<'a> {
    tokens: &'a [&'a str],
    pos: usize,
}
impl<'a> Cursor<'a> {
    fn new(tokens: &'a [&'a str]) -> Self {
        Self { tokens, pos: 0 }
    }
    fn at(&self, index: usize) -> &'a str {
        self.tokens.get(self.pos + index).copied().unwrap_or("")
    }
    fn peek(&self) -> &'a str {
        self.at(0)
    }
    fn done(&self) -> bool {
        self.pos == self.tokens.len()
    }
    fn eat(&mut self, s: &str) -> bool {
        if self.peek() == s {
            self.pos += 1;
            true
        } else {
            false
        }
    }
    fn expect(&mut self, s: &str) -> Check<()> {
        if !self.eat(s) {
            return Err(format!("HLSL: expected {s} at token {}", self.pos));
        }
        Ok(())
    }
    fn next(&mut self) -> Check<&'a str> {
        if self.done() {
            return invalid("unexpected end");
        }
        let v = self.peek();
        self.pos += 1;
        Ok(v)
    }
    fn id(&mut self) -> Check<&'a str> {
        let s = self.next()?;
        if !identifier(s) {
            return Err(format!(
                "HLSL: expected identifier at token {}",
                self.pos - 1
            ));
        }
        Ok(s)
    }
    fn int(&mut self) -> Check<usize> {
        self.next()?
            .parse()
            .map_err(|_| "HLSL: expected an unsigned literal".into())
    }
    fn group(&mut self, open: &str, close: &str) -> Check<&'a [&'a str]> {
        self.expect(open)?;
        let (start, mut level) = (self.pos, 1usize);
        loop {
            let t = self.next()?;
            if t == open {
                level += 1;
            }
            if t == close {
                level -= 1;
                if level == 0 {
                    return Ok(&self.tokens[start..self.pos - 1]);
                }
            }
        }
    }
    fn semantic(&mut self) -> Check<String> {
        if self.eat(":") {
            Ok(self.id()?.to_ascii_lowercase())
        } else {
            Ok(String::new())
        }
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Ty {
    Float(u8),
    Int,
    Bool,
}
const F: Ty = Ty::Float(1);
const UV: Ty = Ty::Float(2);
const RGBA: Ty = Ty::Float(4);
impl Ty {
    fn parse(s: &str) -> Option<Self> {
        match s {
            "float" | "half" | "float1" | "half1" => Some(F),
            "float2" | "half2" => Some(UV),
            "float3" | "half3" => Some(Self::Float(3)),
            "float4" | "half4" => Some(RGBA),
            "int" => Some(Self::Int),
            "bool" => Some(Self::Bool),
            _ => None,
        }
    }
    fn gl(self) -> &'static str {
        match self {
            Self::Float(2) => "vec2",
            Self::Float(3) => "vec3",
            Self::Float(4) => "vec4",
            Self::Int => "int",
            Self::Bool => "bool",
            Self::Float(_) => "float",
        }
    }
    fn width(self) -> u8 {
        if let Self::Float(n) = self {
            n
        } else {
            1
        }
    }
    fn mask(self) -> u8 {
        (1u8 << self.width()) - 1
    }
}
#[derive(Clone)]
struct Field {
    kind: String,
    name: String,
    semantic: String,
    out: bool,
}
impl Field {
    fn read(c: &mut Cursor<'_>) -> Check<Self> {
        let out = c.eat("out");
        if !out {
            c.eat("in");
        }
        let kind = c.id()?.to_owned();
        let name = c.id()?.to_owned();
        let semantic = c.semantic()?;
        Ok(Self {
            kind,
            name,
            semantic,
            out,
        })
    }
}
struct Function<'a> {
    ret: String,
    semantic: String,
    params: Vec<Field>,
    body: &'a [&'a str],
    id: usize,
}
/// HLSL register numbers live in separate namespaces. The link step
/// relocates resources by logical name to the layer ABI, never by GL unit.
#[derive(Default)]
struct Registers {
    textures: u32,
    samplers: u32,
    buffers: u32,
}
impl Registers {
    fn read(&mut self, c: &mut Cursor<'_>, class: char) -> Check<()> {
        if !c.eat(":") {
            return Ok(());
        }
        c.expect("register")?;
        c.expect("(")?;
        let slot = c.id()?;
        c.expect(")")?;
        let digits = slot
            .strip_prefix(class)
            .ok_or("HLSL: wrong register class")?;
        if digits.is_empty() || !digits.bytes().all(|v| v.is_ascii_digit()) {
            return invalid("expected a decimal register index");
        }
        let index = digits
            .parse::<u32>()
            .map_err(|_| "HLSL: invalid register index")?;
        let bit = 1u32
            .checked_shl(index)
            .ok_or("HLSL: register exceeds slot budget")?;
        let claimed = match class {
            's' => &mut self.samplers,
            't' => &mut self.textures,
            'b' => &mut self.buffers,
            _ => return invalid("unsupported register class"),
        };
        if *claimed & bit != 0 {
            return invalid("overlapping register declarations");
        }
        *claimed |= bit;
        Ok(())
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(super) enum Composite {
    #[default]
    Layer,
    Replace,
}

#[derive(Default)]
struct Effect {
    vertex: String,
    pixel: String,
    indexed: BTreeMap<usize, States>,
    composite: Composite,
}
fn sampler_setting(map: &mut States, key: &str, value: &str) -> Check<()> {
    let value = if key == "texture" {
        value.to_owned()
    } else {
        value.to_ascii_lowercase()
    };
    match (key, value.as_str()) {
        ("texture", _)
        | ("minfilter" | "magfilter", "linear" | "point")
        | ("addressu" | "addressv", "clamp") => (),
        _ => return invalid("unsupported sampler state"),
    }
    if map.insert(key.to_owned(), value).is_some() {
        return invalid("duplicate sampler state");
    }
    Ok(())
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Filter {
    Draw,
    Point,
    Linear,
}

fn filter(states: &States) -> Check<Filter> {
    if states.get("minfilter") != states.get("magfilter") {
        return invalid("filters must be paired and equal");
    }
    match states.get("minfilter").map(String::as_str) {
        None => Ok(Filter::Draw),
        Some("point") => Ok(Filter::Point),
        Some("linear") => Ok(Filter::Linear),
        _ => invalid("unsupported sampling filter"),
    }
}
impl Effect {
    fn parse(c: &mut Cursor<'_>) -> Check<Self> {
        let mut effect = Self::default();
        c.id()?;
        c.expect("{")?;
        c.expect("pass")?;
        c.id()?;
        c.expect("{")?;
        let mut seen = Names::new();
        while !c.eat("}") {
            let key = c.id()?.to_ascii_lowercase();
            if c.eat("[") {
                let index = c.int()?;
                if index >= 32 {
                    return invalid("effect sampler slot");
                }
                c.expect("]")?;
                c.expect("=")?;
                let wrapped = c.eat("(");
                let value = c.id()?;
                if wrapped {
                    c.expect(")")?;
                }
                sampler_setting(effect.indexed.entry(index).or_default(), &key, value)?;
            } else {
                if !seen.insert(key.clone()) {
                    return invalid("duplicate pass state");
                }
                c.expect("=")?;
                if matches!(key.as_str(), "vertexshader" | "pixelshader") {
                    c.expect("compile")?;
                    let profile = c.id()?.to_ascii_lowercase();
                    let entry = c.id()?.to_owned();
                    c.expect("(")?;
                    c.expect(")")?;
                    match (key.as_str(), profile.as_str()) {
                        ("vertexshader", "vs_2_0" | "vs_3_0") => effect.vertex = entry,
                        ("pixelshader", "ps_2_0" | "ps_3_0") => effect.pixel = entry,
                        _ => return invalid("unsupported effect profile"),
                    }
                } else {
                    let value = c.id()?.to_ascii_lowercase();
                    match (key.as_str(), value.as_str()) {
                        ("cullmode", "none")
                        | ("zenable", "false")
                        | ("alphablendenable", "true") => (),
                        ("alphablendenable", "false") => effect.composite = Composite::Replace,
                        _ => return invalid("unsupported pass state"),
                    }
                }
            }
            c.expect(";")?;
        }
        c.expect("}")?;
        c.eat(";");
        if effect.vertex.is_empty() || effect.pixel.is_empty() {
            return invalid("incomplete effect pass");
        }
        Ok(effect)
    }
}
#[derive(Default)]
struct Program<'a> {
    names: Names,
    uniforms: BTreeMap<String, (Ty, Option<usize>)>,
    constants: Vec<(Ty, String, &'a [&'a str])>,
    textures: Names,
    states: Names,
    legacy: Names,
    samplers: BTreeMap<String, States>,
    structs: BTreeMap<String, Vec<Field>>,
    functions: BTreeMap<String, Function<'a>>,
    effect: Option<Effect>,
}
impl<'a> Program<'a> {
    fn claim(&mut self, name: &str) -> Check<()> {
        if self.names.len() >= 512 || !self.names.insert(name.to_owned()) {
            return invalid("duplicate or excessive global");
        }
        Ok(())
    }
    fn read(mut c: Cursor<'a>) -> Check<Self> {
        let mut p = Self::default();
        let mut registers = Registers::default();
        while !c.done() {
            if c.eat(";") {
                continue;
            }
            if c.eat("technique") {
                if p.effect.is_some() {
                    return invalid("multiple techniques");
                }
                p.effect = Some(Effect::parse(&mut c)?);
                continue;
            }
            if c.eat("struct") {
                let name = c.id()?;
                p.claim(name)?;
                c.expect("{")?;
                let mut fields = Vec::new();
                let mut seen = Names::new();
                while !c.eat("}") {
                    let field = Field::read(&mut c)?;
                    if field.out
                        || Ty::parse(&field.kind).is_none()
                        || !seen.insert(field.name.clone())
                        || fields.len() >= 32
                    {
                        return invalid("unsupported structure field");
                    }
                    fields.push(field);
                    c.expect(";")?;
                }
                c.expect(";")?;
                p.structs.insert(name.to_owned(), fields);
                continue;
            }
            if c.eat("cbuffer") {
                c.id()?;
                registers.read(&mut c, 'b')?;
                c.expect("{")?;
                while !c.eat("}") {
                    let kind = Ty::parse(c.id()?).ok_or("HLSL: invalid cbuffer field")?;
                    let name = c.id()?;
                    p.claim(name)?;
                    p.uniform(&mut c, kind, name)?;
                }
                c.eat(";");
                continue;
            }
            let storage = c.eat("static");
            let constant = c.eat("const");
            let uniform = c.eat("uniform");
            let kind = c.id()?;
            if kind == "Texture2D" && c.eat("<") {
                c.expect("float4")?;
                c.expect(">")?;
            }
            let name = c.id()?;
            p.claim(name)?;
            if c.eat("(") {
                if constant || uniform || p.functions.len() >= MAX_FUNCTIONS {
                    return invalid("function declaration");
                }
                let mut params = Vec::new();
                let mut names = Names::new();
                if c.peek() == "void" && c.at(1) == ")" {
                    c.next()?;
                }
                if !c.eat(")") {
                    loop {
                        let field = Field::read(&mut c)?;
                        if params.len() >= 32 || !names.insert(field.name.clone()) {
                            return invalid("invalid function parameters");
                        }
                        params.push(field);
                        if c.eat(")") {
                            break;
                        }
                        c.expect(",")?;
                    }
                }
                let semantic = c.semantic()?;
                let body = c.group("{", "}")?;
                let id = p.functions.len();
                p.functions.insert(
                    name.to_owned(),
                    Function {
                        ret: kind.to_owned(),
                        semantic,
                        params,
                        body,
                        id,
                    },
                );
                continue;
            }
            if constant {
                let t = Ty::parse(kind).ok_or("HLSL: unsupported constant type")?;
                if uniform || p.constants.len() >= 128 {
                    return invalid("invalid global constant");
                }
                c.expect("=")?;
                let start = c.pos;
                while c.peek() != ";" {
                    c.next()?;
                }
                p.constants
                    .push((t, name.to_owned(), &c.tokens[start..c.pos]));
                c.next()?;
                continue;
            }
            if storage {
                return invalid("static mutable global");
            }
            match kind {
                "texture" | "Texture2D" | "sampler2D" => {
                    if p.textures.len() >= 32 {
                        return invalid("texture count");
                    }
                    match kind {
                        "sampler2D" => registers.read(&mut c, 's')?,
                        "Texture2D" => registers.read(&mut c, 't')?,
                        _ => {}
                    }
                    p.textures.insert(name.to_owned());
                    if kind == "texture" {
                        p.legacy.insert(name.to_owned());
                    }
                    if kind == "sampler2D" {
                        p.samplers.insert(
                            name.to_owned(),
                            States::from([("texture".into(), name.to_owned())]),
                        );
                    }
                    c.expect(";")?;
                }
                "SamplerState" => {
                    registers.read(&mut c, 's')?;
                    p.states.insert(name.to_owned());
                    c.expect(";")?;
                }
                "sampler" => {
                    c.expect("=")?;
                    c.expect("sampler_state")?;
                    c.expect("{")?;
                    let mut map = States::new();
                    while !c.eat("}") {
                        let key = c.id()?.to_ascii_lowercase();
                        c.expect("=")?;
                        let angle = c.eat("<");
                        let value = c.id()?;
                        if angle {
                            c.expect(">")?;
                        }
                        sampler_setting(&mut map, &key, value)?;
                        c.expect(";")?;
                    }
                    c.expect(";")?;
                    if !map.contains_key("texture") || p.samplers.len() >= 32 {
                        return invalid("invalid sampler association");
                    }
                    filter(&map)?;
                    p.samplers.insert(name.to_owned(), map);
                }
                _ => p.uniform(
                    &mut c,
                    Ty::parse(kind).ok_or("HLSL: unsupported global type")?,
                    name,
                )?,
            }
        }
        p.bind_samplers()?;
        Ok(p)
    }
    fn uniform(&mut self, c: &mut Cursor<'a>, ty: Ty, mut name: &'a str) -> Check<()> {
        loop {
            let size = if c.eat("[") {
                let n = c.int()?;
                if n == 0 || n > VALUES {
                    return invalid("uniform array length");
                }
                c.expect("]")?;
                Some(n)
            } else {
                None
            };
            if self.uniforms.len() >= UNIFORMS {
                return invalid("uniform declaration budget");
            }
            self.uniforms.insert(name.to_owned(), (ty, size));
            if !c.eat(",") {
                break;
            }
            name = c.id()?;
            self.claim(name)?;
        }
        c.expect(";")
    }
    fn bind_samplers(&mut self) -> Check<()> {
        if (!self.legacy.is_empty() || self.samplers.keys().any(|k| !self.textures.contains(k)))
            && self.effect.is_none()
        {
            return invalid("legacy resources require one technique and pass");
        }
        for states in self.samplers.values() {
            if !self.textures.contains(&states["texture"]) {
                return invalid("unknown sampler texture");
            }
        }
        if let Some(effect) = &self.effect {
            let mut seen = Names::new();
            for group in effect.indexed.values() {
                let texture = group
                    .get("texture")
                    .ok_or("HLSL: missing indexed texture")?;
                if !seen.insert(texture.clone()) || !self.legacy.contains(texture) {
                    return invalid("invalid indexed texture");
                }
                let mut found = false;
                for states in self
                    .samplers
                    .values_mut()
                    .filter(|s| s.get("texture") == Some(texture))
                {
                    found = true;
                    states.extend(group.clone());
                    filter(states)?;
                }
                if !found {
                    return invalid("indexed texture has no matching sampler");
                }
            }
        }
        Ok(())
    }
}

#[derive(Clone, Debug)]
struct Expr {
    ty: Ty,
    code: String,
    constant: bool,
    integer: Option<i32>,
}
impl Expr {
    fn new(ty: Ty, code: String, constant: bool) -> Check<Self> {
        if code.len() > 64 * 1024 {
            return invalid("expression size limit");
        }
        Ok(Self {
            ty,
            code,
            constant,
            integer: None,
        })
    }
    fn int(value: i32) -> Self {
        Self {
            ty: Ty::Int,
            code: if value < 0 {
                format!("({value})")
            } else {
                value.to_string()
            },
            constant: true,
            integer: Some(value),
        }
    }
    fn literal(s: &str) -> Check<Self> {
        if s.bytes().all(|b| b.is_ascii_digit()) {
            if s.len() > 1 && s.starts_with('0') {
                return invalid("ambiguous leading-zero integer");
            }
            return Ok(Self::int(
                s.parse().map_err(|_| "HLSL: integer out of range")?,
            ));
        }
        let text = s.strip_suffix(['f', 'F', 'h', 'H']).unwrap_or(s);
        let v = text.parse::<f32>().map_err(|_| "HLSL: invalid literal")?;
        if !v.is_finite() {
            return invalid("nonfinite literal");
        }
        Self::new(F, format!("{v:?}"), true)
    }
    fn convert(self, to: Ty) -> Check<Self> {
        if self.ty == to {
            return Ok(self);
        }
        if !matches!(to, Ty::Float(_)) || self.ty == Ty::Bool || self.ty.width() != 1 {
            return invalid("incompatible scalar/vector conversion");
        }
        let value = if let Some(n) = self.integer {
            format!("{n}.0")
        } else if self.ty == Ty::Int {
            format!("float({})", self.code)
        } else {
            self.code
        };
        let code = if to == F {
            value
        } else {
            format!("{}({value})", to.gl())
        };
        Self::new(to, code, self.constant)
    }
    fn float(self) -> Check<Self> {
        if self.ty == Ty::Bool {
            return invalid("boolean used as float");
        }
        if self.ty == Ty::Int {
            self.convert(F)
        } else {
            Ok(self)
        }
    }
    fn unary(self, op: &str) -> Check<Self> {
        if (op == "!") != (self.ty == Ty::Bool) {
            return invalid("unary operand");
        }
        if let Some(n) = self.integer {
            return Ok(Self::int(if op == "-" {
                n.checked_neg().ok_or("HLSL: integer overflow")?
            } else {
                n
            }));
        }
        Self::new(self.ty, format!("({op}{})", self.code), self.constant)
    }
    fn binary(mut self, op: &str, mut rhs: Self) -> Check<Self> {
        let logical = matches!(op, "&&" | "||");
        let equality = matches!(op, "==" | "!=");
        let compare = equality || matches!(op, "<" | ">" | "<=" | ">=");
        let ty = if logical || self.ty == Ty::Bool || rhs.ty == Ty::Bool {
            if !(logical || equality) || self.ty != Ty::Bool || rhs.ty != Ty::Bool {
                return invalid("boolean expression");
            }
            Ty::Bool
        } else if self.ty == Ty::Int && rhs.ty == Ty::Int {
            if let (Some(a), Some(b)) = (self.integer, rhs.integer) {
                if !compare {
                    let result = match op {
                        "+" => a.checked_add(b),
                        "-" => a.checked_sub(b),
                        "*" => a.checked_mul(b),
                        "/" => a.checked_div(b),
                        "%" => a.checked_rem(b),
                        _ => None,
                    };
                    return Ok(Self::int(
                        result.ok_or("HLSL: invalid constant arithmetic")?,
                    ));
                }
            }
            if op == "%" {
                return invalid("dynamic integer remainder");
            }
            if compare {
                Ty::Bool
            } else {
                Ty::Int
            }
        } else {
            if op == "%" {
                return invalid("floating remainder");
            }
            self = self.float()?;
            rhs = rhs.float()?;
            if self.ty != rhs.ty && self.ty != F && rhs.ty != F {
                return invalid("different vector widths");
            }
            if compare {
                if self.ty != F || rhs.ty != F {
                    return invalid("vector comparison");
                }
                Ty::Bool
            } else if self.ty == F {
                rhs.ty
            } else {
                self.ty
            }
        };
        Self::new(
            ty,
            format!("({} {op} {})", self.code, rhs.code),
            self.constant && rhs.constant,
        )
    }
    fn swizzle(self, fields: &str) -> Check<Self> {
        let (ty, _) = swizzle(self.ty, fields, false)?;
        Self::new(ty, format!("({}).{fields}", self.code), self.constant)
    }
}
fn swizzle(ty: Ty, fields: &str, write: bool) -> Check<(Ty, u8)> {
    if ty.width() < 2 || !(1..=4).contains(&fields.len()) {
        return invalid("invalid swizzle width");
    }
    let letters = if fields.bytes().all(|c| b"rgba".contains(&c)) {
        b"rgba"
    } else {
        b"xyzw"
    };
    let mut bits = 0;
    for c in fields.bytes() {
        let i = letters
            .iter()
            .position(|x| *x == c)
            .ok_or("HLSL: invalid swizzle")?;
        if i >= ty.width() as usize || write && bits & (1 << i) != 0 {
            return invalid("swizzle outside vector or duplicate destination");
        }
        bits |= 1 << i;
    }
    Ok((Ty::Float(fields.len() as u8), bits))
}
fn precedence(op: &str) -> u8 {
    match op {
        "||" => 1,
        "&&" => 2,
        "==" | "!=" => 3,
        "<" | ">" | "<=" | ">=" => 4,
        "+" | "-" => 5,
        "*" | "/" | "%" => 6,
        _ => 0,
    }
}
fn call_expr(name: &str, ty: Ty, args: &[Expr], constant: bool) -> Check<Expr> {
    let mut code = String::new();
    push(&mut code, name)?;
    push(&mut code, "(")?;
    for (i, arg) in args.iter().enumerate() {
        if i != 0 {
            push(&mut code, ", ")?;
        }
        push(&mut code, &arg.code)?;
    }
    push(&mut code, ")")?;
    Expr::new(ty, code, constant && args.iter().all(|e| e.constant))
}
fn constructor(to: Ty, mut args: Vec<Expr>) -> Check<Expr> {
    if args.is_empty() {
        return invalid("empty constructor");
    }
    if args.len() == 1 {
        let v = args.pop().ok_or("HLSL: missing constructor value")?;
        if to == Ty::Int && v.ty == F {
            return Expr::new(Ty::Int, format!("int({})", v.code), v.constant);
        }
        return v.convert(to);
    }
    if to.width() < 2
        || args.iter().map(|v| v.ty.width() as usize).sum::<usize>() != to.width() as usize
    {
        return invalid("constructor component count");
    }
    let args = args
        .into_iter()
        .map(Expr::float)
        .collect::<Check<Vec<_>>>()?;
    call_expr(to.gl(), to, &args, true)
}
fn builtin(name: &str, args: Vec<Expr>) -> Check<Expr> {
    if let Some(ty) = Ty::parse(name) {
        return constructor(ty, args);
    }
    let mut args = args
        .into_iter()
        .map(Expr::float)
        .collect::<Check<Vec<_>>>()?;
    let Some(first) = args.first() else {
        return invalid("missing intrinsic operand");
    };
    let a = first.ty;
    let width = args.iter().map(|v| v.ty.width()).max().unwrap_or(1);
    let common = Ty::Float(width);
    let (function, ty) = match (name, args.len()) {
        ("saturate", 1) => {
            args.push(Expr::literal("0.0")?);
            args.push(Expr::literal("1.0")?);
            ("clamp", a)
        }
        ("frac", 1) => ("fract", a),
        ("rsqrt", 1) => ("inversesqrt", a),
        (
            "radians" | "degrees" | "abs" | "sin" | "cos" | "tan" | "asin" | "acos" | "atan"
            | "sqrt" | "exp" | "exp2" | "log" | "log2" | "floor" | "ceil" | "sign" | "normalize",
            1,
        ) => (name, a),
        ("length", 1) => (name, F),
        ("distance" | "dot", 2) if a == args[1].ty => (name, F),
        ("cross", 2) if a == Ty::Float(3) && a == args[1].ty => (name, a),
        ("min" | "max" | "pow" | "atan2" | "step", 2) | ("clamp" | "smoothstep" | "lerp", 3) => {
            let function = match name {
                "lerp" => "mix",
                "atan2" => "atan",
                v => v,
            };
            // HLSL permits scalar broadcast in every argument. Some ESSL
            // overloads accept it only in trailing positions.
            args = args
                .into_iter()
                .map(|v| v.convert(common))
                .collect::<Check<Vec<_>>>()?;
            (function, common)
        }
        ("mul", 2) if a == F || args[1].ty == F => {
            let rhs = args.pop().ok_or("HLSL: missing mul operand")?;
            return args.remove(0).binary("*", rhs);
        }
        _ => {
            return Err(format!(
                "HLSL: unsupported intrinsic or argument list {name}"
            ))
        }
    };
    call_expr(function, ty, &args, true)
}

#[derive(Default)]
struct Bindings {
    uniforms: Names,
    textures: BTreeMap<String, (String, Filter)>,
    constants: BTreeMap<String, Expr>,
    values: usize,
    steps: usize,
    iterations: usize,
    producers: [bool; 2],
}
impl Bindings {
    fn charge(&mut self) -> Check<()> {
        self.steps += 1;
        if self.steps > MAX_STEPS {
            return invalid("translation work budget");
        }
        Ok(())
    }
    fn uniform(&mut self, name: &str, ty: Ty, size: Option<usize>) -> Check<()> {
        if self.uniforms.contains(name) {
            return Ok(());
        }
        let supported = match name {
            "alpha" | "maskTransitionVague" | "maskTransitionStep" => ty == F && size.is_none(),
            "colorMultiply" => ty == Ty::Float(3) && size.is_none(),
            "textureBack" | "textureFore" | "textureMask" => false,
            _ => ty == F || (ty == RGBA && size.is_some()),
        };
        if !supported || !valid_uniform(name) {
            return Err(format!("HLSL: unsupported active uniform {name}"));
        }
        let width = ty.width() as usize * size.unwrap_or(1);
        if width > 256 {
            return invalid("single layer uniform budget");
        }
        self.values += width;
        if self.values > VALUES || self.uniforms.len() + self.textures.len() >= UNIFORMS {
            return invalid("uniform budget");
        }
        self.uniforms.insert(name.to_owned());
        Ok(())
    }
    fn texture(&mut self, name: &str, source: &str, mode: Filter) -> Check<()> {
        if matches!(
            name,
            "alpha" | "maskTransitionVague" | "maskTransitionStep" | "colorMultiply"
        ) || !valid_uniform(name)
        {
            return invalid("texture name conflicts with layer ABI");
        }
        if let Some((prior, filter)) = self.textures.get(name) {
            if prior != source || *filter != mode {
                return invalid("ambiguous active sampler");
            }
            return Ok(());
        }
        let builtin = |name: &str| matches!(name, "textureFore" | "textureBack" | "textureMask");
        if (!builtin(name) && self.textures.keys().filter(|k| !builtin(k)).count() >= 8)
            || self.uniforms.len() + self.textures.len() >= UNIFORMS
        {
            return invalid("active sampler count");
        }
        self.textures
            .insert(name.to_owned(), (source.to_owned(), mode));
        Ok(())
    }
}
#[derive(Clone)]
struct Local {
    name: String,
    expr: Expr,
    mutable: bool,
    lanes: u8,
    record: Option<String>,
}
#[derive(Default)]
struct Compiled {
    header: String,
    body: String,
    calls: BTreeMap<String, usize>,
    taps: usize,
    work: usize,
}
struct Body<'a, 'b> {
    program: &'a Program<'a>,
    used: &'b mut Bindings,
    locals: Vec<Local>,
    structs: Names,
    unavailable: Names,
    start: usize,
    seq: usize,
    out: Option<usize>,
    result: Ty,
    output_record: Option<String>,
    entry: bool,
    code: Compiled,
}
impl<'a, 'b> Body<'a, 'b> {
    fn new(program: &'a Program<'a>, used: &'b mut Bindings) -> Self {
        Self {
            program,
            used,
            locals: vec![],
            structs: Names::new(),
            unavailable: Names::new(),
            start: 0,
            seq: 0,
            out: None,
            result: RGBA,
            output_record: None,
            entry: false,
            code: Compiled::default(),
        }
    }
    fn emit(&mut self, s: &str) -> Check<()> {
        push(&mut self.code.body, s)
    }
    fn local(&self, key: &str) -> Option<usize> {
        self.locals.iter().rposition(|v| v.name == key)
    }
    fn add(
        &mut self,
        name: &str,
        expr: Expr,
        mutable: bool,
        lanes: u8,
        record: Option<String>,
    ) -> Check<usize> {
        if self.locals.len() >= 256
            || self.locals[self.start..].iter().any(|x| x.name == name)
            || self.structs.contains(name)
            || self.unavailable.contains(name)
        {
            return invalid("duplicate or excessive local binding");
        }
        let i = self.locals.len();
        self.locals.push(Local {
            name: name.into(),
            expr,
            mutable,
            lanes,
            record,
        });
        Ok(i)
    }
    fn temporary(&mut self) -> String {
        let s = format!("slp_v{}", self.seq);
        self.seq += 1;
        s
    }
    fn subscript(&mut self, c: &mut Cursor<'_>, depth: usize, len: usize) -> Check<usize> {
        c.expect("[")?;
        let index = self
            .expr(c, 1, depth)?
            .integer
            .ok_or("HLSL: index must be a constant integer")?;
        c.expect("]")?;
        if index < 0 || index as usize >= len {
            return invalid("index out of bounds");
        }
        Ok(index as usize)
    }
    fn expr(&mut self, c: &mut Cursor<'_>, min: u8, depth: usize) -> Check<Expr> {
        if depth > EXPR_DEPTH {
            return invalid("expression nesting limit");
        }
        self.used.charge()?;
        let t = c.next()?;
        let mut value = match t {
            "+" | "-" | "!" => self.expr(c, 7, depth + 1)?.unary(t)?,
            "(" => {
                if Ty::parse(c.peek()).is_some() && c.at(1) == ")" {
                    let ty = Ty::parse(c.next()?).ok_or("HLSL: invalid cast")?;
                    c.next()?;
                    constructor(ty, vec![self.expr(c, 7, depth + 1)?])?
                } else {
                    let inner = self.expr(c, 1, depth + 1)?;
                    c.expect(")")?;
                    inner
                }
            }
            "true" | "false" => Expr::new(Ty::Bool, t.to_owned(), true)?,
            _ if number(t) => Expr::literal(t)?,
            _ if identifier(t) && c.eat("(") => self.invoke(c, t, depth + 1)?,
            _ if identifier(t) => self.reference(c, t, depth + 1)?,
            _ => return invalid("expected expression"),
        };
        while matches!(c.peek(), "." | "[") {
            self.used.charge()?;
            let component = if c.eat(".") {
                c.id()?
            } else {
                // A packed array has two independent bounds, e.g. taps[row][lane].
                // Emit a static component so GLES 2 never has to index a vector dynamically.
                let width = value.ty.width();
                if width < 2 {
                    return invalid("a scalar has no vector components");
                }
                let lane = self.subscript(c, depth + 1, usize::from(width))?;
                ["x", "y", "z", "w"][lane]
            };
            value = value.swizzle(component)?;
        }
        let mut chain = 0;
        while precedence(c.peek()) >= min {
            chain += 1;
            if chain > 512 {
                return invalid("operator chain budget");
            }
            let op = c.next()?;
            let rhs = self.expr(c, precedence(op) + 1, depth + 1)?;
            value = value.binary(op, rhs)?;
        }
        if min == 1 && c.eat("?") {
            if value.ty != Ty::Bool {
                return invalid("ternary requires a boolean condition");
            }
            let yes = self.expr(c, 1, depth + 1)?;
            c.expect(":")?;
            let no = self.expr(c, 1, depth + 1)?;
            let ty = if yes.ty == no.ty {
                yes.ty
            } else {
                Ty::Float(yes.ty.width().max(no.ty.width()))
            };
            let (yes, no) = (yes.convert(ty)?, no.convert(ty)?);
            value = Expr::new(
                ty,
                format!("({} ? {} : {})", value.code, yes.code, no.code),
                value.constant && yes.constant && no.constant,
            )?;
        }
        Ok(value)
    }
    fn invoke(&mut self, c: &mut Cursor<'_>, name: &str, depth: usize) -> Check<Expr> {
        if name == "tex2D" {
            let sampler = c.id()?;
            let program = self.program;
            let state = program
                .samplers
                .get(sampler)
                .ok_or("HLSL: unknown tex2D sampler")?;
            let logical = state.get("texture").ok_or("HLSL: sampler association")?;
            self.used.texture(logical, sampler, filter(state)?)?;
            return self.sample(c, logical, depth);
        }
        let mut args = Vec::new();
        if !c.eat(")") {
            loop {
                if args.len() >= 32 {
                    return invalid("call argument count");
                }
                args.push(self.expr(c, 1, depth)?);
                if c.eat(")") {
                    break;
                }
                c.expect(",")?;
            }
        }
        if let Some(fun) = self.program.functions.get(name) {
            if !fun.semantic.is_empty() || fun.params.len() != args.len() {
                return invalid("helper signature");
            }
            let result = Ty::parse(&fun.ret).ok_or("HLSL: helper result type")?;
            let mut values = Vec::new();
            for (param, arg) in fun.params.iter().zip(args) {
                if param.out || !param.semantic.is_empty() {
                    return invalid("helper parameter qualifier");
                }
                values.push(
                    arg.convert(Ty::parse(&param.kind).ok_or("HLSL: helper parameter type")?)?,
                );
            }
            *self.code.calls.entry(name.to_owned()).or_default() += 1;
            return call_expr(&format!("slp_fn{}", fun.id), result, &values, false);
        }
        builtin(name, args)
    }
    fn sample(&mut self, c: &mut Cursor<'_>, name: &str, depth: usize) -> Check<Expr> {
        self.code.taps += 1;
        if self.code.taps > MAX_TAPS {
            return invalid("texture sampling budget");
        }
        c.expect(",")?;
        let uv = self.expr(c, 1, depth)?;
        if uv.ty != UV {
            return invalid("texture sampling requires float2 coordinates");
        }
        c.expect(")")?;
        Expr::new(RGBA, format!("texture2D({name}, {})", uv.code), false)
    }
    fn key(&self, c: &mut Cursor<'_>, base: &str) -> Check<String> {
        if self.structs.contains(base) {
            c.expect(".")?;
            Ok(format!("{base}.{}", c.id()?))
        } else {
            Ok(base.into())
        }
    }
    fn access(&self, c: &mut Cursor<'_>, key: &str, write: bool) -> Check<(usize, u8, Expr)> {
        let idx = self
            .local(key)
            .ok_or("HLSL: unbound or unsupported variable")?;
        let binding = &self.locals[idx];
        if write && !binding.mutable {
            return invalid("read-only destination");
        }
        let mut expr = binding.expr.clone();
        let mut bits = expr.ty.mask();
        if let Some(field) = &binding.record {
            if c.eat(".") {
                c.expect(field)?;
            } else if write {
                return invalid("structure write requires its RGBA field");
            }
        }
        if c.eat(".") {
            let mask = c.id()?;
            let (ty, subset) = swizzle(expr.ty, mask, write)?;
            bits = subset;
            expr = Expr::new(ty, format!("{}.{mask}", expr.code), expr.constant)?;
        }
        if !write && bits & binding.lanes != bits {
            return invalid("read of uninitialized components");
        }
        Ok((idx, bits, expr))
    }
    fn reference(&mut self, c: &mut Cursor<'_>, name: &str, depth: usize) -> Check<Expr> {
        let key = self.key(c, name)?;
        if self.local(&key).is_some() {
            return Ok(self.access(c, &key, false)?.2);
        }
        if self.unavailable.contains(&key) {
            return invalid("active input has no layer producer");
        }
        if let Some(v) = self.used.constants.get(&key) {
            return Ok(v.clone());
        }
        if let Some(&(ty, count)) = self.program.uniforms.get(&key) {
            self.used.uniform(name, ty, count)?;
            let code = if let Some(n) = count {
                let value = self.subscript(c, depth, n)?;
                format!("{name}[{value}]")
            } else {
                name.to_owned()
            };
            return Expr::new(ty, code, false);
        }
        if self.program.textures.contains(name)
            && !self.program.legacy.contains(name)
            && !self.program.samplers.contains_key(name)
        {
            c.expect(".")?;
            c.expect("Sample")?;
            c.expect("(")?;
            let state = c.id()?;
            if !self.program.states.contains(state) {
                return invalid("Texture2D.Sample requires a declared SamplerState");
            }
            self.used.texture(name, state, Filter::Draw)?;
            return self.sample(c, name, depth);
        }
        Err(format!("HLSL: unknown identifier {name}"))
    }
}

fn target(semantic: &str) -> bool {
    matches!(semantic, "color" | "color0" | "sv_target" | "sv_target0")
}
fn coord(s: &str) -> Option<usize> {
    match s {
        "texcoord" | "texcoord0" => Some(0),
        "texcoord1" => Some(1),
        _ => None,
    }
}
fn vertex(fun: &Function<'_>) -> Check<[bool; 2]> {
    // A fragment-only adapter cannot reproduce arbitrary vertex programs.
    // Accept only direct assignments of matching semantic producers.
    if fun.ret != "void" || !fun.semantic.is_empty() {
        return invalid("vertex stage must pass through POSITION and UVs");
    }
    let (mut inputs, mut outputs) = (BTreeMap::new(), BTreeMap::new());
    for p in &fun.params {
        let (slot, ty) = match p.semantic.as_str() {
            "position" | "sv_position" => (2, RGBA),
            s => (coord(s).ok_or("HLSL: unsupported vertex semantic")?, UV),
        };
        let table = if p.out { &mut outputs } else { &mut inputs };
        if Ty::parse(&p.kind) != Some(ty) || table.values().any(|&i| i == slot) {
            return invalid("vertex parameter layout");
        }
        table.insert(p.name.as_str(), slot);
    }
    if !outputs.values().any(|&i| i == 2) {
        return invalid("vertex stage has no POSITION");
    }
    let produced = std::array::from_fn(|slot| outputs.values().any(|&i| i == slot));
    let mut body = Cursor::new(fun.body);
    while !body.done() {
        if body.eat(";") {
            continue;
        }
        let key = body.id()?;
        let expected = outputs
            .remove(key)
            .ok_or("HLSL: non-pass-through vertex destination")?;
        body.expect("=")?;
        if inputs.get(body.id()?) != Some(&expected) {
            return invalid("vertex semantic remapping");
        }
        body.expect(";")?;
    }
    if !outputs.is_empty() {
        return invalid("incomplete vertex outputs");
    }
    Ok(produced)
}
fn output_field(program: &Program<'_>, kind: &str) -> Check<String> {
    let fields = program
        .structs
        .get(kind)
        .ok_or("HLSL: unknown output type")?;
    let [field] = fields.as_slice() else {
        return invalid("exactly one output field is required");
    };
    if Ty::parse(&field.kind) != Some(RGBA) || !target(&field.semantic) {
        return invalid("invalid output field semantic");
    }
    Ok(field.name.clone())
}
impl Body<'_, '_> {
    fn pixel_input(&mut self, key: &str, p: &Field, seen: &mut [bool; 2]) -> Check<()> {
        if let Some(index) = coord(&p.semantic) {
            if seen[index] || Ty::parse(&p.kind) != Some(UV) {
                return invalid("invalid TEXCOORD layout");
            }
            seen[index] = true;
            if !self.used.producers[index] {
                self.unavailable.insert(key.to_owned());
                return Ok(());
            }
            let tmp = self.temporary();
            self.emit(&format!("vec2 {tmp} = resultCoord{index};\n"))?;
            self.add(key, Expr::new(UV, tmp, false)?, true, UV.mask(), None)?;
        } else {
            // Unsupported inputs can occur in a shared packet, but the
            // fragment may never reference them.
            self.unavailable.insert(key.to_owned());
        }
        Ok(())
    }
    fn setup_entry(&mut self, fun: &Function<'_>) -> Check<()> {
        self.entry = true;
        self.code.header = "void main()".into();
        self.emit("void main() {\n")?;
        let program = self.program;
        let mut seen = [false; 2];
        for p in &fun.params {
            if p.out {
                if fun.ret != "void"
                    || self.out.is_some()
                    || !target(&p.semantic)
                    || Ty::parse(&p.kind) != Some(RGBA)
                {
                    return invalid("expected one out float4 COLOR0 or SV_Target0");
                }
                let tmp = self.temporary();
                self.emit(&format!("vec4 {tmp};\n"))?;
                let idx = self.add(&p.name, Expr::new(RGBA, tmp, false)?, true, 0, None)?;
                self.out = Some(idx);
            } else if let Some(fields) = program.structs.get(&p.kind) {
                if !p.semantic.is_empty() {
                    return invalid("packet has an extra semantic");
                }
                self.structs.insert(p.name.clone());
                for f in fields {
                    self.pixel_input(&format!("{}.{}", p.name, f.name), f, &mut seen)?;
                }
            } else {
                if Ty::parse(&p.kind).is_none() {
                    return invalid("unsupported entry parameter");
                }
                self.pixel_input(&p.name, p, &mut seen)?;
            }
        }
        match fun.ret.as_str() {
            "void" if self.out.is_some() && fun.semantic.is_empty() => (),
            kind if Ty::parse(kind) == Some(RGBA) && target(&fun.semantic) => (),
            kind if fun.semantic.is_empty() && self.program.structs.contains_key(kind) => {
                self.output_record = Some(output_field(self.program, kind)?);
            }
            _ => return invalid("fragment needs exactly one float4 COLOR0 or SV_Target output"),
        }
        Ok(())
    }
    fn setup_helper(&mut self, fun: &Function<'_>) -> Check<()> {
        self.result = Ty::parse(&fun.ret).ok_or("HLSL: unsupported helper result")?;
        let mut params = Vec::new();
        for p in &fun.params {
            let ty = Ty::parse(&p.kind).ok_or("HLSL: unsupported helper input")?;
            let name = self.temporary();
            params.push(format!("{} {name}", ty.gl()));
            self.add(&p.name, Expr::new(ty, name, false)?, true, ty.mask(), None)?;
        }
        self.code.header = format!(
            "{} slp_fn{}({})",
            self.result.gl(),
            fun.id,
            params.join(", ")
        );
        self.emit(&format!("{} {{\n", self.code.header))
    }
    fn finish_out(&mut self) -> Check<()> {
        let i = self.out.ok_or("HLSL: missing return value")?;
        if self.locals[i].lanes != RGBA.mask() {
            return invalid("unwritten output components");
        }
        self.emit(&format!("gl_FragColor = {};\n", self.locals[i].expr.code))
    }
    fn returned(&mut self, c: &mut Cursor<'_>) -> Check<()> {
        if self.out.is_some() {
            c.expect(";")?;
            self.finish_out()?;
            return self.emit("return;\n");
        }
        if let Some(field) = &self.output_record {
            let idx = self
                .local(c.peek())
                .ok_or("HLSL: expected a result structure")?;
            if self.locals[idx].record.as_ref() != Some(field) || c.at(1) != ";" {
                return invalid("result structure mismatch");
            }
        }
        let value = self.expr(c, 1, 0)?.convert(self.result)?;
        c.expect(";")?;
        if self.entry {
            self.emit(&format!("gl_FragColor = {};\nreturn;\n", value.code))
        } else {
            self.emit(&format!("return {};\n", value.code))
        }
    }
    fn declaration(&mut self, c: &mut Cursor<'_>) -> Check<()> {
        let constant = c.eat("const");
        let kind = c.id()?;
        let record = if self.program.structs.contains_key(kind) {
            Some(output_field(self.program, kind)?)
        } else {
            None
        };
        let ty = if record.is_some() {
            RGBA
        } else {
            Ty::parse(kind).ok_or("HLSL: invalid local type")?
        };
        loop {
            let name = c.id()?;
            let tmp = self.temporary();
            let mut expr = Expr::new(ty, tmp.clone(), constant)?;
            let mut lanes = 0;
            let qualifier = if constant { "const " } else { "" };
            self.emit(&format!("{qualifier}{} {tmp}", ty.gl()))?;
            if c.eat("=") {
                let value = self.expr(c, 1, 0)?.convert(ty)?;
                if constant && !value.constant {
                    return invalid("nonconstant initializer");
                }
                if constant {
                    expr.integer = value.integer;
                }
                self.emit(&format!(" = {}", value.code))?;
                lanes = ty.mask();
            } else if constant {
                return invalid("uninitialized local constant");
            }
            self.add(name, expr, !constant, lanes, record.clone())?;
            self.emit(";\n")?;
            if !c.eat(",") {
                break;
            }
        }
        c.expect(";")
    }
    fn assignment(&mut self, c: &mut Cursor<'_>) -> Check<()> {
        let base = c.id()?;
        let key = self.key(c, base)?;
        let (idx, bits, dest) = self.access(c, &key, true)?;
        let op = c.next()?;
        if !matches!(op, "=" | "+=" | "-=" | "*=" | "/=") {
            return invalid("unsupported assignment");
        }
        if op != "=" && self.locals[idx].lanes & bits != bits {
            return invalid("compound write to uninitialized component");
        }
        let value = self.expr(c, 1, 0)?.convert(dest.ty)?;
        c.expect(";")?;
        self.locals[idx].lanes |= bits;
        self.emit(&format!("{} {op} {};\n", dest.code, value.code))
    }
    fn block(&mut self, c: &mut Cursor<'_>, depth: usize) -> Check<bool> {
        if depth > BLOCK_DEPTH {
            return invalid("block nesting limit");
        }
        while !c.done() {
            if self.statement(c, depth)? {
                while c.eat(";") {}
                if !c.done() {
                    return invalid("unreachable statement after return");
                }
                return Ok(true);
            }
        }
        Ok(false)
    }
    fn scoped(&mut self, c: &mut Cursor<'_>, depth: usize) -> Check<bool> {
        if depth > BLOCK_DEPTH {
            return invalid("statement nesting limit");
        }
        let old = self.start;
        self.start = self.locals.len();
        self.emit("{\n")?;
        let returned = if c.peek() == "{" {
            let tokens = c.group("{", "}")?;
            self.block(&mut Cursor::new(tokens), depth)?
        } else {
            self.statement(c, depth)?
        };
        self.emit("}\n")?;
        self.locals.truncate(self.start);
        self.start = old;
        Ok(returned)
    }
    fn conditional(&mut self, c: &mut Cursor<'_>, depth: usize) -> Check<bool> {
        c.expect("(")?;
        let cond = self.expr(c, 1, 0)?;
        c.expect(")")?;
        if cond.ty != Ty::Bool {
            return invalid("if requires a scalar boolean");
        }
        self.emit(&format!("if ({}) ", cond.code))?;
        let before: Vec<_> = self.locals.iter().map(|v| v.lanes).collect();
        let yes = self.scoped(c, depth + 1)?;
        let after: Vec<_> = self.locals.iter().map(|v| v.lanes).collect();
        for (v, &mask) in self.locals.iter_mut().zip(&before) {
            v.lanes = mask;
        }
        let no = if c.eat("else") {
            self.emit("else ")?;
            self.scoped(c, depth + 1)?
        } else {
            false
        };
        for (v, &mask) in self.locals.iter_mut().zip(&after) {
            if no {
                v.lanes = mask;
            } else if !yes {
                v.lanes &= mask;
            }
        }
        Ok(yes && no)
    }
    fn loop_body(&mut self, c: &mut Cursor<'_>, depth: usize) -> Check<()> {
        c.expect("(")?;
        c.expect("int")?;
        let name = c.id()?;
        c.expect("=")?;
        let mut i = self
            .expr(c, 1, 0)?
            .integer
            .ok_or("HLSL: nonconstant loop start")?;
        c.expect(";")?;
        c.expect(name)?;
        let op = c.next()?;
        let limit = self
            .expr(c, 1, 0)?
            .integer
            .ok_or("HLSL: nonconstant loop bound")?;
        c.expect(";")?;
        let increment = if matches!(c.peek(), "++" | "--") {
            let op = c.next()?;
            c.expect(name)?;
            if op == "++" {
                1
            } else {
                -1
            }
        } else {
            c.expect(name)?;
            match c.next()? {
                "++" => 1,
                "--" => -1,
                sign @ ("+=" | "-=") => {
                    let delta = self
                        .expr(c, 1, 0)?
                        .integer
                        .ok_or("HLSL: nonconstant loop step")?;
                    if sign == "+=" {
                        delta
                    } else {
                        delta.checked_neg().ok_or("HLSL: loop step overflow")?
                    }
                }
                _ => return invalid("unsupported loop step"),
            }
        };
        c.expect(")")?;
        if !(matches!(op, "<" | "<=") && increment > 0 || matches!(op, ">" | ">=") && increment < 0)
        {
            return invalid("nonmonotone or unsupported loop");
        }
        let start = c.pos;
        if c.peek() == "{" {
            c.group("{", "}")?;
        } else {
            if matches!(c.peek(), "if" | "for" | "return") {
                return invalid("control flow requires a braced loop");
            }
            while !c.eat(";") {
                c.next()?;
            }
        }
        let tokens = &c.tokens[start..c.pos];
        let mut count = 0;
        while match op {
            "<" => i < limit,
            "<=" => i <= limit,
            ">" => i > limit,
            _ => i >= limit,
        } {
            self.used.iterations += 1;
            count += 1;
            if count > MAX_LOOP || self.used.iterations > 512 {
                return invalid("loop expansion budget");
            }
            let len = self.locals.len();
            self.add(name, Expr::int(i), false, 1, None)?;
            let mut iteration = Cursor::new(tokens);
            if self.scoped(&mut iteration, depth + 1)? || !iteration.done() {
                return invalid("unsupported loop exit");
            }
            self.locals.truncate(len);
            i = i.checked_add(increment).ok_or("HLSL: induction overflow")?;
        }
        if count == 0 {
            return invalid("empty loop range");
        }
        Ok(())
    }
    fn statement(&mut self, c: &mut Cursor<'_>, depth: usize) -> Check<bool> {
        self.used.charge()?;
        if c.eat(";") {
            return Ok(false);
        }
        if c.peek() == "{" {
            return self.scoped(c, depth + 1);
        }
        if c.eat("if") {
            return self.conditional(c, depth);
        }
        if c.eat("return") {
            self.returned(c)?;
            return Ok(true);
        }
        if c.eat("discard") {
            c.expect(";")?;
            self.emit("discard;\n")?;
            return Ok(true);
        }
        if c.eat("clip") {
            c.expect("(")?;
            let v = self.expr(c, 1, 0)?.float()?;
            c.expect(")")?;
            c.expect(";")?;
            let test = if v.ty == F {
                format!("{} < 0.0", v.code)
            } else {
                format!("any(lessThan({}, {}(0.0)))", v.code, v.ty.gl())
            };
            self.emit(&format!("if ({test}) discard;\n"))?;
        } else if c.eat("for") {
            self.loop_body(c, depth)?;
        } else if c.peek() == "[" {
            c.expect("[")?;
            c.expect("unroll")?;
            c.expect("]")?;
            c.expect("for")?;
            self.loop_body(c, depth)?;
        } else if c.peek() == "const"
            || Ty::parse(c.peek()).is_some()
            || self.program.structs.contains_key(c.peek())
        {
            self.declaration(c)?;
        } else {
            self.assignment(c)?;
        }
        Ok(false)
    }
    fn compile(mut self, _name: &str, fun: &Function<'_>, entry: bool) -> Check<Compiled> {
        let start = self.used.steps;
        if entry {
            self.setup_entry(fun)?;
        } else {
            self.setup_helper(fun)?;
        }
        let mut c = Cursor::new(fun.body);
        let returned = self.block(&mut c, 0)?;
        if !returned {
            self.finish_out()?;
        }
        self.emit("}\n")?;
        self.code.work = self.used.steps - start;
        Ok(self.code)
    }
}

/// Pass metadata is separate from the generated shader source. In particular,
/// comments in a mounted program cannot change sampling or blending.
pub(super) struct Translation {
    pub fragment: String,
    pub composite: Composite,
    textures: BTreeMap<String, (String, Filter)>,
}

impl Translation {
    pub fn point_filter(&self, name: &str) -> Check<bool> {
        let (_, filter) = self
            .textures
            .get(name)
            .ok_or("HLSL: unknown linked sampler")?;
        Ok(*filter == Filter::Point)
    }
}

fn build(program: &Program<'_>) -> Check<Translation> {
    let mut used = Bindings {
        producers: [true; 2],
        ..Bindings::default()
    };
    let entry = if let Some(effect) = &program.effect {
        let vs = program
            .functions
            .get(&effect.vertex)
            .ok_or("HLSL: missing declared vertex shader")?;
        used.producers = vertex(vs)?;
        effect.pixel.as_str()
    } else if program.functions.contains_key("ps") {
        "ps"
    } else {
        "main"
    };
    let fragment = program
        .functions
        .get(entry)
        .ok_or("HLSL: missing fragment entry")?;
    let mut constants = String::new();
    for (i, (ty, name, tokens)) in program.constants.iter().enumerate() {
        let mut c = Cursor::new(tokens);
        let value = Body::new(program, &mut used)
            .expr(&mut c, 1, 0)?
            .convert(*ty)?;
        if !c.done() || !value.constant {
            return invalid("global initializer is not constant");
        }
        let local = format!("slp_k{i}");
        push(
            &mut constants,
            &format!("const {} {local} = {};\n", ty.gl(), value.code),
        )?;
        used.constants.insert(
            name.clone(),
            Expr {
                code: local,
                ..value
            },
        );
    }
    let main = Body::new(program, &mut used).compile(entry, fragment, true)?;
    let mut pending: Vec<_> = main.calls.keys().cloned().collect();
    let mut compiled: BTreeMap<String, Compiled> = BTreeMap::new();
    let mut size = main.body.len() + constants.len();
    while let Some(name) = pending.pop() {
        if name == entry {
            return invalid("recursive shader entry");
        }
        if compiled.contains_key(&name) {
            continue;
        }
        let fun = program.functions.get(&name).ok_or("HLSL: missing helper")?;
        let item = Body::new(program, &mut used).compile(&name, fun, false)?;
        size += item.body.len();
        if size > OUTPUT {
            return invalid("combined source budget");
        }
        pending.extend(item.calls.keys().cloned());
        compiled.insert(name, item);
    }
    let mut out = String::new();
    push(&mut out, "#version 100\n")?;
    push(&mut out,"precision highp float;\nprecision highp int;\nvarying highp vec2 resultCoord0;\nvarying highp vec2 resultCoord1;\n")?;
    for name in used.textures.keys() {
        push(&mut out, &format!("uniform highp sampler2D {name};\n"))?;
    }
    for name in &used.uniforms {
        let (ty, count) = program.uniforms[name];
        let size = count.map(|n| format!("[{n}]")).unwrap_or_default();
        push(&mut out, &format!("uniform {} {name}{size};\n", ty.gl()))?;
    }
    push(&mut out, &constants)?;
    // Emit callees first. Charge each use, so a short DAG of repeated calls
    // cannot bypass the instruction or texture-fetch ceilings.
    let mut costs: BTreeMap<String, (usize, usize)> = BTreeMap::new();
    compiled.insert(entry.to_owned(), main);
    while !compiled.is_empty() {
        let key = compiled
            .iter()
            .find(|(_, item)| item.calls.keys().all(|k| costs.contains_key(k)))
            .map(|(k, _)| k.clone())
            .ok_or("HLSL: recursive function graph")?;
        let item = compiled.remove(&key).ok_or("HLSL: dependency order")?;
        let (mut work, mut taps) = (item.work, item.taps);
        for (callee, n) in &item.calls {
            let (w, t) = costs[callee];
            work = work.saturating_add(w.saturating_mul(*n));
            taps = taps.saturating_add(t.saturating_mul(*n));
        }
        if work > MAX_STEPS || taps > MAX_TAPS {
            return invalid("expanded helper work budget");
        }
        costs.insert(key, (work, taps));
        push(&mut out, &item.body)?;
    }
    Ok(Translation {
        fragment: out,
        composite: program
            .effect
            .as_ref()
            .map_or(Composite::Layer, |e| e.composite),
        textures: used.textures,
    })
}

/// Translate a complete mounted HLSL fragment and its single pass.
pub(super) fn translate(source: &str) -> Check<Translation> {
    let tokens = lex(source)?;
    let program = Program::read(Cursor::new(&tokens))?;
    build(&program)
}

#[cfg(test)]
mod tests {
    use super::{translate, Composite};

    fn fx(pixel: &str, states: &str) -> String {
        format!(
            r#"
            texture textureFore;
            texture textureMask;
            sampler ink = sampler_state {{ Texture=<textureFore>; }};
            sampler matte = sampler_state {{
                Texture=<textureMask>; MinFilter=LINEAR; MagFilter=Linear;
                AddressU=Clamp; AddressV=CLAMP;
            }};
            float alpha;
            float3 colorMultiply;
            float maskTransitionStep;
            float maskTransitionVague;
            float amount;
            float kernel[4];
            void passUV(float4 src:POSITION, float2 p:TEXCOORD0, float2 q:TEXCOORD1,
                        out float4 dst:POSITION, out float2 u:TEXCOORD0, out float2 v:TEXCOORD1) {{
                dst=src; u=p; v=q;
            }}
            void shade(float2 uv:TEXCOORD1, out float4 output:COLOR0) {{
                {pixel}
            }}
            technique test {{pass run {{
                VertexShader = compile vs_2_0 passUV();
                PixelShader = compile ps_3_0 shade();
                CullMode=None; ZEnable=false; AlphaBlendEnable=true;
                {states}
            }}}}
        "#
        )
    }
    #[test]
    fn legacy_blur_unrolls_signed_offsets_and_applies_mask() {
        let code = fx(
            r#"
            float4 sum=tex2D(ink,uv)*kernel[0];
            for (int tap=1;tap<=3;++tap) {
                float2 delta=float2(amount*tap,0);
                sum+=tex2D(ink,uv+delta)*kernel[tap];
                sum+=tex2D(ink,uv-delta)*kernel[tap];
            }
            float coverage=tex2D(matte,uv).a;
            output.rgb=sum.bgr*colorMultiply;
            output.a=sum.a*alpha*saturate((coverage-maskTransitionStep)/maskTransitionVague);
        "#,
            "Texture[7]=(textureFore); MinFilter[7]=POINT; MagFilter[7]=POINT;",
        );
        let pass = translate(&code).unwrap();
        assert_eq!(pass.composite, Composite::Layer);
        assert!(pass.point_filter("textureFore").unwrap());
        assert!(!pass.point_filter("textureMask").unwrap());
        let gl = pass.fragment;
        assert!(gl.starts_with("#version 100\n"));
        assert_eq!(gl.matches("texture2D(textureFore,").count(), 7);
        assert!(gl.contains("uniform float kernel[4];"));
        assert_eq!(gl.matches("kernel[3]").count(), 2);
        assert!(gl.contains("uniform vec3 colorMultiply;"));
        assert!(gl.contains("texture2D(textureMask,"));
        assert!(gl.contains("clamp("));
        assert!(gl.contains("gl_FragColor ="));
        assert!(!gl.contains("sampler_state") && !gl.contains("for ("));
    }
    #[test]
    fn modern_texture_packets_and_packed_vectors() {
        let gl=translate(r#"
            struct Packet { float4 unused:SV_Position; float2 back:TEXCOORD; float2 fore:TEXCOORD1; };
            struct ResultColor {float4 element:SV_Target0;};
            Texture2D<float4> textureFore;
            Texture2D textureBack;
            SamplerState useDraw;
            cbuffer Layer { float alpha; float3 colorMultiply; };
            cbuffer Layer { float4 taps[2]; float3 unused; };
            ResultColor main(Packet input) {
                float4 a=textureBack.Sample(useDraw,input.back);
                float4 b=textureFore.Sample(useDraw,input.fore);
                ResultColor output;
                output.element=float4(lerp(a.rgb,b.rgb,taps[0].r)*colorMultiply,alpha*taps[1].a);
                return output;
            }
        "#).unwrap().fragment;
        assert!(gl.contains("uniform vec4 taps[2];"));
        assert!(gl.contains("mix("));
        assert!(gl.contains("= resultCoord0;") && gl.contains("= resultCoord1;"));
        assert!(
            !gl.contains("unused") && !gl.contains("SV_Target") && !gl.contains("selenis-filter")
        );
        assert_eq!(gl.matches("texture2D(").count(), 2);
    }
    #[test]
    fn constants_comments_qualifiers_and_helpers() {
        let code = "\u{feff}/* \u{5b57} */\n#define VALUE .25f\n".to_owned()
            + r#"
            const float3 luma=float3(0.2,0.3,0.5);
            float amount;
            float light(float3 rgb) {return saturate(dot(rgb,luma)*amount);}
            sampler2D textureFore;
            float4 ps(float2 t:TEXCOORD1):COLOR {
                float4 p=tex2D(textureFore,t);
                if(p.a<VALUE) { discard; }
                p.rgb=light(p.rgb);
                return p;
            }
        "#;
        let gl = translate(&code).unwrap().fragment;
        assert!(gl.contains("const vec3 slp_k0"));
        assert!(gl.contains("0.25") && gl.contains("discard;"));
        assert!(gl.find("float slp_fn").unwrap() < gl.find("void main").unwrap());
        assert!(!gl.contains("#define"));
    }
    #[test]
    fn selected_entry_is_explicit_and_has_no_error_fallback() {
        let both = r#"
            float chosen; float other;
            float4 main():SV_Target {return other;}
            float4 ps(float3 inactive:NORMAL):COLOR0 {return chosen;}
        "#;
        let gl = translate(both).unwrap().fragment;
        assert!(gl.contains("uniform float chosen;"));
        assert!(!gl.contains("other"));
        assert!(translate(&both.replace("return chosen", "return absent")).is_err());
        let code = fx("output=1;", "");
        assert!(translate(&code.replace("shade();", "missing();")).is_err());
        assert!(translate(&code.replace("passUV();", "absent();")).is_err());
        assert!(translate(&code.replace("u=p;", "u=q;")).is_err());
        assert!(translate(&code.replace("dst=src;", "dst=src; dst.x+=amount;")).is_err());
        assert!(translate(&code.replace("ps_3_0", "ps_4_0")).is_err());
        let replace = code.replace("AlphaBlendEnable=true", "AlphaBlendEnable=false");
        assert_eq!(translate(&replace).unwrap().composite, Composite::Replace);
        assert!(translate(&replace.replace("Enable=false", "Enable=0")).is_err());
        assert!(translate(&fx("output=1;", "AlphaBlendEnable=false;")).is_err());
    }
    #[test]
    fn reject_ambiguous_and_unrepresentable_sampling_states() {
        for states in [
            "Texture[32]=(textureFore);",
            "Texture[0]=(unknown);",
            "Texture[1]=(textureFore);Texture[3]=(textureFore);",
            "Texture[0]=(textureFore);MinFilter[0]=POINT;",
            "Texture[0]=(textureFore);MinFilter[0]=POINT;MagFilter[0]=LINEAR;",
            "Texture[0]=(textureFore);AddressU[0]=Wrap;",
            "MagFilter[1]=POINT;MinFilter[1]=POINT;",
            "BlendEnable=false;",
        ] {
            assert!(
                translate(&fx("output=tex2D(ink,uv);", states)).is_err(),
                "{states}"
            );
        }
    }
    #[test]
    fn lane_initialization_and_control_flow() {
        let good = fx(
            "if(alpha>0){output.rgb=1;}else{output.rgb=0;} output.a=alpha;",
            "",
        );
        assert!(translate(&good).is_ok());
        for body in [
            "output.rgb=1;",
            "output.a*=alpha;output.rgb=1;",
            "if(alpha>0){output=1;}",
            "float4 tmp;tmp.a=1;output=tmp;",
            "output.rr=1;output=1;",
            "uv.x=amount; output=tex2D(ink,float3(uv,1));",
            "output=kernel[4];",
            "output=kernel[alpha];",
            "output=unknown(uv);",
            "while(true){output=1;}",
        ] {
            assert!(translate(&fx(body, "")).is_err(), "{body}");
        }
    }
    #[test]
    fn registers_are_class_local_and_gles_uses_logical_names() {
        let src = r#"
            cbuffer F : register(b0) { float alpha; };
            Texture2D<float4> textureFore : register(t7);
            Texture2D tintMap : register(t0);
            SamplerState sharedFilter : register ( s0 );
            float4 main(float2 uv:TEXCOORD1):SV_Target {
                return textureFore.Sample(sharedFilter, uv) * tintMap.Sample(sharedFilter, uv) * alpha;
            }
        "#;
        let normal = src
            .replace(" : register(t7)", "")
            .replace(" : register(t0)", "")
            .replace(" : register(b0)", "")
            .replace(" : register ( s0 )", "");
        let pass = translate(src).unwrap();
        assert_eq!(pass.fragment, translate(&normal).unwrap().fragment);
        assert_eq!(pass.composite, Composite::Layer);
        for name in ["textureFore", "tintMap"] {
            assert!(!pass.point_filter(name).unwrap());
            assert!(pass.fragment.contains(&format!("texture2D({name},")));
        }
        assert!(pass.point_filter("sharedFilter").is_err());
        for uv in ["TEXCOORD0", "TEXCOORD1"] {
            let input = format!(
                "sampler2D textureFore : register(s0); float4 main(float2 t:{uv}):COLOR0 {{ return tex2D(textureFore,t); }}"
            );
            let bound = translate(&input).unwrap();
            assert_eq!(
                bound.fragment,
                translate(&input.replace(" : register(s0)", ""))
                    .unwrap()
                    .fragment
            );
            assert!(!bound.point_filter("textureFore").unwrap());
        }
    }

    #[test]
    fn bad_registers_fail_before_linking() {
        let decl = "Texture2D f:register(t0); SamplerState s:register(s0); cbuffer C:register(b0){float a;};";
        for extra in [
            "Texture2D g:register(t0);",
            "SamplerState h:register(s00);",
            "sampler2D h:register(s0);",
            "cbuffer D:register(b0){float b;};",
            "Texture2D g:register(s1);",
            "SamplerState h:register(t1);",
            "sampler2D h:register(t1);",
            "cbuffer D:register(c0){float b;};",
            "Texture2D g:register(t1, space0);",
            "Texture2D g:register(t1.x);",
            "Texture2D g:register(t);",
            "Texture2D g:register(t32);",
            "Texture2D g:register(t4294967296);",
            "Texture2D g:register(t-1);",
            "SamplerState h:register(s1):register(s2);",
            "Texture2D g:packoffset(t3);",
        ] {
            let code = format!("{decl} {extra} float4 main():COLOR0 {{return 1;}}");
            assert!(translate(&code).is_err(), "{extra}");
        }
    }

    #[test]
    fn packed_vector_indices_are_folded_and_bounded() {
        let src = r#"
            cbuffer A { float4 weights[2]; };
            float4 main():SV_Target0 {
                const int last = 3;
                float value = weights[0][0];
                for (int k=1; k<7; ++k) { value += weights[k/4][k%4]; }
                return value + weights[1][last];
            }
        "#;
        let out = translate(src).unwrap().fragment;
        for row in 0..2 {
            for lane in ["x", "y", "z", "w"] {
                assert!(out.contains(&format!("(weights[{row}]).{lane}")));
            }
        }
        for bad in [
            "weights[2][0]",
            "weights[0][4]",
            "weights[-1][0]",
            "weights[1][-1]",
            "weights[1][0.0]",
            "weights[1][index]",
            "weights[1][0][0]",
            "weights[0].xy[2]",
            "weights[0][1/0]",
            "index[0]",
        ] {
            let code =
                format!("float index; float4 weights[2]; float4 ps():COLOR{{return {bad};}}");
            assert!(translate(&code).is_err(), "{bad}");
        }
    }

    #[test]
    fn only_active_pass_state_controls_overwrite() {
        let code = fx("output=tex2D(ink,uv);", "");
        let layer = translate(&code).unwrap();
        let overwrite =
            translate(&code.replace("AlphaBlendEnable=true", "ALPHABLENDENABLE=FALSE")).unwrap();
        assert_eq!(layer.fragment, overwrite.fragment);
        assert_eq!(layer.composite, Composite::Layer);
        assert_eq!(overwrite.composite, Composite::Replace);
        let no_state = code.replace("AlphaBlendEnable=true;", "/* AlphaBlendEnable=false; */");
        assert_eq!(translate(&no_state).unwrap().composite, Composite::Layer);
        assert!(translate(&no_state.replace("CullMode=None;", "AlphaBlendEnable=maybe;")).is_err());
    }

    #[test]
    fn invalid_resources_semantics_and_limits_fail_closed() {
        for src in [
            "",
            "/*",
            "// empty\n",
            "float4 ps():COLOR0{return 1;}\0",
            "#include \"missing.h\"\nfloat4 ps():COLOR0{return 1;}",
            "#define ARG(x) x\nfloat4 ps():COLOR0{return ARG(1);}",
            "float3 gain;float4 ps():COLOR{return float4(gain,1);}",
            "float alpha[2];float4 main():SV_Target{return alpha[0];}",
            "float4 ps(float4 data:SV_Position):COLOR0{return data;}",
            "float4 main(float2 t:TEXCOORD2):SV_Target{return float4(t,0,1);}",
            "float4 main():COLOR1{return 1;}",
            "float2 main():COLOR0{return float2(1,2);}",
            "float4 ps():COLOR0{return 1e100;}",
            "float4 ps():COLOR0{return 1/0;}",
            "float4 big[1025];float4 ps():COLOR0{return big[0];}",
            "float f(float x){return f(x);} float4 ps():COLOR0{return f(1);}",
            "float4 ps():COLOR0{float4 v=0;for(int i=0;i<65;++i){v+=1;}return v;}",
        ] {
            assert!(translate(src).is_err(), "{src}");
        }
        let nested = format!(
            "float4 ps():COLOR0{{return {}0{};}}",
            "(".repeat(65),
            ")".repeat(65)
        );
        assert!(translate(&nested).is_err());
        assert!(translate(&" ".repeat(super::INPUT + 1)).is_err());
    }
}
