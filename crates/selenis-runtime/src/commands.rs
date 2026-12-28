// SPDX-License-Identifier: GPL-3.0-or-later
//! Both the VM and the script FIFO enter this dispatcher. Expansion is done
//! exactly once, before a script filter sees an independent parameter table.
use crate::{
    error, expression, media, persist, scene,
    script::{self, Reason},
    vars,
    vm::{self, edit, read, Core},
    Dialog, HandlerOrigin, Result, Tag,
};
use mlua::{Function, Lua, Table};
use std::sync::Arc;

pub(crate) fn dispatch(lua: &Lua, mut tag: Arc<Tag>) -> Result<()> {
    if read(lua, |c| c.depth >= 32) {
        return Err("tag recursion depth exceeded".into());
    }
    if tag.name.is_empty() {
        return Ok(());
    }
    let prior = edit(lua, |c| {
        let old = c.handler_origin;
        c.input.before_command(&tag.name);
        if tag.origin == HandlerOrigin::Tap || (tag.event && c.input.tap_handler(&tag)) {
            c.handler_origin = HandlerOrigin::Tap;
        } else if tag.origin == HandlerOrigin::Tween {
            c.handler_origin = HandlerOrigin::Tween;
        }
        c.depth += 1;
        old
    });
    let r = (|| {
        if tag.fields.values().any(|v| v.starts_with('$')) {
            let t = Arc::make_mut(&mut tag);
            edit(lua, |c| {
                for value in t.fields.values_mut() {
                    let raw = value.trim_start_matches('$');
                    let passes = value.len() - raw.len();
                    if passes == 0 {
                        continue;
                    }
                    if passes > 32 {
                        return Err("expression pass limit exceeded".to_string());
                    }
                    let mut expanded = raw.to_owned();
                    for _ in 0..passes {
                        expanded = c.game.vars.eval(&expanded)?;
                    }
                    *value = expanded;
                }
                Ok(())
            })?;
            if t.size() > 16 << 20 {
                return Err("expanded command exceeds budget".into());
            }
        }
        if tag.line >= 0 {
            if let Some(filters) = lua
                .named_registry_value::<Option<Table>>("selenis.filter")
                .map_err(error)?
            {
                let charset = read(lua, |c| c.filter_charset);
                let result = vm::with_charset(lua, charset, || -> mlua::Result<i32> {
                    let Some(filter) =
                        filters.get::<Option<Function>>(vm::encode(lua, &tag.name)?)?
                    else {
                        return Ok(0);
                    };
                    filter.call((vm::engine(lua)?, vm::params(lua, &tag.fields)?))
                });
                match result {
                    Ok(n) if n != 0 => return Ok(()),
                    Err(e) => vm::log(
                        lua,
                        1,
                        &format!("{}({}) TagFilter {}: {e}", tag.source, tag.line, tag.name),
                    ),
                    _ => {}
                }
            }
        }
        let charset = if tag.cp932 {
            selenis_content::EngineCharset::Cp932
        } else {
            selenis_content::EngineCharset::Utf8
        };
        vm::with_charset(lua, charset, || apply(lua, &tag))
    })();
    edit(lua, |c| {
        c.depth -= 1;
        c.handler_origin = prior;
    });
    r
}

pub(crate) fn event(lua: &Lua, t: Tag) -> Result<bool> {
    if read(lua, |c| c.game.scene.transition.is_some()) {
        edit(lua, |c| c.game.script.hold(vec![t]))?;
        return Ok(true);
    }
    dispatch_listener(lua, t, false)
}

