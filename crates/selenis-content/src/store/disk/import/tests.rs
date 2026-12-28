// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;
use crate::{
    encode_bow_archive, encode_bow_caret_section, encode_bowx_system_data, encode_pluto,
    BowCaretSnapshot, BowSaveArchive, PlutoGraph, PlutoValue,
};

struct Case {
    root: PathBuf,
    store: PathBuf,
    stage: PathBuf,
}
impl Case {
    fn new() -> Self {
        let base = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .unwrap()
            .parent()
            .unwrap()
            .join("build/tmp");
        fs::create_dir_all(&base).unwrap();
        let root = base.canonicalize().unwrap().join(format!(
            "import-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        fs::create_dir(&root).unwrap();
        let store = root.join("game");
        let stage = root.join("staged");
        fs::create_dir(&stage).unwrap();
        Self { root, store, stage }
    }
    fn put(&self, items: &[(u8, &str, &[u8])]) -> Vec<u8> {
        let mut plan = (items.len() as u32).to_le_bytes().to_vec();
        for (i, (flags, name, bytes)) in items.iter().enumerate() {
            plan.push(*flags);
            append(&mut plan, name.as_bytes());
            if flags & !REPLACE != DROP_PICTURE {
                fs::write(self.stage.join(format!("f-{i}.part")), bytes).unwrap();
            }
        }
        plan
    }
    fn import(&self, items: &[(u8, &str, &[u8])]) -> Result<()> {
        import_isolated_saves(&self.store, &self.stage, &self.put(items))
    }
    fn open(&self) -> SaveStore {
        SaveStore::open_native_saves(&self.store, "save").unwrap()
    }
}
impl Drop for Case {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.root);
    }
}
fn story() -> Vec<u8> {
    let cursor = BowCaretSnapshot {
        path: "script.iet".into(),
        ..Default::default()
    };
    encode_bow_archive(&BowSaveArchive {
        magic: "BOWS".into(),
        version: 1003,
        sections: vec![encode_bow_caret_section(3, &cursor).unwrap()],
    })
    .unwrap()
}

#[test]
fn corrupt_bank_colliding_names_and_unapproved_writes_never_replace_old_data() {
    let c = Case::new();
    let good = encode_bowx_system_data(&BTreeMap::from([("s.x".into(), "1".into())])).unwrap();
    c.import(&[(3, "system.dat", &good)]).unwrap();
    let old = fs::read(c.store.join(MARKER)).unwrap();
    let mut invalid = good.clone();
    invalid.truncate(invalid.len() - 1);
    for result in [
        c.import(&[(3 | REPLACE, "system.dat", &invalid)]),
        c.import(&[(REPLACE, "system.dat", b"fake")]),
        c.import(&[(3, "system.dat", &good)]),
        c.import(&[(0, "a", b"a"), (0, "A", b"B")]),
        c.import(&[(0, "Switch/a", b"a"), (0, "switch/b", b"b")]),
        c.import(&[(0, "SYSTEM.DAT", b"alias")]),
        c.import(&[(0, "a/b", b"a"), (0, "a", b"b")]),
        c.import(&[(0, "nested/../file", b"x")]),
        c.import(&[(4, "state.dat", b"not a table")]),
    ] {
        assert!(result.is_err());
        assert_eq!(fs::read(c.store.join(MARKER)).unwrap(), old);
    }
    assert_eq!(c.open().read("system.dat").unwrap(), Some(good));
}

#[test]
fn explicit_backup_preserves_custom_files_and_permanent_objects() {
    let c = Case::new();
    let key = PlutoValue::String(b"fn".to_vec());
    let graph = PlutoGraph {
        root: PlutoValue::Table(0),
        tables: vec![vec![(key.clone(), PlutoValue::Permanent(Box::new(key)))]],
    };
    let table = encode_pluto(&graph, 8).unwrap();
    assert!(c.import(&[(4, "vars.dat", &table)]).is_err());
    c.import(&[
        (7, "vars.dat", &table),
        (0, "routes/flags.dat", b"flag"),
        (0, "extra.bin", b""),
    ])
    .unwrap();
    let opened = c.open();
    assert_eq!(opened.read("vars.dat").unwrap(), Some(table));
    assert_eq!(opened.read("routes/flags.dat").unwrap().unwrap(), b"flag");
    assert_eq!(opened.read("extra.bin").unwrap(), Some(vec![]));
    assert!(
        c.import(&[(0, "another", b"x")]).is_err(),
        "cannot import during a live session"
    );
}

