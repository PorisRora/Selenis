// SPDX-License-Identifier: GPL-3.0-or-later
use super::*;
use crate::script::Reason;
use mlua::{
    Error as LuaError, IntoLuaMulti, MultiValue, Result as LuaResult, UserData, UserDataMethods,
};

struct Engine<const MODEL: bool>;
const METHOD_NAMES: &[&str] = &[
    "now",
    "getFrameNumber",
    "random",
    "getMousePoint",
    "getTouchCount",
    "getTouchPoint",
    "isPush",
    "isDown",
    "isDownEdge",
    "isUpEdge",
    "isDecide",
    "overrideKey",
    "setUseMultiTouch",
    "setFlickSensitivity",
    "setUseTouchHold",
    "file",
    "isFileExists",
    "include",
    "convertEncoding",
    "loadPngComments",
    "setMagicPath",
    "bindSurface",
    "bindSurfaceAsync",
    "unbindSurface",
    "clearSurfaceLoadQueue",
    "isLoadingSurface",
    "restoreFontCache",
    "tag",
    "enqueueTag",
    "var",
    "setTagFilter",
    "setEventFilter",
    "setEventHandler",
    "setLogFilter",
    "debug",
    "getScriptStatus",
    "setScriptStatus",
    "debugSkip",
    "getScriptWaitReason",
    "getScriptStack",
    "setScriptStack",
    "getScriptBlock",
    "getScriptSize",
    "saveToMemory",
    "loadFromMemory",
    "createEmoteLayer",
    "getEmoteLayer",
    "getEmoteVersion",
    "writeClipboard",
    "getWindowHandle",
    "callShellExecute",
    "setHttpResponse",
    "callOeAPI",
    "setUseGlobalCapture",
    "initNis",
    "dumpMemoryStatus",
];
impl<const MODEL: bool> UserData for Engine<MODEL> {
    fn add_methods<M: UserDataMethods<Self>>(methods: &mut M) {
        for &name in METHOD_NAMES {
            if !MODEL
                && matches!(
                    name,
                    "getEmoteVersion" | "createEmoteLayer" | "getEmoteLayer"
                )
            {
                continue;
            }
            methods.add_method(name, move |lua, _, mut args: MultiValue| {
                if matches!(name, "setHttpResponse" | "restoreFontCache") && args.len() != 1 {
                    read(lua, |c| {
                        c.host.log(1, &format!("{name} expects one string"))
                    });
                    return Ok(MultiValue::new());
                }
                let arg = args.pop_front().unwrap_or(Value::Nil);
                invoke(lua, name, arg)
            });
        }
    }
}

