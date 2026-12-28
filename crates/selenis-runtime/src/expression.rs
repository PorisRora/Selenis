// SPDX-License-Identifier: GPL-3.0-or-later
//! Expression values deliberately keep their type. "01" compares differently
//! from 1, even though both are numeric operands of +.
use crate::Result;
use serde::{Deserialize, Serialize};

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub(crate) enum Value {
    Int(i32),
    Text(String),
}
impl From<String> for Value {
    fn from(s: String) -> Self {
        Self::Text(s)
    }
}
impl From<i32> for Value {
    fn from(v: i32) -> Self {
        Self::Int(v)
    }
}
impl From<&str> for Value {
    fn from(s: &str) -> Self {
        Self::Text(s.into())
    }
}

fn cstr(s: &str) -> &str {
    s.split('\0').next().unwrap_or("")
}
fn is_hex(s: &str) -> bool {
    s.starts_with("0x") || s.starts_with("0X")
}

pub(crate) fn atoi(s: &str) -> i32 {
    let v = s.trim_start_matches(|c: char| c.is_ascii_whitespace());
    let signed = v.starts_with('-');
    let digits = v.strip_prefix(['+', '-']).unwrap_or(v);
    let n = digits
        .bytes()
        .take_while(u8::is_ascii_digit)
        .fold(0i64, |n, b| (n * 10 + i64::from(b - b'0')).min(1 << 31));
    (if signed { -n } else { n }).clamp(i32::MIN as i64, i32::MAX as i64) as i32
}

impl Value {
    pub fn text(&self) -> String {
        match self {
            Self::Int(n) => n.to_string(),
            Self::Text(s) => s.clone(),
        }
    }
    pub(crate) fn numeric(&self) -> bool {
        let Self::Text(raw) = self else { return true };
        if raw.is_empty() {
            return false;
        }
        let s = cstr(raw);
        if is_hex(s) {
            s[2..].bytes().all(|b| b.is_ascii_hexdigit())
        } else {
            s.strip_prefix('-')
                .unwrap_or(s)
                .bytes()
                .all(|b| b.is_ascii_digit())
        }
    }
    pub fn int(&self) -> Result<i32> {
        match self {
            Self::Int(v) => Ok(*v),
            Self::Text(raw) => {
                let s = cstr(raw);
                let radix = if is_hex(s) { 16 } else { 10 };
                let s = s.trim_start_matches(|c: char| c.is_ascii_whitespace());
                let negative = s.starts_with('-');
                let s = if radix == 16 {
                    &s[2..]
                } else {
                    s.strip_prefix(['+', '-']).unwrap_or(s)
                };
                let mut n = 0u64;
                for c in s.chars() {
                    let Some(d) = c.to_digit(radix) else {
                        if !c.is_ascii() {
                            return Err("invalid integer operand".into());
                        }
                        break;
                    };
                    n = n
                        .checked_mul(radix as u64)
                        .and_then(|n| n.checked_add(d as u64))
                        .ok_or("integer out of range")?;
                }
                Ok(if negative {
                    (n as i32).wrapping_neg()
                } else {
                    n as i32
                })
            }
        }
    }
    fn combine(self, op: &str, rhs: Self) -> Result<Self> {
        if matches!(op, "==" | "!=") {
            let same = match (&self, &rhs) {
                (Self::Int(a), Self::Int(b)) => a == b,
                _ => self.text() == rhs.text(),
            };
            return Ok(Self::Int(i32::from(same == (op == "=="))));
        }
        if op == "+" && (!self.numeric() || !rhs.numeric()) {
            let mut s = self.text();
            let t = rhs.text();
            if s.len() + t.len() > 16384 {
                return Err("expression concatenation exceeds 16 KiB".into());
            }
            s.push_str(&t);
            return Ok(Self::Text(s));
        }
        let a = self.int()?;
        if op == "&&" && a == 0 {
            return Ok(Self::Int(0));
        }
        if op == "||" && a != 0 {
            return Ok(Self::Int(1));
        }
        let b = rhs.int()?;
        let result = match op {
            "+" => a.checked_add(b),
            "-" => a.checked_sub(b),
            "*" => a.checked_mul(b),
            "/" => a.checked_div(b),
            "%" => a.checked_rem(b),
            ">=" => Some((a >= b) as i32),
            "<=" => Some((a <= b) as i32),
            ">" => Some((a > b) as i32),
            "<" => Some((a < b) as i32),
            "&&" | "||" => Some((b != 0) as i32),
            _ => return Err("invalid operator".into()),
        };
        result
            .map(Self::Int)
            .ok_or_else(|| format!("invalid integer arithmetic {a} {op} {b}"))
    }
}

pub(crate) fn name_ok(name: &str) -> bool {
    name.len() <= 128
        && name
            .as_bytes()
            .first()
            .is_some_and(|b| b.is_ascii_alphabetic() || *b == b'_')
        && name.bytes().all(name_char)
}
fn name_char(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_' || b == b'.'
}

