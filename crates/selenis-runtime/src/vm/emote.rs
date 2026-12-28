// SPDX-License-Identifier: GPL-3.0-or-later
//! Actor handles are capabilities for one runtime. They never use a mutable
//! layer name as identity. Replacing NEXT does not invalidate CURRENT.
use super::*;
use crate::scene::{canonical, Layer};
use mlua::{
    Error as LuaError, MetaMethod, MultiValue, Result as LuaResult, UserData, UserDataMethods,
};

use std::sync::{atomic::AtomicU32, Weak};

/// Host-owned storage for one writable Lua float reference. Keeping a Lua
/// userdata alive does not keep its target alive. No process pointers are saved.
#[derive(Clone)]
pub struct EmoteFloat(Arc<AtomicU32>);
impl EmoteFloat {
    pub fn get(&self) -> f32 {
        f32::from_bits(self.0.load(Ordering::Relaxed))
    }
}
struct Output(Weak<AtomicU32>);
impl UserData for Output {}
#[derive(Default)]
struct FloatBindings(Vec<Weak<AtomicU32>>);

impl Runtime {
    /// Install one named, host-owned float reference without replacing game
    /// globals. Drop the returned owner (and all clones) to expire the reference.
    pub fn bind_emote_float(&mut self, name: &str, initial: f32) -> Result<EmoteFloat> {
        if name.is_empty()
            || name.len() > 128
            || !initial.is_finite()
            || !name
                .bytes()
                .enumerate()
                .all(|(i, b)| b == b'_' || b.is_ascii_alphabetic() || (i > 0 && b.is_ascii_digit()))
        {
            return Err("invalid E-mote output binding".into());
        }
        let lua = &self.lua;
        let globals = lua.globals();
        if !matches!(globals.raw_get::<Value>(name).map_err(error)?, Value::Nil) {
            return Err("E-mote output would replace a global".into());
        }
        if lua.app_data_ref::<FloatBindings>().is_none() {
            lua.set_app_data(FloatBindings::default());
        }
        let owner = Arc::new(AtomicU32::new(initial.to_bits()));
        let weak = Arc::downgrade(&owner);
        let value = lua.create_userdata(Output(weak.clone())).map_err(error)?;
        {
            let mut outputs = lua
                .app_data_mut::<FloatBindings>()
                .ok_or("missing E-mote output registry")?;
            outputs.0.retain(|w| w.strong_count() != 0);
            if outputs.0.len() >= 4096 {
                return Err("too many E-mote output bindings".into());
            }
            outputs.0.push(weak);
        }
        globals.raw_set(name, value).map_err(error)?;
        Ok(EmoteFloat(owner))
    }
}

// Lua snapshots preserve userdata identity but cannot restore external values.
pub(crate) struct FloatCheckpoint(Vec<(Weak<AtomicU32>, u32)>);
impl FloatCheckpoint {
    pub(crate) fn capture(lua: &Lua) -> Self {
        let mut items = Vec::new();
        if let Some(bindings) = lua.app_data_ref::<FloatBindings>() {
            for out in &bindings.0 {
                if let Some(v) = out.upgrade() {
                    items.push((out.clone(), v.load(Ordering::Relaxed)));
                }
            }
        }
        Self(items)
    }
    pub(crate) fn restore(self) {
        for (cell, value) in self.0 {
            if let Some(v) = cell.upgrade() {
                v.store(value, Ordering::Relaxed);
            }
        }
    }
}

fn output_slot(value: Value) -> LuaResult<Arc<AtomicU32>> {
    let Value::UserData(cell) = value else {
        return Err(LuaError::runtime(
            "expected writable E-mote float reference",
        ));
    };
    let weak = cell.borrow::<Output>()?.0.clone();
    weak.upgrade()
        .ok_or_else(|| LuaError::runtime("expired E-mote float reference"))
}