fn dispatch_listener(lua: &Lua, t: Tag, restoring: bool) -> Result<bool> {
    if read(lua, |c| c.event_depth >= 32) {
        return Err("event recursion depth exceeded".into());
    }
    edit(lua, |c| c.event_depth += 1);
    let result = (|| {
        if let Some(filter) = lua
            .named_registry_value::<Option<Function>>("selenis.event")
            .map_err(error)?
        {
            let result = (|| -> mlua::Result<i32> {
                filter.call((
                    vm::engine(lua)?,
                    vm::encode(lua, &t.name)?,
                    vm::params(lua, &t.fields)?,
                ))
            })();
            match result {
                Ok(n) if n != 0 => return Ok(n == 2),
                Err(e) => vm::log(lua, 1, &format!("EventFilter {}: {e}", t.name)),
                _ => {}
            }
        }
        let dest = t.has("file") || t.has("label");
        let handler = t.field("handler");
        if dest {
            if !script::transfer(
                lua,
                t.field("file"),
                t.field("label"),
                t.flag("call", false),
                None,
            )? {
                vm::log(lua, 1, "event target not found");
                return Ok(true);
            }
        } else if !handler.is_empty() {
            edit(lua, |c| -> Result<()> {
                let s = &mut c.game.script;
                if !restoring
                    && s.active.file.is_empty()
                    && s.active.status == 0
                    && !s.calls.is_empty()
                {
                    return Ok(());
                }
                s.select(String::new(), 0, true)?;
                c.game.vars.locals.push(Default::default());
                Ok(())
            })?;
        }
        if !handler.is_empty() {
            let command = Tag {
                name: handler.into(),
                fields: t.fields.clone(),
                line: 0,
                event: true,
                origin: if t.name == "lytween" && !restoring && !dest {
                    HandlerOrigin::Tween
                } else {
                    HandlerOrigin::Script
                },
                ..Tag::default()
            };
            edit(lua, |c| c.game.script.active.enqueue(command))?;
        }
        Ok(false)
    })();
    edit(lua, |c| c.event_depth -= 1);
    result
}

fn save_intent(lua: &Lua, termination: bool) -> Result<()> {
    let (autosave, enabled) = read(lua, |c| {
        (
            c.game.autosave,
            c.saves.is_some() && !c.in_save && !c.restoring,
        )
    });
    if !enabled {
        return Ok(());
    }
    if autosave == 2 || (termination && autosave != 0) {
        persist::save(lua, Some("autosave.dat"))?;
    } else if termination {
        read(lua, persist::write_globals)?;
    }
    if termination {
        edit(lua, |c| {
            c.exit_save = Some(persist::ExitSave::captured(&c.game))
        });
    }
    Ok(())
}

fn begin_wait(lua: &Lua, t: &Tag) -> Result<()> {
    let click = edit(lua, |c| -> Result<bool> {
        let g = &mut c.game;
        let skip = g.script.skipping();
        let input = t.num("input", 0);
        if t.name == "wait" && input == 2 && skip {
            return Ok(false);
        }
        let reason = if t.name == "@" {
            g.scene.text_start(c.now, skip);
            Reason::None
        } else if t.has("se") {
            let id = t.field("se");
            let Some(track) = g.media.tracks.get(&format!("se:{id}")) else {
                return Ok(false);
            };
            if t.has("time") {
                let played = persist::elapsed(c.now, track.start).unwrap_or(0);
                Reason::Time(
                    c.now
                        .saturating_add(u64::from(t.ms("time")).saturating_sub(played)),
                )
            } else {
                Reason::Sound(id.to_owned())
            }
        } else if t.has("video") {
            Reason::Video(t.field("video").into())
        } else {
            match t.num("scenario", 0) {
                1 => {
                    g.scene.text_start(c.now, false);
                    Reason::Text(false)
                }
                2 => Reason::Text(true),
                _ => {
                    g.scene.text_start(c.now, skip);
                    Reason::Time(c.now.saturating_add(u64::from(t.ms("time"))))
                }
            }
        };
        let click = t.name == "@" || input == 1;
        let yields_to_menu = c.handler_origin == HandlerOrigin::Tween
            && t.name == "wait"
            && input == 0
            && t.field("time").trim() == "0"
            && !t.has("se")
            && !t.has("video")
            && t.num("scenario", 0) == 0
            && reason == Reason::Time(c.now)
            && g.script.active.file.is_empty()
            && g.script.calls.last().is_some_and(|owner| owner.status == 3);
        c.input
            .wait_started(yields_to_menu.then_some((c.number, c.now)));
        if c.handler_origin == HandlerOrigin::Tap
            && click
            && t.has("time")
            && reason == Reason::Time(c.now)
            && c.now != 0
        {
            c.input.tap_wait = Some(c.now);
        }
        // Non-interactive script timers can span several ticks between onLoad
        // and the script's first publication. Media and dialogue own their waits.
        if !click && input == 0 && !t.has("se") && !t.has("video") && t.has("time") {
            if let Reason::Time(until) = &reason {
                g.scene.defer_load_output(*until);
            }
        }
        g.script.active.wait(click, reason);
        c.input.hold = click && g.allow_auto;
        Ok(click)
    })?;
    if click {
        vm::notify(lua, "onClickWaitIn", None)?;
        if !read(lua, |c| c.game.script.skipping()) {
            save_intent(lua, false)?;
        }
    }
    Ok(())
}

