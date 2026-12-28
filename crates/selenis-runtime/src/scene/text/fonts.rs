// SPDX-License-Identifier: GPL-3.0-or-later
//! An identical consecutive style still consumes one logical push. Share its
//! payload, never its pop or replace semantics. Both save formats stay flat.
use super::Font;
use selenis_content::{MAX_MESSAGE_FONT_DEPTH, MAX_MESSAGE_FONT_RUNS};
use serde::{
    de::{Error as _, SeqAccess, Visitor},
    ser::SerializeSeq,
    Deserialize, Deserializer, Serialize, Serializer,
};
use std::fmt;

#[derive(Clone)]
struct Entry {
    style: Font,
    count: usize,
}

#[derive(Clone, Default)]
pub(super) struct Stack {
    entries: Vec<Entry>,
    depth: usize,
}

impl Stack {
    pub(super) fn new(style: Font) -> Self {
        Self {
            entries: vec![Entry { style, count: 1 }],
            depth: 1,
        }
    }

    pub(super) fn len(&self) -> usize {
        self.depth
    }

    pub(super) fn top(&self) -> &Font {
        &self.entries.last().expect("font stack floor").style
    }

    pub(super) fn iter(&self) -> impl Iterator<Item = &Font> {
        self.entries
            .iter()
            .flat_map(|entry| std::iter::repeat_n(&entry.style, entry.count))
    }

    // Check capacity before changing either the style or its multiplicity.
    pub(super) fn put(&mut self, style: Font, push: bool) -> crate::Result<()> {
        let replace = !push && self.depth != 0;
        let same = self.entries.last().is_some_and(|top| top.style == style);
        if replace && same {
            return Ok(());
        }
        let reuse = replace && self.entries.last().is_some_and(|top| top.count == 1);
        if (!replace && self.depth >= MAX_MESSAGE_FONT_DEPTH)
            || (!same && !reuse && self.entries.len() >= MAX_MESSAGE_FONT_RUNS)
        {
            return Err("font stack full".into());
        }
        if replace {
            self.remove_top();
        }
        if let Some(top) = self.entries.last_mut().filter(|x| x.style == style) {
            top.count += 1;
        } else {
            self.entries.push(Entry { style, count: 1 });
        }
        self.depth += 1;
        Ok(())
    }

    fn remove_top(&mut self) {
        let top = self.entries.last_mut().expect("nonempty font stack");
        top.count -= 1;
        self.depth -= 1;
        if top.count == 0 {
            self.entries.pop();
        }
    }
    pub(super) fn pop(&mut self) -> crate::Result<()> {
        if self.depth <= 1 {
            return Err("font stack underflow".into());
        }
        self.remove_top();
        Ok(())
    }
}

impl Serialize for Stack {
    fn serialize<S: Serializer>(&self, out: S) -> Result<S::Ok, S::Error> {
        let mut seq = out.serialize_seq(Some(self.depth))?;
        for style in self.iter() {
            seq.serialize_element(style)?;
        }
        seq.end()
    }
}
struct ReadStack;
impl<'de> Visitor<'de> for ReadStack {
    type Value = Stack;
    fn expecting(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("a bounded list of message font styles")
    }
    fn visit_seq<A: SeqAccess<'de>>(self, mut seq: A) -> Result<Stack, A::Error> {
        // Stream into runs. Do not reserve from a serialized length.
        let mut stack = Stack::default();
        while let Some(style) = seq.next_element::<Font>()? {
            stack.put(style, true).map_err(A::Error::custom)?;
        }
        if stack.len() == 0 {
            return Err(A::Error::custom("empty font stack"));
        }
        Ok(stack)
    }
}
impl<'de> Deserialize<'de> for Stack {
    fn deserialize<D: Deserializer<'de>>(d: D) -> Result<Self, D::Error> {
        d.deserialize_seq(ReadStack)
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    fn style(n: u32) -> Font {
        let mut f = Font::default();
        f.run.color = n;
        f
    }
    #[test]
    fn repeated_frames_remain_individually_poppable_and_replaceable() {
        let mut stack = Stack::new(style(0));
        for _ in 0..701 {
            stack.put(style(1), true).unwrap();
        }
        assert_eq!((stack.len(), stack.entries.len()), (702, 2));
        let prior = stack.clone();
        stack.put(style(2), false).unwrap();
        assert_eq!(stack.len(), 702);
        assert_eq!(stack.top().run.color, 2);
        assert_eq!(prior.top().run.color, 1);
        stack.pop().unwrap();
        assert_eq!(stack.top().run.color, 1);
        for _ in 0..700 {
            stack.pop().unwrap();
        }
        assert_eq!(stack.top().run.color, 0);
        assert!(stack.pop().is_err());
        assert_eq!(stack.len(), 1);
    }
    #[test]
    fn wire_snapshot_is_the_original_sequence() {
        let original = vec![style(5); 371];
        let bytes = serde_json::to_vec(&original).unwrap();
        let mut stack = serde_json::from_slice::<Stack>(&bytes).unwrap();
        assert_eq!(stack.entries.len(), 1);
        assert_eq!(serde_json::to_vec(&stack).unwrap(), bytes);
        stack.put(style(8), false).unwrap();
        stack.put(style(5), false).unwrap();
        assert_eq!(stack.entries.len(), 1);
        assert_eq!(serde_json::to_vec(&stack).unwrap(), bytes);
        assert!(serde_json::from_slice::<Stack>(b"[]").is_err());
        let many: Vec<Font> = (0..257).map(style).collect();
        assert!(serde_json::from_slice::<Stack>(&serde_json::to_vec(&many).unwrap()).is_err());
    }
    #[test]
    fn full_stacks_reject_without_a_partial_pop() {
        let mut stack = Stack::default();
        for i in 0..MAX_MESSAGE_FONT_RUNS {
            stack.put(style(i as u32), true).unwrap();
        }
        assert!(stack.put(style(257), true).is_err());
        stack.put(style(256), false).unwrap();
        for _ in stack.len()..MAX_MESSAGE_FONT_DEPTH {
            stack.put(style(256), true).unwrap();
        }
        let undo = serde_json::to_vec(&stack).unwrap();
        assert!(stack.put(style(257), false).is_err());
        assert!(stack.put(style(256), true).is_err());
        assert_eq!(serde_json::to_vec(&stack).unwrap(), undo);
    }
}
