// SPDX-License-Identifier: GPL-3.0-or-later
//! Script supplied line-break classes and paired-indent state. Widths are
//! measured once for a print operation, before any cursor movement.
use super::{BTreeMap, BTreeSet, Deserialize, Font, Host, Page, Serialize, Tag};

#[derive(Clone, Default, Serialize, Deserialize)]
pub(super) struct Rules {
    head: BTreeSet<char>,
    foot: BTreeSet<char>,
    word: BTreeSet<char>,
    pairs: BTreeMap<char, char>,
    closers: Vec<char>,
    range: i32,
    nest: bool,
    logical: bool,
    explicit_start: usize,
}

#[derive(Clone, Copy)]
pub(super) struct Unit {
    pub ch: char,
    pub w: f32,
    pub h: f32,
    pub step: f32,
    pub protect: f32,
}

impl Rules {
    fn is_word(&self, c: char) -> bool {
        if self.word.is_empty() {
            c.is_ascii_alphabetic()
        } else {
            self.word.contains(&c)
        }
    }
    fn line_head(&self, c: char) -> bool {
        if self.head.is_empty() {
            "!?%)]},.:;、。，．・：；！？」』）｝〕］】".contains(c)
        } else {
            self.head.contains(&c)
        }
    }
    fn line_foot(&self, c: char) -> bool {
        if self.foot.is_empty() {
            "([{「『（｛〔［【".contains(c)
        } else {
            self.foot.contains(&c)
        }
    }
    pub fn units(&self, source: &str, host: &dyn Host, font: &Font) -> Vec<Unit> {
        let mut measured = BTreeMap::new();
        let mut request = font.run.clone();
        let mut units: Vec<_> = source
            .chars()
            .filter(|c| *c != '\r')
            .map(|ch| {
                if ch == '\n' {
                    return Unit {
                        ch,
                        w: 0.,
                        h: 0.,
                        step: 0.,
                        protect: 0.,
                    };
                }
                let (w, h) = *measured.entry(ch).or_insert_with(|| {
                    request.text.clear();
                    request.text.push(ch);
                    let approx = if ch.is_ascii() {
                        request.size * 0.5
                    } else {
                        request.size
                    };
                    host.measure(&request)
                        .filter(|(w, h)| w.is_finite() && h.is_finite() && *w > 0. && *h > 0.)
                        .unwrap_or((approx, request.size))
                });
                let step = ((if request.vertical { h } else { w }) + request.pitch).max(0.);
                Unit {
                    ch,
                    w,
                    h,
                    step,
                    protect: step,
                }
            })
            .collect();
        let mut start = 0;
        while start < units.len() {
            let ch = units[start].ch;
            let mut end = start + 1;
            if self.is_word(ch) {
                while end < units.len() && units[end].ch != '\n' && self.is_word(units[end].ch) {
                    end += 1;
                }
            }
            if end < units.len()
                && (self.line_foot(ch) || self.line_head(units[end].ch))
                && units[end].ch != '\n'
            {
                end += 1;
            }
            let width = units[start..end].iter().map(|u| u.step).sum();
            units[start].protect = width;
            for u in &mut units[start + 1..end] {
                u.protect = 0.;
            }
            start = end;
        }
        units
    }
}

impl Page {
    pub(super) fn options(&mut self, t: &Tag) {
        let rules = &mut self.rules;
        match t.name.as_str() {
            "wordparts" => rules.word = t.field("parts").chars().collect(),
            "prohibit" => {
                rules.head = t.field("head").chars().collect();
                rules.foot = t.field("foot").chars().collect();
            }
            "indent" => {
                let mut pairs = t.field("pair").chars();
                rules.pairs.clear();
                while let (Some(left), Some(right)) = (pairs.next(), pairs.next()) {
                    rules.pairs.insert(left, right);
                }
                rules.range = t.num("range", 0);
                rules.nest = t.flag("nest", false);
                rules.logical = t.flag("logicalrange", false);
            }
            "indentmodify" => {
                let n = t.num("unindent", 0);
                let keep = if n < 0 {
                    0
                } else {
                    self.indents.len().saturating_sub(n as usize)
                };
                self.indents.truncate(keep);
                rules.closers.truncate(keep);
            }
            _ => {}
        }
    }
    pub(super) fn break_line(&mut self, explicit: bool) {
        self.newline();
        if explicit {
            self.rules.explicit_start = self.runs.len();
        }
        if self.cursor > 0. {
            let f = self.font();
            let width = if f.run.vertical {
                f.region.height
            } else {
                f.region.width
            };
            if width > 0. && self.cursor >= width {
                self.cursor = 0.;
                self.indents.clear();
                self.rules.closers.clear();
            }
        }
    }
    pub(super) fn indent(&mut self, ch: char) {
        let rules = &mut self.rules;
        if let Some(&closer) = rules.pairs.get(&ch) {
            let begin = if rules.logical {
                rules.explicit_start
            } else {
                self.start_line
            };
            let characters = self.runs.len().saturating_sub(begin);
            if !rules.nest && !rules.closers.is_empty() {
                return;
            }
            if rules.range != 0 && characters as i64 > i64::from(rules.range) {
                return;
            }
            if rules.closers.len() < 256 {
                rules.closers.push(closer);
                self.indents.push(self.cursor);
            }
        } else if rules.closers.last() == Some(&ch) {
            rules.closers.pop();
            self.indents.pop();
        }
    }
    pub(super) fn reset_indent(&mut self) {
        self.indents.clear();
        self.rules.explicit_start = 0;
        self.rules.closers.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn punctuation_and_word_boundaries_are_measured_as_units() {
        let units = Rules::default().units("X abc。1", &(), &Font::default());
        assert_eq!(units[2].protect, 60.);
        assert_eq!(units[5].protect, 0.);
        assert_eq!(units[6].protect, 12.);
    }
}