fn mode(c: &mut Core, name: &str, enabled: bool) -> Result<()> {
    let g = &mut c.game;
    let value = match name {
        "automode" => &mut g.script.auto,
        "commandskip" => &mut g.script.skip,
        "controlskip" => &mut g.script.control_skip,
        _ => return Err("unsupported mode".into()),
    };
    if *value == enabled {
        return Ok(());
    }
    *value = enabled;
    g.vars.set(
        &format!("s.status.{name}"),
        i32::from(enabled).into(),
        false,
    )?;
    if name == "automode" && !enabled {
        g.script.cancel_auto_waits();
    }
    let event = format!("on{name}{}", if enabled { "in" } else { "out" });
    if let Some(t) = g.script.events.get(&event) {
        g.script
            .post_listener(t.clone(), g.scene.transition.is_some())?;
    }
    Ok(())
}
fn execute_mode(c: &mut Core, t: &Tag) -> Result<()> {
    match t.field("command") {
        "automode" => mode(c, "automode", t.flag("mode", true))?,
        "skip" => mode(c, "commandskip", t.flag("mode", !c.game.script.skip))?,
        "hide" if c.game.allow_hide => {
            let s = &mut c.game.script;
            if s.hidden_status.is_none() {
                s.hidden_status = Some(s.active.status);
                s.active.status = 5;
                c.game.scene.text.hidden = true;
                c.game.scene.invalidate();
                if let Some(t) = s.events.get("onhidein") {
                    s.deferred.push_back(t.clone());
                }
            }
        }
        "backlog" if c.game.allow_backlog => {
            let s = &mut c.game.script;
            if s.backlog_status.is_none() && !c.game.scene.text.history.is_empty() {
                s.backlog_status = Some(s.active.status);
                s.active.status = 6;
                c.game.scene.text.backlog = Some(0);
                c.game.scene.invalidate();
                if let Some(t) = s.events.get("onbacklogin") {
                    s.deferred.push_back(t.clone());
                }
            }
        }
        _ => {}
    }
    Ok(())
}
impl Dialog {
    /// The engine's byte budget is independent of a script's character count.
    pub const MAX_INPUT_BYTES: usize = 16 * 1024;
}