fn runtime<T>(v: Result<T>) -> LuaResult<T> {
    v.map_err(LuaError::runtime)
}
fn number(v: &Value) -> Option<f64> {
    match v {
        Value::Integer(n) => Some(*n as f64),
        Value::Number(n) => Some(*n),
        _ => None,
    }
}
fn int(v: &Value) -> LuaResult<i32> {
    let n = number(v)
        .ok_or_else(|| LuaError::runtime("expected number"))?
        .trunc();
    if !(i32::MIN as f64..=i32::MAX as f64).contains(&n) {
        return Err(LuaError::runtime("integer out of range"));
    }
    Ok(n as i32)
}
fn tag_number(v: f64) -> LuaResult<String> {
    let n = (v as f32).floor() as f64;
    if !(i32::MIN as f64..=i32::MAX as f64).contains(&n) {
        return Err(LuaError::runtime("tag number out of range"));
    }
    Ok((n as i32).to_string())
}
fn string(lua: &Lua, v: &Value) -> LuaResult<String> {
    if let Value::String(s) = v {
        Ok(decode(lua, s))
    } else {
        Err(LuaError::runtime("expected string"))
    }
}
fn table(v: &Value) -> LuaResult<&Table> {
    v.as_table()
        .ok_or_else(|| LuaError::runtime("expected table"))
}
fn get_string(lua: &Lua, t: &Table, k: &str) -> LuaResult<String> {
    Ok(t.raw_get::<Option<mlua::String>>(k)?
        .map(|s| decode(lua, &s))
        .unwrap_or_default())
}
fn point(lua: &Lua, (x, y): (f32, f32)) -> LuaResult<Table> {
    let p = lua.create_table_with_capacity(0, 2)?;
    p.raw_set("x", x)?;
    p.raw_set("y", y)?;
    Ok(p)
}
fn parse(lua: &Lua, v: Value) -> LuaResult<Tag> {
    // A directly submitted tag has line -1. It bypasses the script filter,
    // which lets the filter delegate a replacement without recursive entry.
    // Raw table iteration cannot enter a metamethod. The charset is fixed
    // for the whole call; acquire it once, before walking the original order.
    let charset = read(lua, |c| c.charset);
    let mut tag = Tag {
        line: -1,
        cp932: charset == selenis_content::EngineCharset::Cp932,
        ..Tag::default()
    };
    match v {
        Value::String(s) => tag.name = decode_value(charset, &s),
        Value::Table(t) => {
            let mut bytes = 0usize;
            t.for_each::<Value, Value>(|k, v| {
                if number(&k).is_some_and(|key| (1.0..2.0).contains(&key)) {
                    if let Value::String(s) = v {
                        tag.name = decode_value(charset, &s);
                    }
                } else if let Value::String(k) = k {
                    let key = decode_value(charset, &k);
                    let text = match v {
                        Value::String(s) => decode_value(charset, &s),
                        Value::Integer(i) => tag_number(i as f64)?,
                        Value::Number(n) => tag_number(n)?,
                        _ => return Ok(()),
                    };
                    bytes += key.len() + text.len();
                    if key.len() > 128 || tag.fields.len() >= 128 || bytes > 16 << 20 {
                        return Err(LuaError::runtime("tag field budget exceeded"));
                    }
                    tag.fields.insert(key, text);
                }
                Ok(())
            })?;
        }
        _ => return Err(LuaError::runtime("tag expects string or table")),
    }
    if tag.name.len() > 128 || tag.name.contains('\0') {
        return Err(LuaError::runtime("invalid tag name"));
    }
    Ok(tag)
}
fn block(lua: &Lua, t: &Tag) -> LuaResult<Table> {
    let result = lua.create_table_with_capacity(0, 3)?;
    result.raw_set("command", encode(lua, &t.name)?)?;
    result.raw_set("line", t.line)?;
    result.raw_set("parameter", params(lua, &t.fields)?)?;
    Ok(result)
}
fn stack(lua: &Lua) -> LuaResult<Table> {
    let frames = read(lua, |c| {
        let s = &c.game.script;
        s.calls
            .iter()
            .chain(std::iter::once(&s.active))
            .cloned()
            .collect::<Vec<_>>()
    });
    let result = lua.create_table_with_capacity(frames.len(), 0)?;
    for (index, pos) in frames.iter().enumerate() {
        let entry = lua.create_table_with_capacity(0, 3)?;
        entry.raw_set("file", encode(lua, &pos.file)?)?;
        entry.raw_set("index", pos.index)?;
        let q = lua.create_table_with_capacity(pos.queue.len(), 0)?;
        let origin = usize::from(index + 1 != frames.len());
        for (i, t) in pos.queue.iter().enumerate() {
            q.raw_set(i + origin, block(lua, t)?)?;
        }
        entry.raw_set("reservedCommands", q)?;
        result.raw_set(index + 1, entry)?;
    }
    Ok(result)
}
fn set_position(lua: &Lua, input: &Table) -> LuaResult<()> {
    let file = get_string(lua, input, "file")?;
    let id = runtime(script::ensure(lua, &file))?
        .ok_or_else(|| LuaError::runtime("script not found"))?;
    let pos = input.raw_get::<Option<u32>>("index")?.map(|i| i as usize);
    runtime(edit(lua, |c| {
        if c.loading || c.game.scene.transition.is_some() || c.dialog.is_some() {
            return Err("cannot reposition the current script".into());
        }
        let caret = &mut c.game.script.active;
        let index = pos.unwrap_or(caret.index);
        if c.programs.get(&id).is_none_or(|p| index > p.blocks.len()) {
            return Err("script index out of range".into());
        }
        c.input.cancel_button();
        caret.file = id;
        caret.index = index;
        Ok(())
    }))
}
fn wait_reason(lua: &Lua) -> LuaResult<Table> {
    let t = lua.create_table()?;
    match read(lua, |c| c.game.script.active.reason.clone()) {
        Reason::Time(deadline) => t.raw_set("time", deadline as u32)?,
        Reason::Sound(name) => t.raw_set("sound", encode(lua, &name)?)?,
        Reason::Video(name) => t.raw_set("video", encode(lua, &name)?)?,
        Reason::Text(clear) => t.raw_set(if clear { "textClearTween" } else { "textTween" }, 1)?,
        _ => {}
    }
    Ok(t)
}
fn debug_skip(lua: &Lua, request: &Value) -> LuaResult<()> {
    if read(lua, |c| {
        c.loading || c.game.scene.transition.is_some() || c.restoring
    }) {
        return Err(LuaError::runtime(
            "cannot set debug target during loading or transition",
        ));
    }
    let Value::Table(args) = request else {
        log(lua, 1, "debugSkip expects a parameter table");
        return Ok(());
    };
    let field = |name: &str| -> LuaResult<Option<i32>> {
        let value = args.raw_get::<Value>(name)?;
        if number(&value).is_some() {
            Ok(Some(int(&value)?))
        } else {
            Ok(None)
        }
    };
    let index = field("index")?;
    let line = field("line")?;
    let label = match args.raw_get::<Value>("label")? {
        Value::String(raw) => {
            if raw.as_bytes().len() > 128 || raw.as_bytes().contains(&0) {
                return Err(LuaError::runtime("invalid debug label"));
            }
            Some(decode(lua, &raw))
        }
        _ => None,
    };
    let resolved = edit(lua, |c| {
        let s = &mut c.game.script;
        let target = index.filter(|v| *v != -1).or_else(|| {
            let program = c.programs.get(&s.active.file)?;
            let offset = line
                .filter(|v| *v != -1)
                .and_then(|n| program.blocks.iter().position(|t| t.line == n))
                .or_else(|| {
                    program
                        .labels
                        .get(label.as_deref().filter(|k| !k.is_empty())?)
                        .copied()
                })?;
            i32::try_from(offset).ok()
        });
        if let Some(target) = target {
            if target == 0 {
                s.debug_target = None;
                c.game.media.discard_debug_audio();
            } else {
                if s.debug_target.is_none() {
                    // Finish any prior visual edits in this same script tick.
                    c.game.scene.refresh(c.now);
                }
                s.debug_target = Some((s.active.file.clone(), target));
            }
            true
        } else {
            false
        }
    });
    if !resolved && (index.is_some() || line.is_some() || label.is_some()) {
        log(lua, 1, "debugSkip target not found");
    }
    Ok(())
}

