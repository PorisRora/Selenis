// SPDX-License-Identifier: GPL-3.0-or-later
use selenis_content::{ResourceStream, Resources};
use selenis_media::{MediaHost, VideoDecoder, VideoMetadata, VideoRole, VideoSource, VideoUnit};
use selenis_runtime::{Media, MediaKind};
use std::{collections::VecDeque, sync::Arc};

fn pcm(rate: u32, channels: u16, samples: &[i16]) -> Vec<u8> {
    let mut bytes = b"RIFF".to_vec();
    bytes.extend_from_slice(&(36 + 2 * samples.len() as u32).to_le_bytes());
    bytes.extend_from_slice(b"WAVEfmt \x10\0\0\0\x01\0");
    bytes.extend_from_slice(&channels.to_le_bytes());
    bytes.extend_from_slice(&rate.to_le_bytes());
    bytes.extend_from_slice(&(rate * u32::from(channels) * 2).to_le_bytes());
    bytes.extend_from_slice(&(channels * 2).to_le_bytes());
    bytes.extend_from_slice(b"\x10\0data");
    bytes.extend_from_slice(&(samples.len() as u32 * 2).to_le_bytes());
    for s in samples {
        bytes.extend_from_slice(&s.to_le_bytes());
    }
    bytes
}
fn request(id: &str, file: &str, looping: bool) -> Media {
    Media::Play {
        id: id.into(),
        file: file.into(),
        kind: if id.starts_with("video") {
            MediaKind::Video
        } else {
            MediaKind::Sound
        },
        looping,
        volume: 1.,
        pan: 0.,
        fade_ms: 0,
        crossfade: false,
        start_ms: 0,
    }
}
fn sounds() -> MediaHost {
    let assets = Resources::from_memory([
        ("beat.WAV", pcm(24_000, 1, &[0, 10_000, 20_000])),
        ("voice.wav", pcm(48_000, 1, &[10_000; 480])),
        ("wrong.ogg", b"not ogg".to_vec()),
    ])
    .unwrap();
    MediaHost::new(Arc::new(assets))
}
#[test]
fn pcm_resampling_pan_and_end() {
    fn threads<T: Send + Sync>() {}
    threads::<MediaHost>();
    let host = sounds();
    host.media(&request("L", "beat", false)).unwrap();
    host.media(&Media::Pan {
        id: "L".into(),
        pan: -1.,
        fade_ms: 0,
    })
    .unwrap();
    let mut out = [9; 15];
    host.mix(&mut out);
    assert_eq!(
        out,
        [0, 0, 5000, 0, 10000, 0, 15000, 0, 20000, 0, 20000, 0, 0, 0, 0]
    );
    assert!(!host.playback("L").playing);
}
#[test]
fn pause_and_seek_restart_the_same_clock() {
    let host = sounds();
    host.media(&request("v", "voice", true)).unwrap();
    host.tick(15).unwrap();
    assert_eq!(host.playback("v").position_ms, 5);
    host.set_output_active(true);
    host.tick(50).unwrap();
    assert_eq!(host.playback("v").position_ms, 5);
    host.media(&Media::Pause {
        id: "v".into(),
        paused: true,
    })
    .unwrap();
    let mut out = [9; 96];
    host.mix(&mut out);
    assert_eq!(out, [0; 96]);
    assert!(host.playback("v").paused);
    host.media(&Media::Seek {
        id: "v".into(),
        ms: 2,
    })
    .unwrap();
    host.media(&Media::Pause {
        id: "v".into(),
        paused: false,
    })
    .unwrap();
    host.mix(&mut out);
    assert_eq!(host.playback("v").position_ms, 3);
    assert!(out.iter().all(|s| *s > 7000));
    host.pause_all(true);
    host.mix(&mut out);
    assert_eq!(out, [0; 96]);
    host.pause_all(false);
    host.media(&Media::Stop {
        id: "v".into(),
        fade_ms: 1,
    })
    .unwrap();
    host.mix(&mut out);
    assert!(out[0] > out[94] && out[94] > 0);
    assert!(!host.playback("v").playing);
}
#[test]
fn failed_replacement_keeps_prior_and_multiple_tracks_clip_once() {
    let host = sounds();
    host.media(&request("v", "voice", true)).unwrap();
    let old = host.playback("v");
    assert!(host.media(&request("v", "wrong.ogg", false)).is_err());
    assert_eq!(host.playback("v"), old);
    assert!(host
        .media(&Media::Seek {
            id: "v".into(),
            ms: 11
        })
        .is_err());
    assert_eq!(host.playback("v"), old);
    for i in 0..4 {
        host.media(&request(&format!("x{i}"), "voice", false))
            .unwrap();
    }
    let mut out = [0; 2];
    host.mix(&mut out);
    assert_eq!(out, [32767, 32767]);
    host.shutdown();
    host.mix(&mut out);
    assert_eq!(out, [0, 0]);
}
#[test]
fn stereo_streaming_window_handles_partial_final_packet() {
    let data = pcm(48_000, 2, &[4000, -2000].repeat(96_003));
    let r = Resources::from_memory([("stream.wav", data)]).unwrap();
    let host = MediaHost::new(Arc::new(r));
    host.media(&request("s", "stream.wav", false)).unwrap();
    host.media(&Media::Seek {
        id: "s".into(),
        ms: 2000,
    })
    .unwrap();
    let mut output = [0; 8];
    host.mix(&mut output);
    assert_eq!(output, [2828, -1414, 2828, -1414, 2828, -1414, 0, 0]);
}
struct Synthetic {
    short_alpha: bool,
    audio: bool,
}
struct Decoder {
    packets: VecDeque<VideoUnit>,
    audio: bool,
}
impl VideoDecoder for Decoder {
    fn metadata(&self) -> VideoMetadata {
        VideoMetadata {
            width: 1,
            height: 1,
            duration_us: Some(20_000),
            has_audio: self.audio,
        }
    }
    fn next(&mut self) -> Result<VideoUnit, String> {
        Ok(self.packets.pop_front().unwrap_or(VideoUnit::End))
    }
}
impl VideoSource for Synthetic {
    fn open(
        &self,
        _stream: ResourceStream,
        role: VideoRole,
    ) -> Result<Box<dyn VideoDecoder>, String> {
        let alpha = role == VideoRole::Alpha;
        let audio = self.audio && !alpha;
        let mut packets = VecDeque::new();
        if audio {
            packets.push_back(VideoUnit::Audio {
                pts_us: -1000,
                stereo: [vec![1i16; 96], vec![12_000; 96]].concat(),
            });
        }
        for i in 0..2 {
            if alpha && self.short_alpha && i == 1 {
                break;
            }
            let pts_us = i * 10_000;
            packets.push_back(if alpha {
                VideoUnit::Luma {
                    pts_us,
                    duration_us: 10_000,
                    coverage: vec![81 + i as u8],
                }
            } else {
                VideoUnit::Frame {
                    pts_us,
                    duration_us: 10_000,
                    rgba: vec![12 + i as u8, 2, 3, 255],
                }
            });
        }
        Ok(Box::new(Decoder { packets, audio }))
    }
}
fn video(source: Synthetic) -> MediaHost {
    let assets = Resources::from_memory([("a.ogv", vec![0]), ("a_m.ogv", vec![1])]).unwrap();
    MediaHost::with_video_source(Arc::new(assets), Arc::new(source))
}
#[test]
fn mask_pair_and_single_shot_tail() {
    let host = video(Synthetic {
        short_alpha: true,
        audio: false,
    });
    host.media(&request("video:fx", "a", false)).unwrap();
    assert_eq!(&*host.video("video:fx").unwrap().rgba, &[12, 2, 3, 81]);
    assert!(host.media(&request("video:fx", "a", true)).is_err());
    host.tick(10).unwrap();
    assert_eq!(&*host.video("video:fx").unwrap().rgba, &[13, 2, 3, 81]);
    host.tick(10).unwrap();
    assert!(!host.playback("video:fx").playing);
    host.tick(100).unwrap();
    assert_eq!(&*host.video("video:fx").unwrap().rgba, &[13, 2, 3, 81]);
    host.media(&Media::Stop {
        id: "video:fx".into(),
        fade_ms: 0,
    })
    .unwrap();
    assert!(host.video("video:fx").is_none());
}
#[test]
fn video_pcm_preroll_and_audio_driven_frame_switch() {
    let host = video(Synthetic {
        short_alpha: false,
        audio: true,
    });
    host.set_output_active(true);
    host.media(&request("video", "a.ogv", false)).unwrap();
    let mut block = [0; 960];
    host.mix(&mut block);
    assert!(block[..96].iter().all(|v| *v > 8400));
    assert!(block[96..].iter().all(|v| *v == 0));
    host.tick(200).unwrap();
    assert_eq!(host.playback("video").position_ms, 10);
    assert_eq!(&*host.video("video").unwrap().rgba, &[13, 2, 3, 255]);
}
#[test]
fn loop_reopens_reader_and_preserves_timing() {
    let host = video(Synthetic {
        short_alpha: false,
        audio: false,
    });
    host.media(&request("video:actor", "a", true)).unwrap();
    host.tick(170).unwrap();
    assert_eq!(host.playback("video:actor").position_ms, 0);
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 81);
    host.tick(10).unwrap();
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 82);
    host.tick(10).unwrap();
    assert_eq!(host.playback("video:actor").position_ms, 0);
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 81);
}