fn dialog(c: &mut Core, t: &Tag) -> Result<()> {
    if c.dialog.is_some() || c.restoring || c.game.scene.transition.is_some() {
        return Err("cannot open a nested modal".into());
    }
    let result = t.field("varname").to_owned();
    let field = t.field("textfield").to_owned();
    if [&result, &field]
        .iter()
        .any(|v| !v.is_empty() && !expression::name_ok(v))
    {
        return Err("invalid dialog target".into());
    }
    let max_chars = if let Some(raw) = t.fields.get("textfieldsize") {
        let n = raw.parse::<usize>().map_err(error)?;
        if n > 16384 || !t.has("textfield") {
            return Err("invalid textfieldsize".into());
        }
        n
    } else {
        0
    };
    let request = Dialog {
        title: t.field("title").into(),
        message: t.field("message").into(),
        buttons: if t.has("varname") {
            vec!["OK".into(), "Cancel".into()]
        } else {
            vec!["OK".into()]
        },
        initial: if t.has("message") {
            t.field("message").to_owned()
        } else {
            c.game
                .vars
                .peek(&field)
                .map(|v| v.text())
                .unwrap_or_default()
        },
        edit: t.has("textfield"),
        max_chars,
    };
    let limit = if max_chars == 0 { 16384 } else { max_chars };
    let ticket = c.next_id()?;
    let response = c.host.begin_dialog(ticket, &request)?;
    c.dialog = Some(vm::PendingDialog {
        ticket,
        old_status: c.game.script.active.status,
        result,
        field,
        limit,
    });
    c.game.script.active.status = 9;
    c.input.cancel();
    if let Some((button, text)) = response {
        finish_dialog(c, ticket, button, &text)?;
    }
    Ok(())
}
pub(crate) fn finish_dialog(c: &mut Core, ticket: u64, button: i32, text: &str) -> Result<()> {
    let dialog = c
        .dialog
        .as_ref()
        .filter(|d| d.ticket == ticket)
        .ok_or("stale dialog response")?;
    let text = if button == 0 { text } else { "" };
    if text.len() > Dialog::MAX_INPUT_BYTES || text.contains('\0') {
        return Err("invalid dialog text".into());
    }
    if button == 0 && !dialog.field.is_empty() {
        // Reject unrepresentable input before consuming the platform ticket.
        c.options.charset.encode(text).map_err(error)?;
    }
    let mut vars = c.game.vars.clone();
    if !dialog.result.is_empty() {
        vars.set(&dialog.result, i32::from(button == 0).into(), false)?;
    }
    if button == 0 && !dialog.field.is_empty() {
        vars.set(
            &dialog.field,
            text.chars().take(dialog.limit).collect::<String>().into(),
            false,
        )?;
    }
    c.game.vars = vars;
    c.game.script.active.status = dialog.old_status;
    c.dialog = None;
    c.host.cancel_dialog(ticket);
    c.input.cancel();
    Ok(())
}