struct Parser<'a, F> {
    tail: &'a str,
    resolve: F,
}
impl<'a, F: FnMut(&str) -> Result<Value>> Parser<'a, F> {
    fn skip(&mut self) {
        self.tail = self.tail.trim_start_matches([' ', '\n', '\r', '\t']);
    }
    fn take(&mut self, prefix: &str) -> bool {
        if let Some(rest) = self.tail.strip_prefix(prefix) {
            self.tail = rest;
            true
        } else {
            false
        }
    }
    fn span(&mut self, valid: impl Fn(u8) -> bool) -> &'a str {
        let n = self.tail.bytes().take_while(|b| valid(*b)).count();
        let (part, rest) = self.tail.split_at(n);
        self.tail = rest;
        part
    }
    fn group(&mut self, depth: u8) -> Result<Value> {
        if depth >= 32 {
            return Err("expression nesting exceeds 32".into());
        }
        let v = self.parse(0, depth + 1)?;
        if !self.take(")") {
            return Err("unclosed expression".into());
        }
        Ok(v)
    }
    fn atom(&mut self, depth: u8) -> Result<Value> {
        self.skip();
        if self.take("(") {
            return self.group(depth);
        }
        if self.take("'") {
            let Some((s, rest)) = self.tail.split_once('\'') else {
                return Err("unterminated string".into());
            };
            if s.contains('\\') || s.chars().any(char::is_control) {
                return Err("invalid expression literal".into());
            }
            self.tail = rest;
            return Ok(s.into());
        }
        if self
            .tail
            .as_bytes()
            .first()
            .is_some_and(|b| *b == b'_' || b.is_ascii_alphabetic())
        {
            let mut key = self.span(name_char).to_owned();
            while self.take("(") {
                key.push_str(&self.group(depth)?.text());
                key.push_str(self.span(name_char));
                if key.len() > 128 {
                    return Err("computed name exceeds 128 bytes".into());
                }
            }
            if !name_ok(&key) {
                return Err(format!("invalid variable name {key}"));
            }
            return (self.resolve)(&key);
        }
        let negative = self.take("-");
        if negative || self.take("+") {
            self.skip();
        }
        let (radix, s) = if self.take("0x") || self.take("0X") {
            (16, self.span(|b| b.is_ascii_hexdigit()))
        } else {
            (10, self.span(|b| b.is_ascii_digit()))
        };
        let n =
            i64::from_str_radix(s, radix).map_err(|_| "expected bounded integer literal")? as i32;
        Ok(Value::Int(if negative { n.wrapping_neg() } else { n }))
    }
    fn parse(&mut self, min: u8, depth: u8) -> Result<Value> {
        const OPS: [(&str, u8); 13] = [
            ("||", 1),
            ("&&", 2),
            ("==", 3),
            ("!=", 3),
            ("<=", 4),
            (">=", 4),
            ("<", 4),
            (">", 4),
            ("+", 5),
            ("-", 5),
            ("*", 6),
            ("/", 6),
            ("%", 6),
        ];
        let mut lhs = self.atom(depth)?;
        loop {
            self.skip();
            let Some((op, p)) = OPS
                .iter()
                .copied()
                .find(|(op, _)| self.tail.starts_with(*op))
            else {
                break;
            };
            if p < min {
                break;
            }
            self.tail = &self.tail[op.len()..];
            // Parsing the RHS is intentional even for logical operators.
            let rhs = self.parse(p + 1, depth)?;
            lhs = lhs.combine(op, rhs)?;
        }
        Ok(lhs)
    }
}

pub(crate) fn eval(s: &str, resolve: impl FnMut(&str) -> Result<Value>) -> Result<Value> {
    if s.len() > 16384 {
        return Err("expression exceeds 16 KiB".into());
    }
    let mut parser = Parser { tail: s, resolve };
    let result = parser.parse(0, 0)?;
    if !parser.tail.is_empty() {
        return Err(format!(
            "unexpected expression suffix at {}",
            s.len() - parser.tail.len()
        ));
    }
    Ok(result)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn variant_arithmetic() {
        let val = |s| eval(s, |k| Ok(if k == "a.2.f" { 7.into() } else { 0.into() }));
        assert_eq!(val("a.(1+1).f*2-3").unwrap(), 11.into());
        assert_eq!(val("'abc'+(3*4)").unwrap(), "abc12".into());
        assert_eq!(val("'01'==1").unwrap(), 0.into());
        assert_eq!(val("'01'+1").unwrap(), 2.into());
        assert_eq!(val("0xffffffff").unwrap(), (-1).into());
        assert!(val("0 && 1/0").is_err());
        assert!(val("2147483647+1").is_err());
        assert!(val(&"(".repeat(34)).is_err());
    }
}