#[test]
fn silent_layer_follows_display_clock_despite_bursty_audio_device() {
    let host = video(Synthetic {
        short_alpha: false,
        audio: false,
    });
    host.set_output_active(true);
    host.media(&request("video:actor", "a", false)).unwrap();
    let mut pcm = [1i16; 8192];
    host.mix(&mut pcm);
    assert!(pcm.iter().all(|n| *n == 0));
    assert_eq!(host.playback("video:actor").position_ms, 0);
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 81);
    host.tick(10).unwrap();
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 82);
    host.mix(&mut pcm);
    assert_eq!(host.playback("video:actor").position_ms, 10);
    host.tick(20).unwrap();
    assert!(!host.playback("video:actor").playing);
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 82);
    host.media(&request("video:actor", "a", false)).unwrap();
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 81);
}

#[test]
fn silent_layer_seek_is_visible_before_the_next_tick_and_failure_keeps_frame() {
    let host = video(Synthetic {
        short_alpha: false,
        audio: false,
    });
    let id = "video:actor";
    host.media(&request(id, "a", false)).unwrap();
    let first = host.video(id).unwrap();
    assert_eq!(&*first.rgba, &[12, 2, 3, 81]);
    host.media(&Media::Seek {
        id: id.into(),
        ms: 12,
    })
    .unwrap();
    let second = host.video(id).unwrap();
    assert_eq!(&*second.rgba, &[13, 2, 3, 82]);
    assert_eq!(host.playback(id).position_ms, 12);
    assert!(host
        .media(&Media::Seek {
            id: id.into(),
            ms: 21
        })
        .is_err());
    assert!(Arc::ptr_eq(&second, &host.video(id).unwrap()));
    assert_eq!(host.playback(id).position_ms, 12);
    host.media(&Media::Seek {
        id: id.into(),
        ms: 0,
    })
    .unwrap();
    assert_eq!(first, host.video(id).unwrap());
    assert_eq!(host.playback(id).position_ms, 0);
}