fn include(lua: &Lua, file: &str) -> LuaResult<()> {
    let Some(key) = runtime(read(lua, |c| c.resolve(file)))? else {
        return Ok(());
    };
    if read(lua, |c| c.includes.len() >= 32 || c.includes.contains(&key)) {
        log(lua, 1, &format!("recursive include {key}"));
        return Ok(());
    }
    let Some(bytes) = read(lua, |c| c.assets.read(&key)).map_err(LuaError::external)? else {
        log(lua, 1, &format!("include missing {key}"));
        return Ok(());
    };
    edit(lua, |c| c.includes.push(key.clone()));
    let result = execute(lua, &key, &bytes);
    edit(lua, |c| c.includes.pop());
    if let Err(e) = result {
        log(lua, 1, &format!("include {key}: {e}"));
    }
    Ok(())
}

fn invoke(lua: &Lua, name: &str, arg: Value) -> LuaResult<MultiValue> {
    macro_rules! ret {
        ($v:expr) => {
            return ($v).into_lua_multi(lua)
        };
    }
    let text = || string(lua, &arg);
    match name {
        "now" => ret!(read(lua, |c| (c.now & 0x7fff_ffff) as u32)),
        "getFrameNumber" => ret!(read(lua, |c| (c.number & 0x7fff_ffff) as u32)),
        "random" => ret!(edit(lua, |c| c.game.random.next())),
        "getMousePoint" => ret!(point(lua, read(lua, |c| c.input.mouse))?),
        "getTouchCount" => ret!(read(lua, |c| c.input.touches.len())),
        "getTouchPoint" => {
            let t = lua.create_table()?;
            for (id, p) in read(lua, |c| c.input.touches.clone()) {
                t.raw_set(id, point(lua, p)?)?;
            }
            ret!(t);
        }
        "isPush" | "isDown" | "isDownEdge" | "isUpEdge" | "isDecide" => {
            let key = int(&arg)?;
            ret!(read(lua, |c| c.input.query(key, name)));
        }
        "overrideKey" => {
            let t = table(&arg)?;
            let key = t.raw_get::<Option<i32>>("key")?.unwrap_or(-1);
            let status = t.raw_get::<Option<i32>>("status")?.unwrap_or(-1);
            edit(lua, |c| c.input.override_key(key, status));
        }
        "setUseMultiTouch" => {
            let n = int(&arg)?;
            edit(lua, |c| c.input.touch_limit = n);
        }
        "setFlickSensitivity" => {
            let n = int(&arg)?;
            edit(lua, |c| c.input.flick = n);
        }
        "setUseTouchHold" => edit(lua, |c| c.input.hold = matches!(arg, Value::Boolean(true))),
        "file" => {
            let path = text()?;
            let bytes = runtime(read(lua, |c| c.read(&path)))?;
            ret!(bytes.map(|v| lua.create_string(v)).transpose()?);
        }
        "isFileExists" => {
            let path = text()?;
            ret!(read(lua, |c| c
                .resolve(&path)
                .ok()
                .flatten()
                .is_some_and(|k| c.assets.contains(&k))
                || c.save_key(&path).is_ok_and(|key| c
                    .saves
                    .as_ref()
                    .is_some_and(|s| s.contains(&key)))));
        }
        "include" => include(lua, &text()?)?,
        "convertEncoding" => {
            let t = table(&arg)?;
            let from = get_string(lua, t, "from")?;
            let to = get_string(lua, t, "to")?;
            let source = t.raw_get::<mlua::String>("source")?;
            let bytes = selenis_content::convert_encoding(&from, &to, &source.as_bytes())
                .map_err(LuaError::external)?;
            ret!(lua.create_string(bytes)?);
        }
        "loadPngComments" => {
            let path = text()?;
            let Some(bytes) = runtime(read(lua, |c| c.read(&path)))? else {
                ret!(Value::Nil)
            };
            let comments =
                selenis_content::read_png_comments(&bytes).map_err(LuaError::external)?;
            ret!(params(lua, &comments)?);
        }
        "setMagicPath" => {
            let t = table(&arg)?;
            let name = string(lua, &t.raw_get::<Value>(1)?)?;
            let path = string(lua, &t.raw_get::<Value>(2)?)?;
            edit(lua, |c| c.paths.set(&name, &path)).map_err(LuaError::external)?;
            edit(lua, |c| c.game.aliases = c.paths.snapshot());
        }
        "bindSurface" | "bindSurfaceAsync" | "unbindSurface" => {
            let p = text()?;
            let Some(path) = runtime(read(lua, |c| c.resolve(&p)))? else {
                return Ok(MultiValue::new());
            };
            runtime(edit(lua, |c| {
                match name {
                    "unbindSurface" => {
                        c.pins.remove(&path);
                        let head = c.preloads.front() == Some(&path);
                        c.preloads.retain(|x| x != &path);
                        if head && !c.restoring {
                            c.host
                                .prefetch_surface(c.preloads.front().map(String::as_str));
                        }
                    }
                    "bindSurfaceAsync" => {
                        if !c.pins.contains(&path) && !c.preloads.contains(&path) {
                            if c.preloads.len() >= 4096 {
                                return Err("surface queue full".into());
                            }
                            if c.preloads.is_empty() && !c.restoring {
                                c.host.prefetch_surface(Some(&path));
                            }
                            c.preloads.push_back(path);
                        }
                    }
                    _ => {
                        if crate::scene::surface(c, path.clone())?.is_some() {
                            c.pins.insert(path);
                        }
                    }
                }
                Ok(())
            }))?;
        }
        "clearSurfaceLoadQueue" => edit(lua, |c| {
            c.preloads.clear();
            if !c.restoring {
                c.host.prefetch_surface(None);
            }
        }),
        "isLoadingSurface" => {
            let path = if let Value::String(s) = &arg {
                Some(decode(lua, s))
            } else {
                None
            };
            ret!(read(lua, |c| match path {
                None => !c.preloads.is_empty(),
                Some(p) => c
                    .resolve(&p)
                    .ok()
                    .flatten()
                    .is_some_and(|key| c.preloads.contains(&key)),
            }));
        }
        "tag" | "enqueueTag" => {
            let mut t = parse(lua, arg)?;
            if name == "enqueueTag" && t.name == "wait" {
                t.origin = read(lua, |c| c.handler_origin);
            }
            if !t.name.is_empty() {
                if name == "tag" {
                    runtime(crate::commands::dispatch(lua, Arc::new(t)))?;
                } else {
                    runtime(edit(lua, |c| c.game.script.active.enqueue(t)))?;
                }
            }
        }
        "var" => {
            let source = text()?;
            let value = runtime(edit(lua, |c| c.game.vars.eval(&source)))?;
            ret!(encode(lua, &value)?);
        }
        "setTagFilter" => {
            lua.set_named_registry_value("selenis.filter", table(&arg)?.clone())?;
            edit(lua, |c| c.filter_charset = c.charset);
        }
        "setEventFilter" | "setLogFilter" => {
            let Value::Function(f) = arg else {
                return Err(LuaError::runtime("expected Lua function"));
            };
            lua.set_named_registry_value(
                if name == "setEventFilter" {
                    "selenis.event"
                } else {
                    "selenis.log"
                },
                f,
            )?;
        }
        "setEventHandler" => {
            let mut handlers = read(lua, |c| c.game.script.handlers.clone());
            for pair in table(&arg)?.clone().pairs::<Value, Value>() {
                let (Value::String(k), Value::String(v)) = pair? else {
                    continue;
                };
                let mut key = decode(lua, &k);
                let path = decode(lua, &v);
                if path.len() > 1024 || path.contains('\0') {
                    return Err(LuaError::runtime("invalid handler path"));
                }
                if key == "onClickWait" {
                    key = "onClickWaitIn".into();
                }
                if matches!(
                    key.as_str(),
                    "onEnterFrame"
                        | "onClickWaitIn"
                        | "onClickWaitOut"
                        | "onDebugSkipOut"
                        | "onSave"
                        | "onLoad"
                        | "onInputEvent"
                ) {
                    handlers.insert(key, path);
                }
            }
            edit(lua, |c| c.game.script.handlers = handlers);
        }
        "debug" => {
            let (level, message) = if let Value::Table(t) = &arg {
                (
                    t.raw_get::<Option<i32>>("level")?.unwrap_or(0),
                    get_string(lua, t, "data")?,
                )
            } else if let Value::Error(cause) = &arg {
                // pcall returns a native error object for a failed tag. Do
                // not turn diagnostic reporting into a second script error.
                (1, cause.to_string().chars().take(2048).collect())
            } else {
                (0, text()?)
            };
            log(lua, level, &message);
        }
        "getScriptStatus" => ret!(read(lua, |c| c.game.script.active.status)),
        "setScriptStatus" => {
            let n = int(&arg)?;
            runtime(edit(lua, |c| {
                if c.loading
                    || c.dialog.is_some()
                    || c.game.scene.transition.is_some()
                    || c.game.script.fullscreen.is_some()
                {
                    return Err("direct status mutation while a modal is active".into());
                }
                c.game.script.set_status(n)?;
                c.input.cancel_button();
                Ok(())
            }))?;
        }
        "debugSkip" => debug_skip(lua, &arg)?,
        "getScriptWaitReason" => ret!(wait_reason(lua)?),
        "getScriptStack" => ret!(stack(lua)?),
        "setScriptStack" => set_position(lua, table(&arg)?)?,
        "getScriptBlock" => {
            let t = table(&arg)?;
            let file = get_string(lua, t, "file")?;
            let idx = t.raw_get::<Option<i32>>("index")?.unwrap_or(0);
            let Some(file) = runtime(script::ensure(lua, &file))? else {
                ret!(Value::Nil)
            };
            let tag = read(lua, |c| {
                c.programs.get(&file)?.blocks.get(idx as usize).cloned()
            });
            ret!(tag.map(|v| block(lua, &v)).transpose()?);
        }
        "getScriptSize" => {
            let Some(file) = runtime(script::ensure(lua, &text()?))? else {
                ret!(Value::Nil)
            };
            ret!(read(lua, |c| c.programs.get(&file).map(|p| p.blocks.len())));
        }
        "saveToMemory" => ret!(lua.create_string(runtime(crate::persist::save(lua, None))?)?),
        "loadFromMemory" => {
            let Value::String(s) = arg else {
                return Err(LuaError::runtime("expected binary save"));
            };
            runtime(crate::persist::load(lua, &s.as_bytes(), None))?;
        }
        "getEmoteVersion" => ret!(read(lua, |c| c.host.emote_version().to_owned())),
        "getEmoteLayer" | "createEmoteLayer" => {
            ret!(emote::layer(lua, table(&arg)?, name == "createEmoteLayer")?)
        }
        "setHttpResponse" | "restoreFontCache" => {
            // Direct diagnostics deliberately bypass the Lua log filter.
            let outcome = match &arg {
                Value::String(v) => {
                    let bytes = v.as_bytes();
                    if name == "setHttpResponse" {
                        http::set(lua, bytes.as_ref())
                    } else {
                        edit(lua, |c| {
                            let prefix = c
                                .charset
                                .decode(http::prefix(bytes.as_ref()))
                                .map_err(error)?;
                            c.restore_fonts(&prefix).map(|_| ())
                        })
                    }
                }
                _ => Err("expected a string".into()),
            };
            if let Err(message) = outcome {
                read(lua, |c| c.host.log(1, &format!("{name}: {message}")));
            }
        }
        "writeClipboard" => {
            let s = text()?;
            runtime(read(lua, |c| c.host.clipboard(&s)))?;
        }
        "dumpMemoryStatus" => ret!(lua.used_memory()),
        "getWindowHandle" | "initNis" | "callShellExecute" => ret!(Value::Nil),
        _ => log(lua, 1, &format!("platform method unavailable: {name}")),
    }
    Ok(MultiValue::new())
}

