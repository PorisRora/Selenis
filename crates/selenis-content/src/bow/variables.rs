// SPDX-License-Identifier: GPL-3.0-or-later
use super::fields::{Input, Output};
use super::*;

pub fn decode_bow_variables_section(s: &BowSaveSection) -> Result<BowVariablesSnapshot> {
    let mut r = Input::new(s)?;
    let f = r.frame()?;
    let mut snapshot = BowVariablesSnapshot::default();
    if r.seek(f, 1) {
        snapshot.cset = r.string()?;
    }
    if r.seek(f, 2) {
        snapshot.variables = r.pairs()?;
    }
    if r.seek(f, 3) {
        let n = r.frame_count(12)?;
        for _ in 0..n {
            let f = r.frame()?;
            let mut scope = BowLocalScope::default();
            for (i, bank) in scope.iter_mut().enumerate() {
                if r.seek(f, i as u32 + 1) {
                    *bank = r.pairs()?;
                }
            }
            snapshot.local_scopes.push(scope);
        }
    }
    Ok(snapshot)
}
pub fn encode_bow_variables_section(
    tag: u32,
    snapshot: &BowVariablesSnapshot,
) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    let mut f = w.frame();
    w.tag(&mut f, 1);
    w.string(&snapshot.cset)?;
    w.tag(&mut f, 2);
    w.count(snapshot.variables.len())?;
    let mut vars = snapshot.variables.iter().collect::<Vec<_>>();
    vars.sort_by(|a, b| a.0.cmp(&b.0));
    for (k, v) in vars {
        w.string(k)?;
        w.string(v)?;
    }
    let n = if snapshot.local_scopes.is_empty() {
        2
    } else {
        snapshot.local_scopes.len()
    };
    w.tag(&mut f, 3);
    w.count(n)?;
    for i in 0..n {
        let mut local = w.frame();
        for j in 0..3 {
            w.tag(&mut local, j as u32 + 1);
            if let Some(scope) = snapshot.local_scopes.get(i) {
                w.count(scope[j].len())?;
                for (k, v) in &scope[j] {
                    w.string(k)?;
                    w.string(v)?;
                }
            } else {
                w.count(0)?;
            }
        }
        w.end(local)?;
    }
    w.end(f)?;
    w.finish()
}

fn read_bank(archive: &BowSaveArchive, tag: u32, prefix: &str) -> Result<BowVariables> {
    let mut bank = BowVariables::new();
    if let Some(s) = archive.find_section(tag) {
        let mut r = Input::new(s)?;
        for _ in 0..r.count(8)? {
            let key = r.string()?;
            let value = r.string()?;
            if key.starts_with(prefix) {
                bank.entry(key).or_insert(value);
            }
        }
    }
    Ok(bank)
}
fn write_bank(tag: u32, prefix: &str, values: &BowVariables) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    w.count(values.keys().filter(|k| k.starts_with(prefix)).count())?;
    for (k, v) in values.iter().filter(|(k, _)| k.starts_with(prefix)) {
        w.string(k)?;
        w.string(v)?;
    }
    w.finish()
}
pub fn decode_bowx_system_data(bytes: &[u8]) -> Result<BowVariables> {
    read_bank(&decode_bow_archive(bytes, "BOWX")?, 1, "s.")
}
pub fn encode_bowx_system_data(values: &BowVariables) -> Result<Vec<u8>> {
    let archive = BowSaveArchive {
        magic: "BOWX".into(),
        version: BOW_VERSION,
        sections: vec![write_bank(1, "s.", values)?],
    };
    encode_bow_archive(&archive)
}
pub fn decode_bowg_global_data(bytes: &[u8]) -> Result<(BowVariables, BowHistory)> {
    let archive = decode_bow_archive(bytes, "BOWG")?;
    let mut history = BowHistory::new();
    if let Some(s) = archive.find_section(1) {
        let mut r = Input::new(s)?;
        for _ in 0..r.count(8)? {
            let path = r.string()?;
            let mut marks = BTreeSet::new();
            for _ in 0..r.count(4)? {
                marks.insert(r.r.i32()?);
            }
            history.insert(path, marks);
        }
    }
    Ok((read_bank(&archive, 2, "g.")?, history))
}
/// Keep the full BOWG history for writing. Only bounded, representable script
/// identities become active scheduler read marks.
pub fn bounded_bow_history(history: &BowHistory) -> Result<BowHistory> {
    let mut result = BowHistory::new();
    let (mut entries, mut remaining) = (0usize, 3usize << 20);
    for (path, marks) in history {
        if path.is_empty() || path.len() > 256 || result.len() >= 1024 || path.len() > remaining {
            continue;
        }
        require(
            !path.bytes().any(|b| b.is_ascii_control()),
            "control character in read history path",
        )?;
        if lossless_bytes(path) != path.as_bytes() {
            continue;
        }
        let max = (524_288 - entries).min((remaining - path.len()) / 4);
        let selected = marks
            .range(0..crate::MAX_BLOCKS as i32)
            .copied()
            .take(max)
            .collect::<BTreeSet<_>>();
        if selected.is_empty() {
            continue;
        }
        entries += selected.len();
        remaining -= path.len() + 4 * selected.len();
        result.insert(path.clone(), selected);
    }
    Ok(result)
}
pub fn encode_bowg_global_data(values: &BowVariables, history: &BowHistory) -> Result<Vec<u8>> {
    let mut w = Output::new(1);
    w.count(history.len())?;
    for (path, marks) in history {
        w.string(path)?;
        w.count(marks.len())?;
        for &mark in marks {
            w.number(mark);
        }
    }
    let archive = BowSaveArchive {
        magic: "BOWG".into(),
        version: BOW_VERSION,
        sections: vec![w.finish()?, write_bank(2, "g.", values)?],
    };
    encode_bow_archive(&archive)
}
pub type BowKeyConfig = BTreeMap<i32, BTreeSet<i32>>;
pub fn decode_bow_key_config_section(s: &BowSaveSection) -> Result<BowKeyConfig> {
    let mut r = Input::new(s)?;
    let mut out = BTreeMap::new();
    let f = r.frame()?;
    if r.seek(f, 1) {
        for _ in 0..r.count(8)? {
            let key = r.r.i32()?;
            let mut values = BTreeSet::new();
            for _ in 0..r.count(4)? {
                values.insert(r.r.i32()?);
            }
            out.entry(key).or_insert(values);
        }
    }
    Ok(out)
}
pub fn encode_bow_key_config_section(tag: u32, values: &BowKeyConfig) -> Result<BowSaveSection> {
    let mut w = Output::new(tag);
    let mut f = w.frame();
    w.tag(&mut f, 1);
    w.count(values.len())?;
    for (key, bank) in values {
        w.number(*key);
        w.count(bank.len())?;
        for &value in bank {
            w.number(value);
        }
    }
    w.end(f)?;
    w.finish()
}
