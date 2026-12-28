// SPDX-License-Identifier: GPL-3.0-or-later
//! Explicit integration fixtures. The generator writes only to a pipe, is
//! never linked into the player, and is never invoked by the default tests.
use selenis_content::Resources;
use selenis_media::MediaHost;
use selenis_runtime::{Media, MediaKind};
use std::{process::Command, sync::Arc};
fn sample(args: &[&str]) -> Vec<u8> {
    let tool = std::env::var_os("SELENIS_FIXTURE_FFMPEG").unwrap_or_else(|| "ffmpeg".into());
    let output = Command::new(tool)
        .args([
            "-nostdin",
            "-loglevel",
            "error",
            "-threads",
            "1",
            "-f",
            "lavfi",
        ])
        .args(args)
        .arg("pipe:1")
        .output()
        .unwrap();
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    assert!(!output.stdout.is_empty());
    output.stdout
}
fn request(id: &str, file: &str, kind: MediaKind) -> Media {
    Media::Play {
        id: id.into(),
        file: file.into(),
        kind,
        looping: false,
        volume: 1.,
        pan: 0.,
        fade_ms: 0,
        crossfade: false,
        start_ms: 0,
    }
}
#[test]
#[ignore = "requires an explicit FFmpeg CLI with libvorbis for test data"]
fn real_vorbis_intro_body() {
    let a = sample(&[
        "-i",
        "sine=frequency=440:duration=0.20:sample_rate=44100",
        "-c:a",
        "libvorbis",
        "-f",
        "ogg",
    ]);
    let b = sample(&[
        "-i",
        "sine=frequency=880:duration=0.30:sample_rate=48000",
        "-c:a",
        "libvorbis",
        "-f",
        "ogg",
    ]);
    let host = MediaHost::new(Arc::new(
        Resources::from_memory([("a_a.ogg", a), ("a_b.ogg", b)]).unwrap(),
    ));
    host.set_output_active(true);
    host.media(&request("voice", "a_a", MediaKind::Voice))
        .unwrap();
    assert_eq!(host.playback("voice").duration_ms, 500);
    for _ in 0..49 {
        let mut pcm = [0; 960];
        host.mix(&mut pcm);
        assert!(pcm.iter().any(|s| s.unsigned_abs() > 500));
        host.tick(10).unwrap();
    }
    assert_eq!(host.playback("voice").position_ms, 490);
    host.mix(&mut [0; 960]);
    assert!(!host.playback("voice").playing);
}
#[test]
#[cfg(selenis_ffmpeg)]
#[ignore = "requires FFmpeg decoder and CLI with libtheora and libvorbis for test data"]
fn real_theora_and_alpha() {
    let body = sample(&[
        "-i",
        "testsrc2=size=64x48:rate=10:duration=1",
        "-f",
        "lavfi",
        "-i",
        "sine=duration=1",
        "-pix_fmt",
        "yuv420p",
        "-c:v",
        "libtheora",
        "-c:a",
        "libvorbis",
        "-f",
        "ogg",
    ]);
    let mask = sample(&[
        "-i",
        "color=gray:size=64x48:rate=10:duration=1",
        "-pix_fmt",
        "yuv420p",
        "-c:v",
        "libtheora",
        "-an",
        "-f",
        "ogg",
    ]);
    let host = MediaHost::new(Arc::new(
        Resources::from_memory([("v.ogv", body), ("v_m.ogv", mask)]).unwrap(),
    ));
    host.set_output_active(true);
    host.media(&request("video:a", "v.ogv", MediaKind::Video))
        .unwrap();
    let id = "video:a";
    assert_eq!(host.playback(id).duration_ms, 1_000);
    let first = host.video(id).unwrap();
    let mut checkpoint = None;
    let mut tail = None;
    let mut reference_pcm = [0; 960];
    for step in 0..100 {
        let mut samples = [0; 960];
        host.mix(&mut samples);
        assert!(
            samples.iter().any(|n| n.unsigned_abs() > 100),
            "silent block {step}"
        );
        if step == 50 {
            reference_pcm = samples;
        }
        host.tick(10).unwrap();
        let status = host.playback(id);
        assert_eq!(status.position_ms, (step + 1) * 10);
        assert_eq!(status.playing, step < 99);
        let image = host.video(id).unwrap();
        if step == 49 {
            checkpoint = Some(image.clone());
        }
        if step == 99 {
            tail = Some(image.clone());
        }
        assert_eq!((image.width, image.height), (64, 48));
        assert!((100..=160).contains(&image.rgba[3]));
    }
    let middle = checkpoint.unwrap();
    assert!(first.rgba != middle.rgba);
    host.tick(100).unwrap();
    assert!(Arc::ptr_eq(&tail.unwrap(), &host.video(id).unwrap()));
    host.media(&Media::Seek {
        id: id.into(),
        ms: 500,
    })
    .unwrap();
    assert_eq!(host.playback(id).position_ms, 500);
    assert!(host.video(id).unwrap().rgba == middle.rgba);
    let mut seek_pcm = [0; 960];
    host.mix(&mut seek_pcm);
    assert!(seek_pcm == reference_pcm);
    assert_eq!(host.playback(id).position_ms, 510);
    host.media(&Media::Stop {
        id: id.into(),
        fade_ms: 0,
    })
    .unwrap();
    assert!(host.video(id).is_none());
}