fn apply(lua: &Lua, t: &Tag) -> Result<()> {
    if read(lua, |c| {
        c.dialog.is_some() || c.game.script.fullscreen.is_some()
    }) {
        return Err("modal owner has paused commands".into());
    }
    match t.name.as_str() {
        "lua" if t.loaded => {}
        "lua" => return Err("Lua blocks require load-time execution".into()),
        "if" | "elseif" | "loop" | "\x0bgoto" => script::conditional(lua, t)?,
        "call" | "jump" => {
            if !script::transfer(
                lua,
                t.field("file"),
                t.field("label"),
                t.name == "call",
                None,
            )? {
                vm::log(
                    lua,
                    1,
                    &format!(
                        "missing {} target {} {}",
                        t.name,
                        t.field("file"),
                        t.field("label")
                    ),
                );
            }
        }
        "return" => {
            edit(lua, |c| {
                if c.game.script.returning() {
                    c.game.vars.locals.pop();
                }
            });
        }
        "exit" => {
            save_intent(lua, true)?;
            edit(lua, |c| {
                c.game.script.quit = true;
                c.game.script.active.status = 15;
            });
        }
        "reset" => persist::reset(lua)?,
        "calllua" => {
            let called = vm::call(lua, t.field("function"), Some(&t.fields));
            if t.event && t.field("type") == "click" {
                edit(lua, |c| c.input.click_handled(t, called.is_ok()));
            }
            if let Err(reason) = called {
                if t.line < 0 || read(lua, |c| c.restoring) {
                    return Err(reason);
                }
                vm::log(
                    lua,
                    1,
                    &format!(
                        "{}({}) calllua {}: {reason}",
                        t.source,
                        t.line,
                        t.field("function")
                    ),
                );
            }
        }
        "var" => edit(lua, |c| vars::assign(c, t))?,
        "wait" | "@" => begin_wait(lua, t)?,
        "stop" => {
            edit(lua, |c| {
                let skip = c.game.script.skipping();
                c.game.scene.text_start(c.now, skip);
                c.game.script.active.status = 3;
                c.input.hold = false;
            });
            if !read(lua, |c| c.game.script.skipping()) {
                save_intent(lua, false)?;
            }
            // The save handler can change this setting. Read it only after
            // the save intent has returned, including for a stopped caller.
            edit(lua, |c| {
                if c.game.script.auto_stop_by_stop.unwrap_or(true) {
                    mode(c, "automode", false)?;
                }
                Ok::<_, String>(())
            })?;
        }
        "macroadd" | "macrodel" => {
            let file = t.field("file");
            edit(lua, |c| {
                let files = &mut c.game.script.macros;
                if t.name == "macrodel" {
                    files.retain(|s| s != file);
                } else if !files.iter().any(|s| s == file) {
                    files.push(file.into());
                }
            });
        }
        "lyshader" | "slider" | "lyc" | "lyprop" | "lydel" | "animedel" | "lyedit" | "lyrename"
        | "lyevent" | "anime" | "lytween" | "lytweendel" | "tweenset" | "/tweenset" | "flip"
        | "trans" | "chgmsg" | "/chgmsg" | "font" | "fontdefault" | "/font" | "fontinit"
        | "print" | "link" | "/link" | "linkreset" | "linkenable" | "linkdisable" | "ruby"
        | "/ruby" | "rt" | "rp" | "scetween" | "scein" | "sceout" | "indent" | "indentmodify"
        | "wordparts" | "prohibit" | "glyph" | "writebacklog" | "backlog" | "backloglayer"
        | "voice" | "/voice" => {
            let result = edit(lua, |c| {
                scene::command(c, t)?;
                if t.name == "voice" {
                    media::command(c, t)?;
                }
                persist::record(c, t);
                if matches!(
                    t.name.as_str(),
                    "lydel"
                        | "animedel"
                        | "lyc"
                        | "slider"
                        | "flip"
                        | "trans"
                        | "chgmsg"
                        | "lyrename"
                ) {
                    media::retire_layers(c)?;
                }
                Ok::<_, String>(())
            });
            if let Err(e) = result {
                if matches!(
                    t.name.as_str(),
                    "voice"
                        | "lyshader"
                        | "slider"
                        | "lyc"
                        | "lyedit"
                        | "anime"
                        | "ruby"
                        | "/ruby"
                        | "/font"
                        | "lyevent"
                ) {
                    vm::log(lua, 1, &format!("{}({}) {}: {e}", t.source, t.line, t.name));
                } else {
                    return Err(e);
                }
            }
        }
        "splay" | "sxfade" | "sstop" | "sfadein" | "sfadeout" | "sfade" | "span" | "seplay"
        | "sestop" | "sefade" | "sefadein" | "sefadeout" | "sepan" | "video"
        | "setonsoundfinish" | "delonsoundfinish" | "setonvideofinish" | "delonvideofinish" => {
            if let Err(e) = edit(lua, |c| media::command(c, t)) {
                vm::log(lua, 1, &format!("{}: {e}", t.name));
            }
        }
        "setonpush" | "delonpush" | "keyconfig" => edit(lua, |c| c.game.bindings.apply(t))?,
        "save" => {
            if t.field("file").is_empty() {
                read(lua, persist::write_globals)?;
            } else {
                persist::save(lua, Some(t.field("file")))?;
            }
        }
        "load" => persist::load_file(lua, t)?,
        "takess" => edit(lua, |c| {
            c.screenshot = c.host.screenshot()?.map(persist::Screenshot::new);
            Ok::<_, String>(())
        })?,
        "savess" => edit(lua, |c| persist::thumbnail(c, t))?,
        "file" => read(lua, |c| persist::file_command(c, t))?,
        "dialog" if read(lua, |c| c.game.script.debug_target.is_some()) => {}
        "dialog" => edit(lua, |c| dialog(c, t))?,
        "caption" => read(lua, |c| c.host.window_title(t.field("data")))?,
        "mouse" => edit(lua, |c| {
            if c.options.allow_script_pointer_warp && t.has("left") && t.has("top") {
                c.input.mouse = (t.num("left", 0) as f32, t.num("top", 0) as f32);
            }
        }),
        "debugprint" => vm::log(lua, t.num("level", 0), t.field("data")),
        "debug" => {}
        "skip" => edit(lua, |c| {
            c.game.script.allow_skip = t.flag("allow", true);
            c.game.script.skip_unread = t.flag("unread", c.game.script.skip_unread);
            if !c.game.script.allow_skip {
                mode(c, "commandskip", false)?;
                mode(c, "controlskip", false)?;
            }
            Ok::<_, String>(())
        })?,
        "automode" => edit(lua, |c| {
            if let Some(raw) = t.fields.get("syncse") {
                let names = raw.split(',').take(1025).map(str::to_owned).collect();
                c.game.script.set_auto_sync(names)?;
            }
            if t.has("stopbystop") {
                c.game.script.auto_stop_by_stop = Some(t.flag("stopbystop", true));
            }
            c.game.auto_stop_by_click = t.flag("stopbyclick", c.game.auto_stop_by_click);
            let allow = t.flag("allow", true);
            if !allow {
                mode(c, "automode", false)?;
                c.input.hold = false;
            }
            c.game.allow_auto = allow;
            Ok::<_, String>(())
        })?,
        "exec" => edit(lua, |c| execute_mode(c, t))?,
        "hide" => edit(lua, |c| c.game.allow_hide = t.flag("allow", true)),
        "rclick" => edit(lua, |c| c.game.allow_rclick = t.flag("allow", true)),
        "alreadyread" => edit(lua, |c| {
            if t.field("clear") == "1" {
                c.game.reads.clear();
            }
            c.game.script.tracking = t.flag("mode", true);
        }),
        "avoid" => edit(lua, |c| {
            if c.cover.is_some() {
                return Err("cannot reconfigure an active avoid view".into());
            }
            c.game.avoid.set(t)
        })?,
        "autosave" => edit(lua, |c| {
            if matches!(t.field("allow"), "0" | "1" | "2") {
                c.game.autosave = t.num("allow", 0);
            }
        }),
        "setonwindowbutton" | "delonwindowbutton" => edit(lua, |c| c.game.script.set_window(t))?,
        name if name.starts_with("seton") || name.starts_with("delon") => {
            edit(lua, |c| {
                let key = &name[3..];
                if name.starts_with("del") {
                    c.game.script.events.remove(key);
                } else {
                    let mut value = t.clone();
                    if t.has("label") && !t.has("file") {
                        value
                            .fields
                            .insert("file".into(), c.game.script.active.file.clone());
                    }
                    c.game.script.events.insert(key.into(), value);
                }
            });
        }
        _ => {
            let commands = lua
                .named_registry_value::<Table>("selenis.commands")
                .map_err(error)?;
            if let Some(f) = commands
                .raw_get::<Option<Function>>(t.name.as_str())
                .map_err(error)?
            {
                f.call::<()>((
                    vm::engine(lua).map_err(error)?,
                    vm::params(lua, &t.fields).map_err(error)?,
                ))
                .map_err(error)?;
            } else if !script::try_macro(lua, t)? {
                vm::log(
                    lua,
                    1,
                    &format!("{}({}) unsupported command {}", t.source, t.line, t.name),
                );
            }
        }
    }
    Ok(())
}

