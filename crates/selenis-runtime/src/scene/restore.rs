// SPDX-License-Identifier: GPL-3.0-or-later
//! The wire format contains two complete trees even when both refer to
//! exactly the same layers. Decode CURRENT in place, then only build a
//! separate NEXT if the encoded content or the ownership records differ.
use super::{Messages, Scene, Tag, TransitionState, Tree};
use crate::Result;
use serde::Deserialize;
use serde_json::value::RawValue;
use std::{collections::BTreeMap, sync::Arc};

#[derive(Deserialize)]
pub(crate) struct SavedScene<'a> {
    current: Arc<Tree>,
    #[serde(borrow)]
    next: &'a RawValue,
    transition: Option<TransitionState>,
    text: Messages,
    revision: u64,
    sequence: Option<(Tag, Vec<Tag>)>,
    #[serde(default)]
    shaders: BTreeMap<String, Arc<str>>,
}

impl SavedScene<'_> {
    fn repeated_current(&self, payload: &[u8]) -> bool {
        // Serde has already checked CURRENT and delimited NEXT. In our compact
        // wire layout they are adjacent. Compare the exact neighbouring bytes,
        // never a hash or a substring found by searching arbitrary JSON.
        let next = self.next.get().as_bytes();
        let Some(at) = next.as_ptr().addr().checked_sub(payload.as_ptr().addr()) else {
            return false;
        };
        payload
            .get(..at)
            .and_then(|p| p.strip_suffix(b",\"next\":"))
            .and_then(|p| p.strip_suffix(next))
            .is_some_and(|p| p.ends_with(b"{\"current\":"))
    }

    pub(crate) fn restore(
        self,
        input: &[u8],
        shared: &[String],
        listeners: &[String],
    ) -> Result<Scene> {
        let reuse = listeners.is_empty()
            && self.current.len() == shared.len()
            && self.current.keys().eq(shared)
            && self.repeated_current(input);
        let current = self.current;
        // Equal values alone do not imply shared listener or animation identity.
        let next = if reuse {
            current.clone()
        } else {
            serde_json::from_str::<Tree>(self.next.get())
                .map(Arc::new)
                .map_err(crate::error)?
        };
        Ok(Scene {
            current,
            next,
            transition: self.transition,
            text: self.text,
            revision: self.revision,
            sequence: self.sequence,
            shaders: self.shaders,
            ..Scene::default()
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::scene::Layer;
    fn input() -> String {
        let mut scene = Scene::default();
        scene.insert("1".into(), Layer::default()).unwrap();
        scene.insert("2".into(), Layer::default()).unwrap();
        scene.flip();
        serde_json::to_string(&scene).unwrap()
    }

    #[test]
    fn full_sharing_preserves_copy_on_write_and_listener_identity() {
        let raw = input();
        let ids = vec!["1".to_string(), "2".to_string()];
        let mut s = serde_json::from_str::<SavedScene>(&raw)
            .unwrap()
            .restore(raw.as_bytes(), &ids, &[])
            .unwrap();
        assert!(Arc::ptr_eq(&s.current, &s.next));
        assert_eq!(serde_json::to_string(&s).unwrap(), raw);
        s.reconnect(ids.clone(), 11, 42).unwrap();
        assert_eq!(s.shared_nodes(), ids);
        s.insert("1".into(), Layer::default()).unwrap();
        assert!(!Arc::ptr_eq(&s.current["1"], &s.next["1"]));
        assert!(!Arc::ptr_eq(&s.current["1"].events, &s.next["1"].events));
        assert!(Arc::ptr_eq(&s.current["2"], &s.next["2"]));
    }

    #[test]
    fn byte_equal_but_unshared_layers_stay_independent() {
        let raw = input();
        for ids in [
            vec![],
            vec!["1".to_string()],
            vec!["2".to_string(), "1".to_string()],
        ] {
            let mut s = serde_json::from_str::<SavedScene>(&raw)
                .unwrap()
                .restore(raw.as_bytes(), &ids, &[])
                .unwrap();
            assert!(!Arc::ptr_eq(&s.current, &s.next));
            s.reconnect(ids.clone(), 0, 9).unwrap();
            for id in ["1", "2"] {
                let same = ids.iter().any(|v| v == id);
                assert_eq!(Arc::ptr_eq(&s.current[id], &s.next[id]), same);
                assert_eq!(Arc::ptr_eq(&s.current[id].events, &s.next[id].events), same);
            }
        }
        let banks = vec!["1".to_string()];
        let mut s = serde_json::from_str::<SavedScene>(&raw)
            .unwrap()
            .restore(raw.as_bytes(), &[], &banks)
            .unwrap();
        s.reconnect_listeners(banks).unwrap();
        s.reconnect(vec![], 0, 0).unwrap();
        assert!(Arc::ptr_eq(&s.current["1"].events, &s.next["1"].events));
        assert!(!Arc::ptr_eq(&s.current["1"], &s.next["1"]));
    }

    #[test]
    fn only_adjacent_canonical_fields_can_use_the_byte_proof() {
        let raw = input();
        let ids = vec!["1".to_owned(), "2".to_owned()];
        let spaced = raw.replace(",\"next\":", ", \"next\": ");
        let data = serde_json::from_str::<SavedScene>(&spaced).unwrap();
        let mut s = data.restore(spaced.as_bytes(), &ids, &[]).unwrap();
        assert!(!Arc::ptr_eq(&s.current, &s.next));
        s.reconnect(ids, 0, 0).unwrap();
        assert!(Arc::ptr_eq(&s.current["1"], &s.next["1"]));
        let decoded = serde_json::from_str::<SavedScene>(&raw).unwrap();
        assert!(!decoded.repeated_current(b""));
        let mut value: serde_json::Value = serde_json::from_str(&raw).unwrap();
        value["next"]["2"]["left"] = serde_json::json!(71.);
        let altered = value.to_string();
        let data = serde_json::from_str::<SavedScene>(&altered).unwrap();
        assert!(!data.repeated_current(altered.as_bytes()));
    }

    #[test]
    fn changed_or_invalid_next_is_not_ignored_by_sharing_list() {
        let mut raw: serde_json::Value = serde_json::from_str(&input()).unwrap();
        let ids = vec!["1".to_string(), "2".to_string()];
        raw["next"]["2"]["top"] = serde_json::json!(11.0);
        let changed = raw.to_string();
        let s = serde_json::from_str::<SavedScene>(&changed)
            .unwrap()
            .restore(changed.as_bytes(), &ids, &[])
            .unwrap();
        assert_eq!(s.next["2"].top, 11.);
        assert!(!Arc::ptr_eq(&s.current, &s.next));
        raw["next"]["2"]["width"] = serde_json::json!(-1);
        let bad = raw.to_string();
        let mut s = serde_json::from_str::<SavedScene>(&bad)
            .unwrap()
            .restore(bad.as_bytes(), &ids, &[])
            .unwrap();
        assert!(s.reconnect(ids.clone(), 0, 0).is_err());
        raw["next"]["2"]["width"] = serde_json::json!("invalid");
        let bad = raw.to_string();
        assert!(serde_json::from_str::<SavedScene>(&bad)
            .unwrap()
            .restore(bad.as_bytes(), &ids, &[])
            .is_err());
    }
}