#[test]
#[ignore = "requires an explicit FFmpeg CLI with libvorbis for test data"]
fn vorbis_restart_matches_linear_pcm_across_page_and_loop_edges() {
    let input = sample(&[
        "-i",
        "sine=frequency=397:duration=6.35:sample_rate=44100",
        "-ac",
        "2",
        "-c:a",
        "libvorbis",
        "-f",
        "ogg",
    ]);
    let host = MediaHost::new(Arc::new(
        Resources::from_memory([("song.ogg", input)]).unwrap(),
    ));
    host.set_output_active(true);
    let mut play = request("bgm", "song.ogg", MediaKind::Music);
    if let Media::Play { looping, .. } = &mut play {
        *looping = true
    }
    host.media(&play).unwrap();
    let capture = |ms: usize| {
        let mut samples = vec![0; ms * 96];
        for block in samples.chunks_mut(960) {
            host.mix(block);
            host.tick(10).unwrap();
        }
        samples
    };
    let linear = capture(6820);
    assert!(linear.iter().any(|v| v.unsigned_abs() > 500));
    for ms in [3333, 4021, 5100, 6001, 6346, 0, 19] {
        host.media(&Media::Seek {
            id: "bgm".into(),
            ms,
        })
        .unwrap();
        assert_eq!(host.playback("bgm").position_ms, ms);
        let index = ms as usize * 96;
        let fresh = capture(450);
        assert!(
            fresh == linear[index..index + fresh.len()],
            "changed samples at {ms} ms"
        );
    }
}

#[test]
#[ignore = "requires an explicit FFmpeg CLI with libtheora and libvorbis"]
fn interleaved_theora_long_video_tail_never_drops_a_picture_or_restarts_audio() {
    if !selenis_media::ffmpeg_available() {
        return;
    }
    // 360 video frames and a short tone force the demux reservoir limit.
    let body = sample(&[
        "-i",
        "testsrc2=size=48x32:rate=60:duration=6",
        "-f",
        "lavfi",
        "-i",
        "sine=duration=0.15:sample_rate=48000",
        "-pix_fmt",
        "yuv420p",
        "-c:v",
        "libtheora",
        "-c:a",
        "libvorbis",
        "-f",
        "ogg",
    ]);
    let host = MediaHost::new(Arc::new(
        Resources::from_memory([("tail.ogv", body)]).unwrap(),
    ));
    host.set_output_active(true);
    let id = "video:tail";
    host.media(&request(id, "tail.ogv", MediaKind::Video))
        .unwrap();
    let first = host.video(id).unwrap();
    let mut changed = false;
    for i in 0..600 {
        let mut block = [0; 960];
        assert_eq!(
            host.try_mix(&mut block),
            selenis_media::MixStatus::Ready,
            "PCM underrun at {i}"
        );
        if i < 8 {
            assert!(block.iter().any(|v| v.unsigned_abs() > 100), "lost tone");
        }
        if i >= 20 {
            assert!(block.iter().all(|v| *v == 0), "late duplicate audio");
        }
        host.tick(10).unwrap();
        if i < 590 {
            assert!(host.playback(id).playing);
        }
        let pic = host.video(id).unwrap();
        changed |= pic.rgba != first.rgba;
    }
    assert!(changed);
    assert!(!host.playback(id).playing);
}