/// Clock-driven work continues while a modal owns input. Completed layer and
/// media events are delivered only at an execution boundary.
pub(crate) fn stage(lua: &Lua) -> Result<()> {
    let finished = edit(lua, |c| -> Result<bool> {
        let available = match c.preloads.front() {
            Some(path) if !c.host.prefetch_pending(path) => c.preloads.pop_front(),
            _ => None,
        };
        if let Some(path) = available {
            match scene::surface(c, path.clone()) {
                Ok(Some(_)) => {
                    c.pins.insert(path);
                }
                Ok(None) => c.host.log(1, &format!("preload missing: {path}")),
                Err(e) => c.host.log(1, &e),
            }
            c.host
                .prefetch_surface(c.preloads.front().map(String::as_str));
        }
        let callbacks = c.game.scene.advance(c.now)?;
        if c.game.script.deferred.len() + callbacks.len() > 4096 {
            return Err("deferred event limit exceeded".into());
        }
        c.game.script.deferred.extend(callbacks);
        let previous = c.game.scene.finish_transition(c.now, false);
        if let Some(status) = previous {
            c.game.script.active.status = status;
        }
        c.refresh_frame();
        Ok(previous.is_some())
    })?;
    if finished {
        resume_listeners(lua)?;
    }
    Ok(())
}