#[test]
fn delayed_initial_pts_starts_at_first_display_request() {
    struct Delayed;
    impl VideoSource for Delayed {
        fn open(&self, _: ResourceStream, _: VideoRole) -> Result<Box<dyn VideoDecoder>, String> {
            let packet = VideoUnit::Frame {
                pts_us: 10_000,
                duration_us: 10_000,
                rgba: vec![1, 2, 3, 255],
            };
            Ok(Box::new(Decoder {
                packets: VecDeque::from([packet]),
                audio: false,
            }))
        }
    }
    let assets = Resources::from_memory([("late.ogv", vec![0])]).unwrap();
    let host = MediaHost::with_video_source(Arc::new(assets), Arc::new(Delayed));
    let id = "video:late";
    host.media(&request(id, "late", false)).unwrap();
    host.tick(100).unwrap();
    assert_eq!(host.playback(id).position_ms, 0);
    assert!(host.video(id).is_none());
    host.tick(9).unwrap();
    assert!(host.video(id).is_none());
    host.tick(1).unwrap();
    assert_eq!(host.playback(id).position_ms, 10);
    assert_eq!(&*host.video(id).unwrap().rgba, &[1, 2, 3, 255]);
    host.tick(10).unwrap();
    assert!(!host.playback(id).playing);
    assert!(host.video(id).is_some());
}

#[test]
fn emergency_mute_advances_pcm_without_changing_track_gain() {
    let host = sounds();
    host.media(&request("held", "voice.wav", false)).unwrap();
    host.set_output_muted(true).unwrap();
    let mut out = [44; 480];
    host.mix(&mut out);
    assert!(out.iter().all(|&s| s == 0));
    assert_eq!(host.playback("held").position_ms, 5);
    host.set_output_muted(false).unwrap();
    host.mix(&mut out);
    // Compare to the same stream without muting, including the mixer's
    // center-pan gain and quantization, rather than raw mono PCM.
    let reference = sounds();
    reference
        .media(&request("ref", "voice.wav", false))
        .unwrap();
    let mut expected = [0; 480];
    reference.mix(&mut expected);
    reference.mix(&mut expected);
    assert!(expected.iter().all(|&s| s != 0));
    assert_eq!(out, expected);
    assert!(!host.playback("held").playing);
}