struct PairOutput(Arc<AtomicU32>, Arc<AtomicU32>);
impl PairOutput {
    fn take(method: &str, values: &mut MultiValue) -> LuaResult<Option<Self>> {
        let prefix = match method {
            "getCoord" => 0,
            "getOuterForce" => 1,
            _ => return Ok(None),
        };
        if values.len() == prefix {
            return Ok(None);
        }
        if values.len() != prefix + 2 {
            return Err(LuaError::runtime("expected two E-mote output parameters"));
        }
        let y = output_slot(values.pop_back().unwrap())?;
        let x = output_slot(values.pop_back().unwrap())?;
        Ok(Some(Self(x, y)))
    }
    fn publish(self, values: &[Arg]) -> LuaResult<MultiValue> {
        let [Arg::Number(x), Arg::Number(y)] = values else {
            return Err(LuaError::runtime("invalid E-mote pair result"));
        };
        let (x, y) = (*x as f32, *y as f32);
        if !x.is_finite() || !y.is_finite() {
            return Err(LuaError::runtime("non-finite E-mote output"));
        }
        // Both destinations and both results have passed validation. The
        // official write order is X then Y, including when they alias.
        self.0.store(x.to_bits(), Ordering::Relaxed);
        self.1.store(y.to_bits(), Ordering::Relaxed);
        Ok(MultiValue::new())
    }
}

struct OwnedPlayer {
    id: u64,
    host: Arc<dyn Host>,
}
impl Drop for OwnedPlayer {
    fn drop(&mut self) {
        self.host.drop_emote(self.id);
    }
}
struct Player(u64, Option<Arc<OwnedPlayer>>);

// A Lua checkpoint preserves the userdata, not the provider state behind it.
// Scene actors have their own staged IDs. Detached players need a journal
// only for the duration of a named load, memory restore or reset.
struct RefEdit {
    player: AnyUserData,
    retired: Option<Arc<OwnedPlayer>>,
    delta: i64,
    pose: Option<Vec<u8>>,
}
struct RefEdits {
    serial: u64,
    remaining: usize,
    rows: BTreeMap<u64, RefEdit>,
}

pub(crate) fn begin_refs(lua: &Lua, serial: u64) {
    lua.set_app_data(RefEdits {
        serial,
        remaining: crate::persist::MAX_BOW,
        rows: BTreeMap::new(),
    });
}

impl RefEdits {
    fn entry(&mut self, id: u64, player: &AnyUserData) -> &mut RefEdit {
        self.rows.entry(id).or_insert_with(|| RefEdit {
            player: player.clone(),
            retired: None,
            delta: 0,
            pose: None,
        })
    }

    fn before_write(&mut self, id: u64, player: &AnyUserData, host: &dyn Host) -> LuaResult<()> {
        if id > self.serial || self.rows.get(&id).is_some_and(|row| row.pose.is_some()) {
            return Ok(());
        }
        let state = host.checkpoint_emote(id).map_err(LuaError::runtime)?;
        self.remaining = self
            .remaining
            .checked_sub(state.len())
            .ok_or_else(|| LuaError::runtime("E-mote rollback budget exceeded"))?;
        self.entry(id, player).pose = Some(state);
        Ok(())
    }
}

impl RefEdit {
    fn undo(self, created: bool) -> LuaResult<()> {
        let mut player = self.player.borrow_mut::<Player>()?;
        if created {
            // Never leave a rejected callback's clone alive until Lua happens to run GC.
            player.1.take();
            return Ok(());
        }
        if let Some(owned) = self.retired {
            player.1 = Some(owned);
        }
        let owner = player
            .1
            .as_ref()
            .ok_or_else(|| LuaError::runtime("lost E-mote clone owner"))?;
        let inverse = if self.delta < 0 { "addRef" } else { "release" };
        let refs = (0..self.delta.unsigned_abs()).try_for_each(|_| {
            owner
                .host
                .emote_call(owner.id, inverse, &[])
                .map(|_| ())
                .map_err(LuaError::runtime)
        });
        let pose = self.pose.map_or(Ok(()), |bytes| {
            owner
                .host
                .rollback_emote(owner.id, &bytes)
                .map_err(LuaError::runtime)
        });
        refs.and(pose)
    }
}

pub(crate) fn finish_refs(lua: &Lua, commit: bool) -> LuaResult<()> {
    let Some(changes) = lua.remove_app_data::<RefEdits>() else {
        return Ok(());
    };
    let mut result = Ok(());
    if !commit {
        for (id, change) in changes.rows.into_iter().rev() {
            // A failed provider must not prevent restoration of the other clones.
            result = result.and(change.undo(id > changes.serial));
        }
    }
    result
}

fn writes_pose(method: &str) -> bool {
    !matches!(method, "addRef" | "release" | "refCount" | "render")
        && !method.starts_with("get")
        && !method.starts_with("is")
        && !method.starts_with("count")
}