// Restoring the transition owns this batch. The filter sees newest first.
// Installing separate nested call frames lets handlers run oldest first.
// A false result consumes a raw key only, never the rest of a layer batch.
fn resume_listeners(lua: &Lua) -> Result<()> {
    let count = read(lua, |c| c.game.script.held_events.len());
    for _ in 0..count {
        let next = edit(lua, |c| {
            if c.game.scene.transition.is_some()
                || c.dialog.is_some()
                || c.game.script.fullscreen.is_some()
            {
                return None;
            }
            c.game.script.held_events.pop()
        });
        let Some(event) = next else { break };
        dispatch_listener(lua, event, true)?;
    }
    Ok(())
}

pub(crate) fn replay(lua: &Lua) -> Result<()> {
    let count = read(lua, |c| c.game.script.deferred.len());
    for _ in 0..count {
        if read(lua, |c| {
            c.dialog.is_some()
                || c.game.scene.transition.is_some()
                || c.game.script.fullscreen.is_some()
        }) {
            break;
        }
        let Some(mut t) = edit(lua, |c| c.game.script.deferred.pop_front()) else {
            break;
        };
        if t.name == "lytween" && t.flag("sync", false) {
            // Old supplements could queue both a sync and a delete/event.
            continue;
        }
        if t.name == "lytween" && t.flag("delete", false) {
            edit(lua, |c| {
                c.game.scene.remove(t.field("id"))?;
                let mut deletion = t.clone();
                deletion.name = "lydel".into();
                persist::record(c, &deletion);
                media::retire_layers(c)
            })?;
            continue;
        }
        if t.name == "lytween" && t.has("function") && !t.has("handler") {
            t.fields.insert("handler".into(), "calllua".into());
        }
        if !event(lua, t)? {
            break;
        }
    }
    Ok(())
}

/// Rev3294 checks Auto and command skip before the raw key banks. The
/// edge that starts a mode in a layer callback cannot also cancel it.
pub(crate) fn stop_playback_mode(lua: &Lua, (auto, skip): (bool, bool)) -> Result<bool> {
    if !auto && !skip {
        return Ok(false);
    }
    edit(lua, |c| {
        let g = &c.game;
        if c.dialog.is_some() || g.script.fullscreen.is_some() {
            return Ok(false);
        }
        let auto_exit = if g.auto_stop_by_click { 10 } else { 11 };
        if auto && g.script.auto && c.input.role(&g.bindings, auto_exit) {
            mode(c, "automode", false)?;
        } else if skip && g.script.skip && c.input.role(&g.bindings, 13) {
            mode(c, "commandskip", false)?;
        } else {
            return Ok(false);
        }
        Ok(true)
    })
}