#[test]
fn staged_load_cannot_leak_an_earlier_sound_when_a_later_track_fails() {
    let host = Arc::new(sounds());
    host.media(&request("v", "voice", true)).unwrap();
    host.media(&Media::Stop {
        id: "v".into(),
        fade_ms: 100,
    })
    .unwrap();
    let old = host.playback("v");
    let replace = request("v", "beat", true);
    let mut next = host.restore_bank();
    next.stage(&replace).unwrap();
    assert_eq!(host.playback("v"), old);
    assert!(next
        .publish(&[replace, request("x", "wrong.ogg", false)])
        .is_err());
    assert_eq!(host.playback("v"), old);
    let mut out = [0; 960];
    host.mix(&mut out);
    // A centered mono source uses equal-power panning to both channels.
    assert_eq!(out[..2], [7071, 7071]);
    assert!(out[958] < out[0] && out[958] > 0);
    let control = Arc::new(sounds());
    control.media(&request("v", "voice", true)).unwrap();
    control
        .media(&Media::Stop {
            id: "v".into(),
            fade_ms: 100,
        })
        .unwrap();
    let mut reference = [0; 960];
    control.mix(&mut reference);
    assert_eq!(out, reference);
}
#[test]
fn staged_video_is_inspectable_before_publish_and_preserves_device_state() {
    let host = Arc::new(video(Synthetic {
        short_alpha: false,
        audio: false,
    }));
    host.pause_all(true);
    let mut next = host.restore_bank();
    let req = request("video:actor", "a", false);
    assert_eq!(next.stage(&req).unwrap().width, 1);
    let first = next.still("video:actor").unwrap();
    assert_eq!(first.rgba[3], 81);
    assert!(host.video_still("video:actor").is_none());
    next.publish(&[req]).unwrap();
    assert!(host.playback("video:actor").paused);
    host.pause_all(false);
    host.tick(100).unwrap();
    assert_eq!(host.playback("video:actor").position_ms, 0);
    assert!(Arc::ptr_eq(&host.video("video:actor").unwrap(), &first));
    host.tick(10).unwrap();
    assert_eq!(host.video("video:actor").unwrap().rgba[3], 82);
}

#[test]
fn writer_distinguishes_eof_and_mute_from_a_starved_queue() {
    use selenis_media::MixStatus;
    let host = sounds();
    host.set_output_active(true);
    host.media(&request("one", "voice.wav", false)).unwrap();
    let mut out = [0i16; 1920];
    assert_eq!(host.try_mix(&mut out), MixStatus::Ready);
    assert!(out[..960].iter().any(|&v| v != 0));
    assert!(out[960..].iter().all(|&v| v == 0));
    host.media(&request("loop", "voice.wav", true)).unwrap();
    let mut empty = false;
    for _ in 0..48 {
        if host.try_mix(&mut out) == MixStatus::Starved {
            empty = true;
            break;
        }
    }
    assert!(empty);
    let before = host.playback("loop").position_ms;
    assert_eq!(host.try_mix(&mut out), MixStatus::Starved);
    assert_eq!(before, host.playback("loop").position_ms);
    host.tick(16).unwrap();
    assert_eq!(host.try_mix(&mut out), MixStatus::Ready);
    assert!(out.iter().all(|&v| v != 0));
    host.set_output_muted(true).unwrap();
    assert_eq!(host.try_mix(&mut out), MixStatus::Ready);
    assert!(out.iter().all(|&v| v == 0));
}

#[test]
fn device_writer_matches_callback_across_partial_and_muted_blocks() {
    use selenis_media::MixStatus;
    let device = sounds();
    let reference = sounds();
    for host in [&device, &reference] {
        host.set_output_active(true);
        host.media(&request("a", "voice.wav", true)).unwrap();
        host.media(&request("b", "beat.WAV", false)).unwrap();
    }
    for i in 0..50 {
        for host in [&device, &reference] {
            if i == 24 {
                host.tick(16).unwrap();
            }
            host.set_output_muted(i == 3).unwrap();
            host.pause_all(i == 5);
        }
        let mut expected = [17i16; 957];
        let mut actual = [29i16; 957];
        let status = reference.try_mix(&mut expected);
        assert_ne!(status, MixStatus::Busy);
        assert_eq!(device.mix_for_writer(&mut actual).0, status);
        assert_eq!(expected, actual);
        assert_eq!(
            device.playback("a").position_ms,
            reference.playback("a").position_ms
        );
    }
}