impl Player {
    fn active(&self, lua: &Lua) -> LuaResult<u64> {
        // A named load can still display the outgoing pose until its
        // crossfade ends. Only the new owner has a live animation clock.
        if self.1.is_none() && !read(lua, |c| c.actor_clock.contains_key(&self.0)) {
            Err(LuaError::runtime("retired E-mote player"))
        } else {
            Ok(self.0)
        }
    }
}
impl UserData for Player {
    fn add_methods<M: UserDataMethods<Self>>(m: &mut M) {
        m.add_meta_method(MetaMethod::ToString, |_, _, (): ()| Ok("E-mote Player"));
        m.add_meta_method(MetaMethod::Index, |lua, _, method: String| {
            if method.len() > 128
                || !method
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'_')
            {
                return Err(LuaError::runtime("invalid E-mote method name"));
            }
            lua.create_function(
                move |lua, (receiver, mut values): (AnyUserData, MultiValue)| {
                    let (id, detached) = {
                        let player = receiver.borrow::<Player>()?;
                        (player.active(lua)?, player.1.is_some())
                    };
                    let pair = PairOutput::take(&method, &mut values)?;
                    let mut args = Vec::with_capacity(values.len());
                    for value in &values {
                        args.push(match value {
                            Value::Nil => Arg::Nil,
                            Value::Boolean(v) => Arg::Bool(*v),
                            Value::String(s) => Arg::String(decode(lua, s)),
                            Value::Integer(n) => Arg::Number(*n as f64),
                            Value::Number(n) if n.is_finite() => Arg::Number(*n),
                            Value::UserData(u) => Arg::Actor(u.borrow::<Player>()?.active(lua)?),
                            _ => {
                                return Err(LuaError::runtime(format!(
                                    "unsupported E-mote argument for {method}"
                                )))
                            }
                        });
                    }
                    match (method.as_str(), args.as_slice()) {
                        ("assignState", [Arg::Nil]) => return Ok(MultiValue::new()),
                        ("assignState", [Arg::Actor(_)]) => {}
                        ("assignState", _) => {
                            return Err(LuaError::runtime("assignState expects a player or nil"))
                        }
                        ("render" | "addRef" | "release" | "refCount", [..])
                            if !args.is_empty() =>
                        {
                            return Err(LuaError::runtime(format!("{method} expects no arguments")))
                        }
                        _ => {}
                    }
                    if method == "clone" {
                        if !args.is_empty() {
                            return Err(LuaError::runtime("clone expects no arguments"));
                        }
                        let target = edit(lua, |c| c.next_id()).map_err(LuaError::runtime)?;
                        let host = read(lua, |c| c.host.clone());
                        host.emote_call(id, "clone", &[Arg::Actor(target)])
                            .map_err(LuaError::runtime)?;
                        let owned = Arc::new(OwnedPlayer { id: target, host });
                        let proxy = lua.create_userdata(Player(target, Some(owned)))?;
                        if let Some(mut changes) = lua.app_data_mut::<RefEdits>() {
                            changes.entry(target, &proxy);
                        }
                        return Ok(MultiValue::from_vec(vec![Value::UserData(proxy)]));
                    }
                    if detached && writes_pose(&method) {
                        if let Some(mut changes) = lua.app_data_mut::<RefEdits>() {
                            let owner = receiver.borrow::<Player>()?;
                            let actor = owner
                                .1
                                .as_ref()
                                .ok_or_else(|| LuaError::runtime("retired E-mote player"))?;
                            changes.before_write(id, &receiver, &*actor.host)?;
                        }
                    }
                    let result = read(lua, |c| c.host.emote_call(id, &method, &args))
                        .map_err(LuaError::runtime)?;
                    if let Some(pair) = pair {
                        return pair.publish(&result);
                    }
                    if detached && matches!(method.as_str(), "release" | "addRef") {
                        let zero = method == "release"
                            && matches!(result.as_slice(),[Arg::Number(n)] if *n == 0.);
                        let retired = if zero {
                            receiver.borrow_mut::<Player>()?.1.take()
                        } else {
                            None
                        };
                        if let Some(mut changes) = lua.app_data_mut::<RefEdits>() {
                            if id > changes.serial {
                                if zero {
                                    changes.rows.remove(&id);
                                }
                            } else {
                                let row = changes.entry(id, &receiver);
                                row.delta += if method == "release" { -1 } else { 1 };
                                row.retired = retired;
                            }
                        }
                    }
                    let mut out = MultiValue::new();
                    for field in result {
                        out.push_back(match field {
                            Arg::Nil => Value::Nil,
                            Arg::Bool(v) => Value::Boolean(v),
                            Arg::Number(v) => Value::Number(v),
                            Arg::String(s) => Value::String(encode(lua, &s)?),
                            Arg::Actor(n) => Value::UserData(lua.create_userdata(Player(n, None))?),
                        });
                    }
                    Ok(out)
                },
            )
        });
    }
}