pub(super) fn install(lua: &Lua) -> LuaResult<()> {
    let globals = lua.globals();
    let handle = if read(lua, |c| c.host.emote_version() == "deferred") {
        lua.create_userdata(Engine::<false>)?
    } else {
        lua.create_userdata(Engine::<true>)?
    };
    lua.set_named_registry_value("selenis.engine", handle.clone())?;
    globals.raw_set("engine", handle)?;
    for name in ["dofile", "loadfile", "load", "newproxy"] {
        globals.raw_set(name, Value::Nil)?;
    }
    globals.raw_set(
        "loadstring",
        lua.create_function(|lua, (src, name): (mlua::String, Option<String>)| {
            let bytes = src.as_bytes();
            let chunk = lua
                .load(bytes.as_ref())
                .set_mode(ChunkMode::Text)
                .set_name(name.unwrap_or_else(|| "=(loadstring)".into()));
            match chunk.into_function() {
                Ok(f) => f.into_lua_multi(lua),
                Err(e) => (Value::Nil, e.to_string()).into_lua_multi(lua),
            }
        })?,
    )?;
    let debug = lua.create_table()?;
    debug.raw_set(
        "traceback",
        lua.create_function(|lua, args: MultiValue| {
            let mut trace = args
                .iter()
                .find_map(|s| s.as_string())
                .map(|s| decode(lua, s))
                .unwrap_or_default();
            trace.push_str("\nstack traceback:");
            for n in 1..64 {
                let Some(place) = lua.inspect_stack(n, |frame| {
                    let location = frame.source();
                    let file = location.short_src.as_deref().unwrap_or("?");
                    format!("\n\t{file}:{}", frame.current_line().unwrap_or(0))
                }) else {
                    break;
                };
                trace.push_str(&place);
            }
            encode(lua, &trace)
        })?,
    )?;
    globals.raw_set("debug", debug)?;
    let helper = lua.create_table()?;
    helper.raw_set(
        "info",
        lua.create_function(|lua, ()| {
            let t = lua.create_table_with_capacity(0, 1)?;
            t.raw_set(
                "debug_skip_target",
                read(lua, |c| c.game.script.debug_index()),
            )?;
            Ok(t)
        })?,
    )?;
    helper.raw_set(
        "normalizeTagNumber",
        lua.create_function(|_, n: f64| tag_number(n))?,
    )?;
    helper.raw_set(
        "parseLayerColor",
        lua.create_function(|_, s: String| {
            let raw = s
                .strip_prefix("0x")
                .or_else(|| s.strip_prefix("0X"))
                .unwrap_or(&s);
            u32::from_str_radix(raw, 16).map_err(LuaError::external)
        })?,
    )?;
    helper.raw_set(
        "setVariable",
        lua.create_function(|lua, (key, v, local): (String, Value, Option<bool>)| {
            let value = if let Value::String(s) = &v {
                decode(lua, s).into()
            } else {
                int(&v)?.into()
            };
            runtime(edit(lua, |c| {
                c.game.vars.set(&key, value, local.unwrap_or(false))
            }))
        })?,
    )?;
    helper.raw_set(
        "peekVariable",
        lua.create_function(|lua, key: String| {
            let value = read(lua, |c| c.game.vars.peek(&key).map(|v| v.text()));
            value.map(|v| encode(lua, &v)).transpose()
        })?,
    )?;
    helper.raw_set(
        "pushVariableScope",
        lua.create_function(|lua, ()| {
            runtime(edit(lua, |c| {
                if c.game.vars.locals.len() >= 32 {
                    return Err("scope overflow".into());
                }
                c.game.vars.locals.push(Default::default());
                Ok(())
            }))
        })?,
    )?;
    helper.raw_set(
        "popVariableScope",
        lua.create_function(|lua, ()| {
            runtime(edit(lua, |c| {
                if c.game.vars.locals.len() <= c.game.script.calls.len() {
                    return Err("scope underflow".into());
                }
                c.game.vars.locals.pop();
                Ok(())
            }))
        })?,
    )?;
    lua.set_named_registry_value("selenis.sliders", lua.create_table()?)?;
    helper.raw_set(
        "setSliderCallback",
        lua.create_function(|lua, (id, f): (String, Option<Function>)| {
            let handlers = lua.named_registry_value::<Table>("selenis.sliders")?;
            handlers.raw_set(runtime(crate::scene::canonical(&id))?, f)
        })?,
    )?;
    let commands = lua.create_table()?;
    lua.set_named_registry_value("selenis.commands", commands)?;
    helper.raw_set(
        "registerCommand",
        lua.create_function(|lua, (key, f): (String, Function)| {
            let cmds = lua.named_registry_value::<Table>("selenis.commands")?;
            cmds.raw_set(key, f)
        })?,
    )?;
    helper.raw_set(
        "dispatchEvent",
        lua.create_function(|lua, arg: Value| {
            let t = parse(lua, arg)?;
            runtime(crate::commands::event(lua, t))
        })?,
    )?;
    helper.raw_set(
        "notifyFrame",
        lua.create_function(|lua, ()| runtime(notify(lua, "onEnterFrame", None)))?,
    )?;
    helper.raw_set(
        "pumpCommands",
        lua.create_function(|lua, n: Option<usize>| {
            let max = n.unwrap_or(4096).min(4096);
            let mut count = 0;
            while count < max {
                let Some(t) = edit(lua, |c| {
                    let pos = &mut c.game.script.active;
                    let v = pos.queue.pop_front()?;
                    pos.queue_bytes = pos.queue_bytes.saturating_sub(v.size());
                    Some(v)
                }) else {
                    break;
                };
                runtime(crate::commands::dispatch(lua, t))?;
                count += 1;
            }
            Ok(count)
        })?,
    )?;
    globals.raw_set("selenis", helper)?;
    Ok(())
}