#[test]
fn crossfade_retires_previous_secondary() {
    let host = sounds();
    host.set_output_active(true);
    let music = |volume, crossfade| Media::Play {
        id: "bgm".into(),
        file: "voice.wav".into(),
        kind: MediaKind::Music,
        looping: true,
        volume,
        pan: 0.,
        fade_ms: if crossfade { 500 } else { 0 },
        crossfade,
        start_ms: 0,
    };
    host.media(&music(1., false)).unwrap();
    host.media(&music(0., true)).unwrap();
    let mut block = [0i16; 960];
    host.mix(&mut block);
    assert!(block[0] > 0, "A must fade out while B fades in");
    host.media(&music(0., false)).unwrap();
    host.mix(&mut block);
    assert!(
        block.iter().all(|&v| v == 0),
        "A still audible after replacing A→B with silence C: {}",
        block[0]
    );
}

#[test]
fn video_packet_order_keeps_pcm_prefix() {
    struct Rearranged(u8);
    impl VideoSource for Rearranged {
        fn open(&self, _: ResourceStream, _: VideoRole) -> Result<Box<dyn VideoDecoder>, String> {
            let mut packets = VecDeque::new();
            let burst = |i: i64| VideoUnit::Audio {
                pts_us: i * 10_000,
                stereo: vec![12000; 480 * 2],
            };
            if self.0 != 2 {
                packets.push_back(burst(0));
            }
            for i in 0..10 {
                packets.push_back(VideoUnit::Frame {
                    pts_us: i * 10_000,
                    duration_us: 10_000,
                    rgba: vec![i as u8, 2, 3, 255],
                });
            }
            if self.0 == 1 {
                packets.extend((1..10).map(burst));
            } else if self.0 == 2 {
                packets.extend((0..10).map(burst));
            } else {
                packets.pop_front();
                for i in (0..10).rev() {
                    packets.push_front(burst(i));
                }
            }
            struct Ordered(VecDeque<VideoUnit>);
            impl VideoDecoder for Ordered {
                fn metadata(&self) -> VideoMetadata {
                    VideoMetadata {
                        width: 1,
                        height: 1,
                        duration_us: Some(100000),
                        has_audio: true,
                    }
                }
                fn next(&mut self) -> Result<VideoUnit, String> {
                    Ok(self.0.pop_front().unwrap_or(VideoUnit::End))
                }
            }
            Ok(Box::new(Ordered(packets)))
        }
    }
    let first_block = |late| {
        let files = Resources::from_memory([("clip.ogv", vec![1])]).unwrap();
        let host = MediaHost::with_video_source(Arc::new(files), Arc::new(Rearranged(late)));
        host.set_output_active(true);
        host.media(&request("video", "clip.ogv", false)).unwrap();
        let mut block = [0i16; 1920];
        assert_eq!(host.try_mix(&mut block), selenis_media::MixStatus::Ready);
        assert!(block.iter().all(|x| *x > 8000));
        host.tick(10).unwrap();
        block[0]
    };
    let early = first_block(0);
    assert_eq!(first_block(1), early);
    assert!(early > 8000);
    assert_eq!(
        first_block(2),
        early,
        "a video packet cannot prove a gap in the audio track"
    );
}

#[test]
fn crossfade_reentry_keeps_one_tail_and_sstop_targets_the_primary() {
    let host = sounds();
    host.set_output_active(true);
    for i in 0..140 {
        host.media(&Media::Play {
            id: "bgm".into(),
            file: "voice.wav".into(),
            kind: MediaKind::Music,
            looping: true,
            volume: 1.,
            pan: 0.,
            fade_ms: 500,
            crossfade: i != 0,
            start_ms: 0,
        })
        .unwrap();
        host.mix(&mut [0i16; 960]);
    }
    host.media(&Media::Stop {
        id: "bgm".into(),
        fade_ms: 0,
    })
    .unwrap();
    let mut block = [1i16; 960];
    host.mix(&mut block);
    assert!(
        block.iter().any(|s| *s > 0),
        "the prior fade remains independent"
    );
    host.retire_music(None).unwrap();
    host.mix(&mut block);
    assert_eq!(block, [0; 960]);
    host.media(&request("fx", "voice.wav", true)).unwrap();
    host.mix(&mut block);
    assert!(block.iter().all(|v| *v > 0));
}