pub(super) fn layer(lua: &Lua, t: &Table, create: bool) -> LuaResult<Option<AnyUserData>> {
    let Some(id) = t.raw_get::<Option<mlua::String>>("id")? else {
        return Ok(None);
    };
    let id = canonical(&decode(lua, &id)).map_err(LuaError::runtime)?;
    if !create {
        let next = matches!(t.raw_get::<Value>("next")?, Value::Boolean(true));
        return read(lua, |c| c.game.scene.actor(&id, next))
            .map(|n| lua.create_userdata(Player(n, None)))
            .transpose();
    }
    let mut files = Vec::new();
    let ordered = t.raw_get::<Table>("files")?;
    for entry in ordered.pairs::<Value, Value>() {
        let (_, v) = entry?;
        let Value::String(s) = v else { continue };
        if files.len() >= 32 {
            return Err(LuaError::runtime("E-mote archive limit exceeded"));
        }
        let path = decode(lua, &s);
        let Some(path) = read(lua, |c| c.resolve(&path)).map_err(LuaError::runtime)? else {
            return Ok(None);
        };
        files.push(path);
    }
    if files.is_empty() {
        return Err(LuaError::runtime("E-mote requires a model"));
    }
    let (sw, sh) = read(lua, |c| (c.options.width, c.options.height));
    let width = t
        .raw_get::<Option<u32>>("width")?
        .filter(|&x| x > 0)
        .unwrap_or(sw);
    let height = t
        .raw_get::<Option<u32>>("height")?
        .filter(|&x| x > 0)
        .unwrap_or(sh);
    if width > 8192 || height > 8192 {
        return Err(LuaError::runtime("E-mote canvas too large"));
    }
    let progress = !matches!(t.raw_get::<Value>("progress")?, Value::Boolean(false));
    let serial = edit(lua, |c| c.next_id()).map_err(LuaError::runtime)?;
    let request = Emote {
        id: serial,
        files,
        width,
        height,
        progress,
    };
    let userdata = lua.create_userdata(Player(serial, None))?;
    let result = edit(lua, |c| {
        if c.game.actors.len() >= 256 {
            return Err("E-mote player budget exceeded".into());
        }
        c.host.create_emote(&request)?;
        let layer = Layer::new(Source::Emote(serial), width, height);
        if let Err(e) = c.game.scene.insert(id.clone(), layer) {
            c.host.drop_emote(serial);
            return Err(e);
        }
        crate::persist::erase_stage(&mut c.game, &id);
        c.actor_clock.insert(serial, 0);
        c.game.actors.insert(serial, request);
        Ok(())
    });
    if let Err(e) = result {
        log(lua, 1, &format!("createEmoteLayer: {e}"));
        return Ok(None);
    }
    Ok(Some(userdata))
}

pub(super) fn display(lua: &Lua) -> Result<()> {
    edit(lua, |c| {
        if c.game.actors.is_empty() {
            return Ok(());
        }
        let alive = c.game.scene.live_actors();
        c.game.actors.retain(|id, _| {
            if alive.contains(id) || c.load_actors.contains(id) {
                return true;
            }
            c.host.drop_emote(*id);
            c.actor_clock.remove(id);
            false
        });
        for id in c.game.scene.progress_ids() {
            if !c.game.actors.get(id).is_some_and(|m| m.progress) {
                continue;
            }
            let clock = c.actor_clock.entry(*id).or_insert(0);
            let now = c.now as u32;
            let ms = if *clock == 0 {
                0
            } else {
                now.wrapping_sub(*clock).min(1000)
            };
            let step = ms as f32 * 0.06f32;
            c.host
                .emote_call(*id, "progress", &[Arg::Number(step as f64)])?;
            *clock = now;
        }
        Ok(())
    })
}
