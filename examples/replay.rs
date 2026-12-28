// SPDX-License-Identifier: GPL-3.0-or-later
//! A headless desktop driver for the real game runtime. Commands are JSON
//! Lines on stdin, diagnostics on stderr. Game files can only be read.
//! Saves are in memory. Optional captures go to build/replay/<run>/.
use selenis_android::{
    content::{PackagedGame, SaveStore},
    host::{HostOptions, Motion},
    model::Provider,
    paint::Software,
    runtime::{Frame, Input, Source},
    session::Session,
};
use serde_json::{json, Value};
use std::{
    env,
    fs::{self, File},
    io::{self, BufRead, Write},
    path::{Path, PathBuf},
    sync::Arc,
    time::Instant,
};
type Result<T> = std::result::Result<T, Box<dyn std::error::Error>>;

struct Replay {
    game: Session,
    store: Arc<SaveStore>,
    slot: u16,
    sw: Software,
    elapsed: u64,
    dir: PathBuf,
    state: Option<Vec<u8>>,
    counter: usize,
}
fn report_frame(f: &Frame) -> Value {
    let mut count = [0; 6];
    let mut actors = Vec::new();
    for item in f.layers.iter() {
        count[match &item.source {
            Source::Solid(_) => 0,
            Source::Image(_) => 1,
            Source::Text(_) => 2,
            Source::Emote(id) => {
                actors.push(*id);
                3
            }
            Source::Video(_) => 4,
            Source::Group(_) => continue,
            Source::Pixels(_) | Source::SavedImage(_, _) => 5,
        }] += 1;
    }
    json!({"time":f.time_ms,"number":f.number,"revision":f.revision,"layers":count,
        "actors":actors,"transition":f.transition.as_ref().map(|t|t.progress)})
}
impl Replay {
    fn run(&mut self, q: &Value) -> Result<Value> {
        let start = Instant::now();
        let g = &mut self.game;
        let frames = q["frames"].as_u64().unwrap_or(0);
        let mut f = g.runtime.frame();
        let mut save = None;
        let mut result = None;
        if let Some(op) = q["slot"].as_str() {
            // Named operations include the game's own save/load callbacks, unlike
            // the low-level BOWS memory API. Only the private memory store is used.
            let name = format!("save{:04}.dat", self.slot);
            let tag = match op {
                "save" => "save",
                "load" => {
                    self.store.read(&name)?.ok_or("empty slot")?;
                    "load"
                }
                _ => return Err("unknown slot operation".into()),
            };
            let command = format!(r#"engine:tag{{"{tag}",file="{name}"}}"#);
            g.runtime.run_lua("slot", command.as_bytes())?;
            if op == "save" {
                save = Some(self.store.read(&name)?.ok_or("slot was not written")?.len());
            }
            f = g.runtime.frame();
        }
        if q["save"].as_bool() == Some(true) {
            let state = g.runtime.save_to_memory()?;
            save = Some(state.len());
            self.state = Some(state);
        }
        if q["load"].as_bool() == Some(true) {
            g.runtime
                .load_from_memory(self.state.as_deref().ok_or("empty replay slot")?)?;
            f = g.runtime.frame();
        }
        if let Some(v) = q["focus"].as_bool() {
            g.foreground(v)?
        }
        if let Some(answer) = q["answer"].as_bool() {
            let p = g.host.prompt()?.ok_or("no pending dialog")?;
            result = Some(format!(
                "{:?}",
                g.respond(
                    p.ticket,
                    answer,
                    q["text"].as_str().unwrap_or(&p.dialog.initial)
                )?
            ));
        }
        if q["advance"].as_bool() == Some(true) {
            g.input(Input::Advance)?;
        }
        if let Some(key) = q["key"].as_i64() {
            g.input(Input::Key {
                code: key as i32,
                down: true,
            })?;
            g.input(Input::Key {
                code: key as i32,
                down: false,
            })?;
        }
        if let Some(a) = q["pointer"].as_array() {
            let action = a.first().and_then(Value::as_str).ok_or("pointer action")?;
            let x = a.get(1).and_then(Value::as_f64).unwrap_or_default() as f32;
            let y = a.get(2).and_then(Value::as_f64).unwrap_or_default() as f32;
            let id = a.get(3).and_then(Value::as_i64).unwrap_or(0) as i32;
            g.input(match action {
                "down" => Input::Down { id, x, y },
                "move" => Input::Move { id, x, y },
                "up" => Input::Up { id, x, y },
                "cancel" => Input::Cancel,
                _ => return Err("invalid action".into()),
            })?;
        }
        if frames > 65536 {
            return Err("too many frames in request".into());
        }
        let mut max_us = 0;
        for _ in 0..frames {
            let t = Instant::now();
            let prev = self.elapsed * 1000 / 60;
            self.elapsed += 1;
            let ms = self.elapsed * 1000 / 60 - prev;
            f = match g.step(ms as u32) {
                Ok(frame) => frame,
                Err(e) => {
                    let (file, index) = g.runtime.position();
                    return Err(format!("{}#{index} tick {}: {e}", file, self.elapsed).into());
                }
            };
            if q["compose"].as_bool() == Some(true) {
                self.sw.draw(&g.host, &f)?;
            }
            max_us = max_us.max(t.elapsed().as_micros());
            if q["until_dialog"].as_bool() == Some(true) && g.host.prompt()?.is_some() {
                break;
            }
        }
        let mut capture = None;
        if q["image"].as_bool() == Some(true) {
            let b = self.sw.draw(&g.host, &f)?;
            self.counter += 1;
            let name = format!("scene-{:03}.png", self.counter);
            fs::create_dir_all(&self.dir)?;
            let file = File::create_new(self.dir.join(&name))?;
            let mut enc = png::Encoder::new(io::BufWriter::new(file), b.width, b.height);
            enc.set_color(png::ColorType::Rgba);
            enc.set_compression(png::Compression::Fast);
            let mut writer = enc.write_header()?;
            writer.write_image_data(&b.rgba)?;
            writer.finish()?;
            capture = Some(name)
        }
        let mut layers = Vec::new();
        if q["detail"].as_bool() == Some(true) {
            for item in f.layers.iter() {
                let file = match &item.source {
                    Source::Image(path) | Source::SavedImage(path, _) => Some(path.clone()),
                    _ => None,
                };
                layers.push(json!({"id":item.id.as_ref(),"image":file.as_deref(),"bounds":[item.bounds.width,item.bounds.height],
                    "opacity":item.opacity,"at":[item.transform.tx,item.transform.ty],"shader":item.shader.as_deref()}));
            }
        }
        // Report the visible text only to a local comparison, never to stdout.
        let matches_text = q["contains"].as_str().map(|needle| {
            let mut text = String::new();
            for item in f.layers.iter() {
                if let Source::Text(part) = &item.source {
                    text.push_str(&part.text);
                }
            }
            text.contains(needle)
        });
        let variable = q["variable"]
            .as_str()
            .and_then(|name| g.runtime.variable(name));
        let (file, index) = g.runtime.position();
        let (bytes, hits, decoded) = g.host.image_stats()?;
        Ok(
            json!({"state":format!("{:?}",g.runtime.status()),"file":file,"block":index,"frame":report_frame(&f),
            "dialog":g.host.prompt()?.map(|p|(p.ticket,p.dialog.edit,p.dialog.buttons.len())),
            "matches_text":matches_text,"execution":g.runtime.execution_state(),"entry":q["label"],"capture":capture,"save_len":save,"answer":result,"variable":variable,"draws":layers,
            "elapsed_us":start.elapsed().as_micros(),"max_step_us":max_us,
            "bytes_cached":bytes,"image_hits":hits,"images_decoded":decoded,"diagnostics":g.host.drain_log()?.len()}),
        )
    }
}
fn main() -> Result<()> {
    let mut it = env::args().skip(1);
    let root = PathBuf::from(
        it.next()
            .ok_or("replay GAME_DIR [--provider ABSOLUTE_LIBRARY] [--font FILE] [--verbose]")?,
    );
    let mut provider = None;
    let mut font = None;
    let mut verbose = false;
    let mut preflight = false;
    let mut platform = "android".to_owned();
    let mut slot = 1u16;
    let mut seed = None;
    while let Some(flag) = it.next() {
        match flag.as_str() {
            "--verbose" => verbose = true,
            "--preflight" => preflight = true,
            "--provider" => {
                provider = Some(PathBuf::from(it.next().ok_or("missing library path")?))
            }
            "--font" => font = Some(PathBuf::from(it.next().ok_or("missing font path")?)),
            "--windows" => platform = "windows".into(),
            "--slot" => {
                slot = it.next().ok_or("missing slot number")?.parse()?;
                if slot > 9999 {
                    return Err("slot outside 0..9999".into());
                }
            }
            "--seed-dir" => {
                seed = Some(PathBuf::from(
                    it.next().ok_or("missing isolated seed directory")?,
                ))
            }
            _ => return Err("unrecognized replay option".into()),
        }
    }
    let game = PackagedGame::open(root.canonicalize()?, &platform.to_ascii_uppercase())?;
    let inspected = game.inspect()?;
    let observation = serde_json::from_str::<Value>(&inspected.json())?;
    if preflight {
        // Emit inspection even when boot fails, without executing a known
        // blocked entry or consuming a seed outside the active test.
        println!("{}", json!({"inspection":observation}));
        io::stdout().flush()?;
        if !inspected.can_launch {
            return Ok(());
        }
    }
    let dir = Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("build/replay")
        .join(format!(
            "{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)?
                .as_millis()
        ));
    let motion = if let Some(lib) = provider {
        if !lib.is_absolute() {
            return Err("provider must be an explicitly trusted absolute path".into());
        }
        if game.resources.first_supported_psb()?.is_some() {
            // SAFETY: only the host's explicit command-line path is accepted.
            Motion::Enabled(unsafe { Provider::load(&lib)? })
        } else {
            Motion::Deferred
        }
    } else {
        Motion::Disabled
    };
    let store = Arc::new(SaveStore::memory());
    if let Some(seed) = seed {
        use std::io::Read;
        let name = format!("save{slot:04}.dat");
        let screenshot = format!("save{slot:04}.png");
        for file in [
            name.as_str(),
            screenshot.as_str(),
            "saveg.dat",
            "system.dat",
            "autosave.dat",
        ] {
            let path = seed.join(file);
            if file != name && !path.try_exists()? {
                continue;
            }
            if !path.symlink_metadata()?.is_file() {
                return Err("seed is not a regular file".into());
            }
            let mut bytes = Vec::new();
            File::open(path)?
                .take((32 << 20) + 1)
                .read_to_end(&mut bytes)?;
            if bytes.len() > 32 << 20 {
                return Err("seed exceeds slot size limit".into());
            }
            store.write(file, &bytes)?;
        }
    }
    let boot = |game| {
        Session::start(
            game,
            Some(store.clone()),
            HostOptions {
                font: font.clone(),
                motion: motion.clone(),
                verbose,
                pc_touch: inspected.pc_touch_compat(),
                ..Default::default()
            },
            &platform,
        )
    };
    let mut replay = Replay {
        game: boot(game)?,
        store: store.clone(),
        slot,
        sw: Software::default(),
        elapsed: 0,
        dir,
        state: None,
        counter: 0,
    };
    println!(
        "{}",
        json!({"run":replay.dir.file_name().unwrap().to_string_lossy(),"inspection":observation})
    );
    io::stdout().flush()?;
    for line in io::stdin().lock().lines() {
        let request: Value = serde_json::from_str(&line?)?;
        if request["restart"].as_bool() == Some(true) {
            replay.game.shutdown()?;
            drop(replay.game);
            replay.state = None;
            replay.elapsed = 0;
            replay.sw = Software::default();
            let game = PackagedGame::open(root.canonicalize()?, &platform.to_ascii_uppercase())?;
            replay.game = boot(game)?;
        }
        let response = replay.run(&request)?;
        println!("{response}");
        io::stdout().flush()?;
    }
    replay.game.shutdown()?;
    Ok(())
}