/// Return false when a modal or transition owns the input edge.
pub(crate) fn advance(lua: &Lua) -> Result<bool> {
    let mut released_status = None;
    let mut finished_transition = false;
    let keep_running = edit(lua, |c| -> Result<bool> {
        let control = c.game.script.allow_skip
            && c.game
                .bindings
                .roles
                .get(&14)
                .is_some_and(|codes| codes.iter().any(|&key| c.input.query(key, "isDown")));
        mode(c, "controlskip", control)?;
        let role = |k| c.input.role(&c.game.bindings, k);
        let decision = !c.input.consumed && role(0);
        if c.dialog.is_some() || c.game.script.fullscreen.is_some() {
            return Ok(false);
        }
        let scene = &mut c.game.scene;
        let s = &mut c.game.script;
        let skip = s.skipping();
        if scene.transition.is_some() {
            if s.active.status == 2 && (decision || skip) {
                if let Some(previous) = scene.finish_transition(c.now, true) {
                    s.active.status = previous;
                    finished_transition = true;
                }
            }
            return Ok(false);
        }
        if s.active.status == 5 && s.hidden_status.is_some() {
            if role(4) {
                s.active.status = s.hidden_status.take().unwrap_or(0);
                scene.text.hidden = false;
                scene.invalidate();
                if let Some(t) = s.events.get("onhideout") {
                    s.deferred.push_back(t.clone());
                }
            }
            return Ok(false);
        }
        if s.active.status == 6 && s.backlog_status.is_some() {
            if role(6) {
                s.active.status = s.backlog_status.take().unwrap_or(0);
                scene.text.backlog = None;
                scene.invalidate();
                if let Some(t) = s.events.get("onbacklogout") {
                    s.deferred.push_back(t.clone());
                }
            } else if let Some(page) = scene.text.backlog {
                let limit = scene.text.history.len().saturating_sub(1);
                scene.text.backlog = Some(if role(7) {
                    page.saturating_add(1).min(limit)
                } else if role(8) {
                    page.saturating_sub(1)
                } else {
                    page
                });
                scene.invalidate();
            }
            return Ok(false);
        }
        if !matches!(s.active.status, 1 | 3 | 4) {
            return Ok(true);
        }
        if s.active.status == 1 && (decision || skip) {
            if scene.text.waiting(false) {
                scene.text_finish();
                c.game.vars.set("s.clickskip", 1.into(), false)?;
                return Ok(false);
            }
            if s.active.reason != Reason::None {
                c.game.vars.set("s.clickskip", 1.into(), false)?;
            }
            released_status = Some(s.active.status);
            s.active.status = 0;
            c.input.hold = false;
            return Ok(true);
        }
        if s.auto
            && s.active.status == 1
            && s.active.reason == Reason::None
            && !scene.text.waiting(false)
        {
            let duration = c.game.vars.int("s.automodewait", 1000).max(0) as u64;
            s.active.reason = Reason::Auto(c.now.saturating_add(duration));
        }
        let release = match &s.active.reason {
            Reason::Time(n) => c.now > *n,
            Reason::Auto(n) => {
                s.auto && c.now > *n
                    // Rev3294 blocks only on a named, non-looping SE (status 1).
                    // A loop (status 2) or an unconfigured list cannot hold AUTO.
                    && s.auto_sync_se.as_ref().is_none_or(|names| {
                        names.is_empty() || !c.game.media.tracks.iter().any(|(key, track)| {
                            !track.looping && key.strip_prefix("se:").is_some_and(|id| {
                                names.iter().any(|name| name == id)
                            })
                        })
                    })
            }
            Reason::Sound(id) => !c.game.media.tracks.contains_key(&format!("se:{id}")),
            Reason::Video(id) => scene
                .next_video(id)
                .and_then(|key| c.game.media.tracks.get(key))
                .is_none_or(|t| t.layer_eof),
            Reason::Text(clear) => !scene.text.waiting(*clear),
            Reason::Tween(id) => !scene.sync_pending(id, c.now)?,
            Reason::None => false,
        };
        if release {
            released_status = Some(s.active.status);
            s.active.status = 0;
            c.input.hold = false;
        }
        Ok(true)
    })?;
    if finished_transition {
        resume_listeners(lua)?;
    }
    // Only an actual release owns WaitOut. A temporary listener, dialog
    // or transition can hide a waiting caret without consuming its timer.
    // The callback sees status 0 and the old reason, and may set a new status.
    if let Some(previous) = released_status {
        let notified = if previous == 1 {
            vm::notify(lua, "onClickWaitOut", None)
        } else {
            Ok(())
        };
        edit(lua, |c| c.game.script.active.reason = Reason::None);
        notified?;
    }
    Ok(keep_running)
}
