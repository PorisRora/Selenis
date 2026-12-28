// SPDX-License-Identifier: GPL-3.0-or-later
//! Session-local cache. The budget covers retained values, not references
//! still borrowed by a frame. A cache miss must never invalidate a live frame.
use std::{borrow::Borrow, collections::HashMap, hash::Hash};

struct Entry<V> {
    value: V,
    bytes: usize,
    stamp: u64,
}
pub(crate) struct Cache<K, V> {
    entries: HashMap<K, Entry<V>>,
    budget: usize,
    limit: usize,
    used: usize,
    stamp: u64,
}
impl<K: Hash + Eq + Clone, V> Cache<K, V> {
    pub fn new(budget: usize, limit: usize) -> Self {
        Self {
            entries: HashMap::new(),
            budget,
            limit,
            used: 0,
            stamp: 0,
        }
    }
    pub fn contains<Q: ?Sized + Hash + Eq>(&self, k: &Q) -> bool
    where
        K: Borrow<Q>,
    {
        self.entries.contains_key(k)
    }
    pub fn get<Q: ?Sized + Hash + Eq>(&mut self, k: &Q) -> Option<&V>
    where
        K: Borrow<Q>,
    {
        self.get_mut(k).map(|v| &*v)
    }
    pub fn get_mut<Q: ?Sized + Hash + Eq>(&mut self, k: &Q) -> Option<&mut V>
    where
        K: Borrow<Q>,
    {
        let item = self.entries.get_mut(k)?;
        self.stamp = self.stamp.wrapping_add(1);
        item.stamp = self.stamp;
        Some(&mut item.value)
    }
    pub fn insert(&mut self, key: K, value: V, bytes: usize) {
        self.insert_by(key, value, bytes, |_, _| 0);
    }
    /// A rank is only a tie-breaker before LRU. Even the highest rank may
    /// be evicted and never expands the byte or entry-count limit.
    pub fn insert_by(&mut self, key: K, value: V, bytes: usize, rank: impl Fn(&V, usize) -> u8) {
        if let Some(entry) = self.entries.remove(&key) {
            self.used -= entry.bytes;
        }
        if bytes > self.budget || self.limit == 0 {
            return;
        }
        if self.used > self.budget - bytes || self.entries.len() >= self.limit {
            let score = |e: &Entry<V>| (rank(&e.value, e.bytes), e.stamp);
            // One victim is by far the most common case. For a large tile,
            // sort ranks once instead of rescanning every surviving item.
            if let Some((k, old)) = self.entries.iter().min_by_key(|(_, e)| score(e)) {
                let ceiling = self.budget - bytes;
                if self.used - old.bytes <= ceiling {
                    let k = k.clone();
                    self.used -= old.bytes;
                    self.entries.remove(&k);
                } else {
                    let mut order: Vec<_> = self
                        .entries
                        .iter()
                        .map(|(k, e)| (score(e), k, e.bytes))
                        .collect();
                    order.sort_unstable_by_key(|(score, _, _)| *score);
                    let mut sum = self.used;
                    let mut victims = Vec::new();
                    for (_, k, size) in order {
                        victims.push(k.clone());
                        sum -= size;
                        if sum <= ceiling {
                            break;
                        }
                    }
                    for k in victims {
                        self.entries.remove(&k);
                    }
                    self.used = sum;
                }
            }
        }
        self.stamp = self.stamp.wrapping_add(1);
        self.entries.insert(
            key,
            Entry {
                value,
                bytes,
                stamp: self.stamp,
            },
        );
        self.used += bytes;
    }
    /// Visit each entry once. Only clone the keys that may actually leave.
    pub fn trim_to(
        &mut self,
        target: usize,
        quota: usize,
        mut rank: impl FnMut(&K, &mut V, usize) -> Option<u8>,
    ) -> usize {
        if self.used <= target || quota == 0 {
            return 0;
        }
        let before = self.used;
        if quota == 1 {
            let selected = self
                .entries
                .iter_mut()
                .filter_map(|(key, e)| rank(key, &mut e.value, e.bytes).map(|p| (p, e.stamp, key)))
                .min_by_key(|(priority, stamp, _)| (*priority, *stamp))
                .map(|(_, _, key)| key.clone());
            if let Some(k) = selected {
                if let Some(entry) = self.entries.remove(&k) {
                    self.used -= entry.bytes;
                }
            }
            return before - self.used;
        }
        let mut victims: Vec<_> = self
            .entries
            .iter_mut()
            .filter_map(|(key, entry)| {
                rank(key, &mut entry.value, entry.bytes)
                    .map(|priority| (priority, entry.stamp, key))
            })
            .collect();
        victims.sort_unstable_by_key(|(priority, stamp, _)| (*priority, *stamp));
        let keys: Vec<K> = victims
            .into_iter()
            .take(quota)
            .map(|(_, _, key)| key.clone())
            .collect();
        for key in keys {
            if self.used <= target {
                break;
            }
            if let Some(entry) = self.entries.remove(&key) {
                self.used -= entry.bytes;
            }
        }
        before - self.used
    }
    pub fn headroom(&self) -> usize {
        self.budget.saturating_sub(self.used)
    }
    pub fn used(&self) -> usize {
        self.used
    }
    pub fn clear(&mut self) {
        self.entries.clear();
        self.used = 0;
    }
}
#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn recency_size_and_replacement() {
        let mut c = Cache::new(30, 4);
        c.insert(1, 2, 12);
        c.insert(2, 3, 15);
        assert_eq!(c.get(&1), Some(&2));
        c.insert(3, 4, 17);
        assert_eq!(c.used(), 29);
        assert_eq!(c.get(&2), None);
        c.insert(1, 9, 40);
        assert_eq!(c.get(&1), None);
        assert_eq!(c.used(), 17);
    }
}

#[test]
fn ranked_multi_eviction_obeys_both_limits_and_same_key_replacement() {
    let mut c = Cache::new(12, 4);
    for (k, rank) in [(1, 2u8), (2, 0), (3, 1), (4, 0)] {
        c.insert_by(k, rank, 3, |&v, _| v);
    }
    c.insert_by(5, 0, 6, |&v, _| v);
    assert_eq!(c.used(), 12);
    assert!(c.contains(&1) && c.contains(&3) && !c.contains(&2) && !c.contains(&4));
    c.insert_by(5, 1, 10, |&v, _| v);
    assert_eq!(c.used(), 10);
    assert!(c.contains(&5) && !c.contains(&1));
    let mut c = Cache::new(40, 2);
    c.insert_by(1, 1, 1, |&v, _| v);
    c.insert_by(2, 0, 1, |&v, _| v);
    c.insert_by(3, 0, 1, |&v, _| v);
    assert!(c.contains(&1) && c.contains(&3) && !c.contains(&2));
}
