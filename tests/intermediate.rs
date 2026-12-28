// SPDX-License-Identifier: GPL-3.0-or-later
#[test]
fn intermediate_group_opacity() {
    use selenis_android::{
        content::Resources,
        host::EngineHost,
        paint::Software,
        runtime::{Options, Runtime},
    };
    use std::sync::Arc;
    let a=Arc::new(Resources::from_memory([("main.iet",b"[lyc id=1.1 width=4 height=4 color=ff0000][lyc id=1.2 width=4 height=4 color=0000ff][lyprop id=1 intermediate_render=1 alpha=128][flip][stop]".to_vec())]).unwrap());
    let h = Arc::new(EngineHost::new(a.clone(), Default::default()));
    let mut r = Runtime::new(
        a,
        None,
        h.clone(),
        Options {
            width: 4,
            height: 4,
            ..Default::default()
        },
    )
    .unwrap();
    r.boot("main").unwrap();
    r.tick(16).unwrap();
    let b = Software::default().draw(&h, &r.frame()).unwrap();
    assert!(
        b.rgba[0] <= 1 && (126..=130).contains(&b.rgba[2]),
        "opaque blue must occlude red inside the group, got {:?}",
        &b.rgba[..4]
    );
}

#[test]
fn nested_group_composites_before_later_siblings_and_preserves_input_order() {
    use selenis_android::{
        content::Resources,
        host::EngineHost,
        paint::Software,
        runtime::{Options, Runtime, Source},
    };
    use std::sync::Arc;
    let src = concat!(
        "[lyc id=1.1.1 width=4 height=4 color=ff0000]",
        "[lyc id=1.1.2 width=4 height=4 color=0000ff]",
        "[lyprop id=1.1 intermediate_render=1 alpha=128]",
        "[lyprop id=1 intermediate_render=1 alpha=128]",
        "[lyc id=2 width=1 height=1 color=00ff00][flip][stop]"
    );
    let a = Arc::new(Resources::from_memory([("main.iet", src.as_bytes().to_vec())]).unwrap());
    let h = Arc::new(EngineHost::new(a.clone(), Default::default()));
    let mut r = Runtime::new(
        a,
        None,
        h.clone(),
        Options {
            width: 4,
            height: 4,
            ..Default::default()
        },
    )
    .unwrap();
    r.boot("main").unwrap();
    r.tick(16).unwrap();
    let f = r.frame();
    assert!(matches!(f.layers[0].source, Source::Group(3)));
    assert!(matches!(f.layers[1].source, Source::Group(2)));
    let b = Software::default().draw(&h, &f).unwrap();
    assert_eq!(&b.rgba[..4], &[0, 255, 0, 255]);
    assert_eq!(&b.rgba[4..8], &[0, 0, 64, 255]);
}