#[test]
fn interrupted_and_failed_imports_restore_one_generation_and_only_their_own_directories() {
    for stage_at in 0..6 {
        let c = Case::new();
        c.import(&[(0, "old", b"before"), (0, "zero", b"")])
            .unwrap();
        let before = fs::read(c.store.join(MARKER)).unwrap();
        fs::create_dir(c.store.join("save/existing")).unwrap();
        let list = c.put(&[
            (REPLACE, "old", b"after"),
            (REPLACE, "zero", b"B"),
            (0, "new/deep/file", b"C"),
            (0, "existing/file", b"D"),
        ]);
        let mut disk = Disk::open(&c.store, "save").unwrap();
        let members = staged_members(&c.stage, &list).unwrap();
        let prepared = disk.prepare_import(&members).unwrap();
        assert!(!c.store.join("save/new").exists());
        if stage_at == 5 {
            fs::remove_file(c.stage.join("f-1.part")).unwrap();
            assert!(disk.apply_import(&members, &prepared).is_err());
        } else {
            stage(&c.store.join(JOURNAL), &prepared.undo).unwrap();
            if stage_at > 0 {
                fs::create_dir(c.store.join("save/new")).unwrap();
            }
            if stage_at > 1 {
                fs::create_dir(c.store.join("save/new/deep")).unwrap();
                disk.replace_from_stage(DATA_STAGE, b"after", "save/old")
                    .unwrap();
            }
            if stage_at > 2 {
                disk.replace_from_stage(DATA_STAGE, b"B", "save/zero")
                    .unwrap();
                disk.replace_from_stage(DATA_STAGE, b"C", "save/new/deep/file")
                    .unwrap();
                disk.replace_from_stage(DATA_STAGE, b"D", "save/existing/file")
                    .unwrap();
            }
            if stage_at > 3 {
                disk.replace_from_stage(OWNER_STAGE, &prepared.next.encode().unwrap(), MARKER)
                    .unwrap();
            }
        }
        drop(disk);
        let store = c.open();
        assert_eq!(store.read("old").unwrap().unwrap(), b"before");
        assert_eq!(store.read("zero").unwrap(), Some(vec![]));
        assert!(!c.store.join("save/new").exists());
        assert!(!c.store.join("save/existing/file").exists());
        assert!(c.store.join("save/existing").is_dir());
        assert!(!c.store.join(JOURNAL).exists());
        assert_eq!(fs::read(c.store.join(MARKER)).unwrap(), before);
    }
}

#[test]
fn retirement_only_removes_confirmed_pictures_and_preserves_sibling_slot() {
    let c = Case::new();
    let dat = story();
    let png = b"\x89PNG\r\n\x1a\ntest";
    c.import(&[
        (1, "slot.dat", &dat),
        (5, "slot.png", png),
        (1, "slot_l.dat", &dat),
        (5, "slot_l.png", png),
    ])
    .unwrap();
    assert!(c
        .import(&[
            (1 | REPLACE, "slot.dat", &dat),
            (DROP_PICTURE | REPLACE, "slot_l.png", b"")
        ])
        .is_err());
    assert!(c
        .import(&[
            (1 | REPLACE, "slot.dat", &dat),
            (DROP_PICTURE, "slot.png", b"")
        ])
        .is_err());
    c.import(&[
        (1 | REPLACE, "slot.dat", &dat),
        (DROP_PICTURE | REPLACE, "slot.png", b""),
    ])
    .unwrap();
    let store = c.open();
    assert_eq!(store.read("slot.png").unwrap(), None);
    assert_eq!(store.read("slot_l.png").unwrap().unwrap(), png);
}
