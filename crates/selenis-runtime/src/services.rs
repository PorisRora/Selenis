// SPDX-License-Identifier: GPL-3.0-or-later
//! Script services are scoped to the mounted resources and isolated save store.
//! No process execution, shell, real cwd, native Lua loaders or host OS library.
use crate::vm::{decode, encode, read};
use chrono::{Datelike, FixedOffset, Local, TimeZone, Timelike, Utc};
use mlua::{
    AnyUserData, Error, IntoLuaMulti, Lua, MultiValue, Result, Table, UserData, UserDataMethods,
    Value,
};
use selenis_content::{PlutoGraph, PlutoValue, SaveFile, SaveFileMode};
use std::{collections::HashMap, sync::Arc};

pub(crate) fn save_path(path: &str) -> &str {
    path.strip_prefix("save/")
        .or_else(|| path.strip_prefix("save\\"))
        .unwrap_or(path)
}

pub(crate) fn graph(root: Value, perms: Option<&Table>) -> Result<PlutoGraph> {
    let mut queue = Vec::new();
    let mut seen = HashMap::new();
    let mut output = PlutoGraph::default();
    let mut count = 0;
    let mut string_budget = selenis_content::PLUTO_STRING_BUDGET;
    let mut intern = |v: Value, queue: &mut Vec<Table>| -> Result<PlutoValue> {
        if let Some(perms) = perms {
            if !matches!(v, Value::Nil) {
                let id = perms.raw_get::<Value>(v.clone())?;
                if !id.is_nil() {
                    return Ok(PlutoValue::Permanent(Box::new(scalar(
                        id,
                        &mut string_budget,
                    )?)));
                }
            }
        }
        if let Value::Table(t) = v {
            let key = t.to_pointer() as usize;
            if let Some(&idx) = seen.get(&key) {
                return Ok(PlutoValue::Table(idx));
            }
            let idx = queue.len();
            if idx >= 16384 {
                return Err(Error::runtime("Pluto table count exceeded"));
            }
            seen.insert(key, idx);
            queue.push(t);
            Ok(PlutoValue::Table(idx))
        } else {
            scalar(v, &mut string_budget)
        }
    };
    output.root = intern(root, &mut queue)?;
    while output.tables.len() < queue.len() {
        let table = queue[output.tables.len()].clone();
        let mut entries = Vec::new();
        // Keep lua_next order and the same key-before-value identity assignment.
        table.for_each::<Value, Value>(|k, v| {
            count += 1;
            if count > 65536 {
                return Err(Error::runtime("Pluto entry count exceeded"));
            }
            entries.push((intern(k, &mut queue)?, intern(v, &mut queue)?));
            Ok(())
        })?;
        output.tables.push(entries);
    }
    Ok(output)
}
fn scalar(v: Value, string_budget: &mut usize) -> Result<PlutoValue> {
    Ok(match v {
        Value::Nil => PlutoValue::Nil,
        Value::Boolean(b) => PlutoValue::Bool(b),
        Value::Integer(n) => PlutoValue::Number(n as f64),
        Value::Number(n) if n.is_finite() => PlutoValue::Number(n),
        Value::String(s) if s.as_bytes().len() <= 1 << 20 => {
            *string_budget = string_budget
                .checked_sub(s.as_bytes().len())
                .ok_or_else(|| Error::runtime("Pluto string budget exceeded"))?;
            PlutoValue::String(s.as_bytes().to_vec())
        }
        _ => {
            return Err(Error::runtime(
                "unsupported Pluto scalar or unmapped permanent",
            ))
        }
    })
}
pub(crate) fn restore_graph(lua: &Lua, graph: PlutoGraph, perms: Option<&Table>) -> Result<Value> {
    let tables = graph
        .tables
        .iter()
        .map(|_| lua.create_table())
        .collect::<Result<Vec<_>>>()?;
    fn materialize(
        lua: &Lua,
        v: PlutoValue,
        tables: &[Table],
        perms: Option<&Table>,
    ) -> Result<Value> {
        Ok(match v {
            PlutoValue::Nil => Value::Nil,
            PlutoValue::Bool(v) => Value::Boolean(v),
            PlutoValue::Number(n) => Value::Number(n),
            PlutoValue::String(s) => Value::String(lua.create_string(s)?),
            PlutoValue::Table(id) => Value::Table(
                tables
                    .get(id)
                    .ok_or_else(|| Error::runtime("invalid table id"))?
                    .clone(),
            ),
            PlutoValue::Permanent(p) => {
                let key = materialize(lua, *p, tables, None)?;
                let v = perms
                    .ok_or_else(|| Error::runtime("missing permanents"))?
                    .raw_get::<Value>(key)?;
                if v.is_nil() {
                    return Err(Error::runtime("unresolved Pluto permanent"));
                }
                v
            }
        })
    }
    for (table, entries) in tables.iter().zip(graph.tables) {
        for (k, v) in entries {
            table.raw_set(
                materialize(lua, k, &tables, perms)?,
                materialize(lua, v, &tables, perms)?,
            )?;
        }
    }
    materialize(lua, graph.root, &tables, perms)
}

// A weak registry also covers a file reachable only through a lines()
// iterator, whose Rust capture is deliberately opaque to the Lua walker.
const OPEN: &str = "selenis.open_files";

pub(crate) struct FileCheckpoint(Vec<(AnyUserData, FileData, usize)>);
impl FileCheckpoint {
    pub(crate) fn capture(lua: &Lua) -> Result<Self> {
        let files = lua.named_registry_value::<Table>(OPEN)?;
        let mut saved = Vec::new();
        files.for_each::<AnyUserData, AnyUserData>(|handle, _| {
            let file = match handle.borrow::<File>() {
                Ok(file) => file,
                Err(Error::UserDataDestructed) => return Ok(()),
                Err(e) => return Err(e),
            };
            if let Some(data) = &file.data {
                if saved.len() >= 4096 {
                    return Err(Error::runtime("too many open files for load"));
                }
                saved.push((handle.clone(), data.clone(), file.position));
            }
            Ok(())
        })?;
        Ok(Self(saved))
    }
    pub(crate) fn restore(self) -> Result<()> {
        for (handle, data, position) in self.0 {
            let mut file = handle.borrow_mut::<File>()?;
            file.data = Some(data);
            file.position = position;
        }
        Ok(())
    }
}

#[derive(Clone)]
enum FileData {
    Asset(Arc<Vec<u8>>),
    Save(SaveFile),
}
impl FileData {
    fn bytes(&self) -> Result<Arc<Vec<u8>>> {
        match self {
            Self::Asset(bytes) => Ok(bytes.clone()),
            Self::Save(file) => file.bytes().map_err(Error::external),
        }
    }
}

struct File {
    data: Option<FileData>,
    position: usize,
    readable: bool,
    writable: bool,
}
const FILE_MAX: usize = 64 << 20;
impl File {
    fn open(lua: &Lua, path: String, mode: &str) -> Result<Option<Self>> {
        let mode = mode.replace('b', "");
        let access = match mode.as_str() {
            "r" => SaveFileMode::Read,
            "r+" => SaveFileMode::Update,
            "a" | "a+" => SaveFileMode::Append,
            "w" | "w+" => SaveFileMode::Truncate,
            _ => return Err(Error::runtime("unsupported file mode")),
        };
        let readable = mode.contains('+') || mode.starts_with('r');
        let writable = access != SaveFileMode::Read;
        let data = read(lua, |c| -> Result<_> {
            let Some(key) = c.resolve(&path).map_err(Error::runtime)? else {
                return Ok(None);
            };
            if writable && c.restoring {
                return Err(Error::runtime("file mutation during slot restore"));
            }
            if let Some(store) = &c.saves {
                let name = c.save_key(&path).map_err(Error::runtime)?;
                if let Some(file) = store.open_file(&name, access).map_err(Error::external)? {
                    return Ok(Some(FileData::Save(file)));
                }
            } else if writable {
                return Err(Error::runtime("save storage unavailable"));
            }
            if writable {
                return Ok(None);
            }
            let bytes = c.assets.read(&key).map_err(Error::external)?;
            Ok(bytes.map(|bytes| FileData::Asset(Arc::new(bytes))))
        })?;
        let Some(data) = data else {
            return Ok(None);
        };
        // Only write-only append starts at EOF. Update mode reads from the
        // beginning, and SaveFile locates the current EOF for every append.
        let position = if mode == "a" { data.bytes()?.len() } else { 0 };
        Ok(Some(Self {
            data: Some(data),
            position,
            readable,
            writable,
        }))
    }
    fn check(&self) -> Result<&FileData> {
        self.data
            .as_ref()
            .ok_or_else(|| Error::runtime("file is closed"))
    }
    fn flush(&mut self, lua: &Lua) -> Result<()> {
        if let FileData::Save(file) = self.check()? {
            if read(lua, |c| c.restoring) {
                if file.is_dirty().map_err(Error::external)? {
                    return Err(Error::runtime("cannot write while loading a slot"));
                }
                return Ok(());
            }
            file.flush().map_err(Error::external)?;
        }
        Ok(())
    }
    fn close(&mut self, lua: &Lua) -> Result<bool> {
        self.flush(lua)?;
        self.data = None;
        Ok(true)
    }
    fn read(&mut self, lua: &Lua, mut arguments: MultiValue) -> Result<MultiValue> {
        let bytes = self.check()?.bytes()?;
        if !self.readable {
            return Err(Error::runtime("file not open for reading"));
        }
        if arguments.is_empty() {
            arguments.push_back(Value::String(lua.create_string("*l")?));
        }
        let mut result = MultiValue::new();
        for arg in arguments {
            let rest = bytes.get(self.position..).unwrap_or_default();
            let (value, count) = if let Some(n) = arg
                .as_number()
                .or_else(|| arg.as_integer().map(|x| x as f64))
            {
                if !(0.0..=FILE_MAX as f64).contains(&n) {
                    return Err(Error::runtime("read length out of range"));
                }
                let count = (n as usize).min(rest.len());
                (
                    if rest.is_empty() {
                        Value::Nil
                    } else {
                        Value::String(lua.create_string(&rest[..count])?)
                    },
                    count,
                )
            } else if let Value::String(spec) = arg {
                // Lua 5.1 selects the format by the byte after '*'. Long
                // spellings such as *all are used for binary config blobs.
                match spec.as_bytes().get(..2).unwrap_or_default() {
                    b"*a" => (Value::String(lua.create_string(rest)?), rest.len()),
                    b"*l" if rest.is_empty() => (Value::Nil, 0),
                    b"*l" => {
                        let n = rest.iter().position(|b| *b == b'\n').unwrap_or(rest.len());
                        let line = rest[..n].strip_suffix(b"\r").unwrap_or(&rest[..n]);
                        (
                            Value::String(lua.create_string(line)?),
                            n + usize::from(n < rest.len()),
                        )
                    }
                    b"*n" => {
                        let spaces = rest.iter().take_while(|v| v.is_ascii_whitespace()).count();
                        let n = rest[spaces..]
                            .iter()
                            .take_while(|&&b| b.is_ascii_digit() || b".+-eE".contains(&b))
                            .count();
                        let val = std::str::from_utf8(&rest[spaces..spaces + n])
                            .ok()
                            .and_then(|s| s.parse::<f64>().ok());
                        (
                            val.map_or(Value::Nil, Value::Number),
                            spaces + if val.is_some() { n } else { 0 },
                        )
                    }
                    _ => return Err(Error::runtime("unsupported read format")),
                }
            } else {
                return Err(Error::runtime("invalid file read argument"));
            };
            self.position += count;
            let eof = value.is_nil();
            result.push_back(value);
            if eof {
                break;
            }
        }
        Ok(result)
    }
}

impl UserData for File {
    fn add_methods<M: UserDataMethods<Self>>(m: &mut M) {
        m.add_method_mut("read", |lua, f, args: MultiValue| f.read(lua, args));
        m.add_function("lines", |lua, handle: AnyUserData| {
            {
                handle.borrow::<File>()?.check()?;
            }
            lua.create_function(move |lua, _: MultiValue| {
                handle.borrow_mut::<File>()?.read(lua, MultiValue::new())
            })
        });
        m.add_method_mut("write", |lua, f, args: MultiValue| {
            f.check()?;
            if !f.writable || read(lua, |c| c.restoring) {
                return Err(Error::runtime("file not writable"));
            }
            let FileData::Save(file) = f.check()? else {
                return Err(Error::runtime("file not writable"));
            };
            let mut data = Vec::new();
            for arg in args {
                let s = lua
                    .coerce_string(arg)?
                    .ok_or_else(|| Error::runtime("invalid file write argument"))?;
                if s.as_bytes().len() > FILE_MAX - data.len() {
                    return Err(Error::runtime("file too large"));
                }
                data.extend_from_slice(&s.as_bytes());
            }
            f.position = file.write_at(f.position, &data).map_err(Error::external)?;
            Ok(true)
        });
        m.add_method_mut("close", |lua, f, ()| f.close(lua));
        m.add_method_mut("flush", |lua, f, ()| {
            f.flush(lua)?;
            Ok(true)
        });
        m.add_method_mut(
            "seek",
            |_, f, (where_, offset): (Option<String>, Option<i64>)| {
                f.check()?;
                let base = match where_.as_deref().unwrap_or("cur") {
                    "set" => 0,
                    "cur" => f.position,
                    "end" => f.check()?.bytes()?.len(),
                    _ => return Err(Error::runtime("invalid seek base")),
                };
                let next = (base as i64)
                    .checked_add(offset.unwrap_or(0))
                    .filter(|v| (0..=FILE_MAX as i64).contains(v))
                    .ok_or_else(|| Error::runtime("invalid seek offset"))?;
                f.position = next as usize;
                Ok(f.position)
            },
        );
    }
}

fn date(lua: &Lua, (format, seconds): (Option<String>, Option<i64>)) -> Result<Value> {
    let format = format.as_deref().unwrap_or("%c");
    let time = seconds.unwrap_or_else(|| Local::now().timestamp());
    let offset = if format.starts_with('!') {
        FixedOffset::east_opt(0)
    } else {
        Local.timestamp_opt(time, 0).single().map(|d| *d.offset())
    }
    .ok_or_else(|| Error::runtime("invalid time"))?;
    let dt = Utc
        .timestamp_opt(time, 0)
        .single()
        .ok_or_else(|| Error::runtime("invalid date"))?
        .with_timezone(&offset);
    let format = format.strip_prefix('!').unwrap_or(format);
    if format == "*t" {
        let t = lua.create_table()?;
        t.raw_set("year", dt.year())?;
        t.raw_set("month", dt.month())?;
        t.raw_set("day", dt.day())?;
        t.raw_set("wday", dt.weekday().number_from_sunday())?;
        t.raw_set("yday", dt.ordinal())?;
        t.raw_set("hour", dt.hour())?;
        t.raw_set("min", dt.minute())?;
        t.raw_set("sec", dt.second())?;
        t.raw_set("isdst", false)?;
        return Ok(Value::Table(t));
    }
    if format.len() > 8192
        || chrono::format::StrftimeItems::new(format)
            .any(|item| matches!(item, chrono::format::Item::Error))
    {
        return Err(Error::runtime("invalid date format"));
    }
    Ok(Value::String(encode(lua, &dt.format(format).to_string())?))
}

pub(crate) fn install(lua: &Lua) -> Result<()> {
    let strings = lua.globals().raw_get::<Table>("string")?;
    if strings.raw_get::<Value>("gfind")?.is_nil() {
        strings.raw_set("gfind", strings.raw_get::<mlua::Function>("gmatch")?)?;
    }
    let files = lua.create_table()?;
    let mt = lua.create_table()?;
    // Lua 5.1 keeps a finalized weak key through the next GC cycle.
    // Its weak value is cleared in the finalizing cycle. Register the
    // handle in both places so neither the reader nor the bytes stay live.
    mt.raw_set("__mode", "kv")?;
    files.set_metatable(Some(mt))?;
    lua.set_named_registry_value(OPEN, files)?;
    let io = lua.create_table()?;
    io.raw_set(
        "open",
        lua.create_function(|lua, (name, mode): (mlua::String, Option<String>)| {
            let file = File::open(lua, decode(lua, &name), mode.as_deref().unwrap_or("r"))?;
            match file {
                Some(f) => {
                    let handle = lua.create_userdata(f)?;
                    lua.named_registry_value::<Table>(OPEN)?
                        .raw_set(handle.clone(), handle.clone())?;
                    handle.into_lua_multi(lua)
                }
                None => (Value::Nil, "file not found", 2).into_lua_multi(lua),
            }
        })?,
    )?;
    io.raw_set(
        "type",
        lua.create_function(|_, value: Value| {
            let Value::UserData(f) = value else {
                return Ok(None);
            };
            if !f.is::<File>() {
                return Ok(None);
            }
            let closed = f.borrow::<File>()?.data.is_none();
            Ok(Some(if closed { "closed file" } else { "file" }))
        })?,
    )?;
    io.raw_set(
        "close",
        lua.create_function(|lua, f: AnyUserData| f.borrow_mut::<File>()?.close(lua))?,
    )?;
    lua.globals().raw_set("io", io)?;
    let os = lua.create_table()?;
    os.raw_set(
        "time",
        lua.create_function(|_, parts: Option<Table>| {
            let Some(t) = parts else {
                return Ok(Local::now().timestamp());
            };
            Local
                .with_ymd_and_hms(
                    t.get("year")?,
                    t.get("month")?,
                    t.get("day")?,
                    t.get::<Option<u32>>("hour")?.unwrap_or(12),
                    t.get::<Option<u32>>("min")?.unwrap_or(0),
                    t.get::<Option<u32>>("sec")?.unwrap_or(0),
                )
                .earliest()
                .map(|v| v.timestamp())
                .ok_or_else(|| Error::runtime("invalid calendar date"))
        })?,
    )?;
    os.raw_set("date", lua.create_function(date)?)?;
    os.raw_set(
        "difftime",
        lua.create_function(|_, (a, b): (f64, Option<f64>)| Ok(a - b.unwrap_or(0.)))?,
    )?;
    os.raw_set(
        "monotonic",
        lua.create_function(|lua, ()| Ok(read(lua, |c| c.now as f64 / 1000.)))?,
    )?;
    os.raw_set(
        "platform",
        lua.create_function(|lua, ()| {
            let t = lua.create_table()?;
            t.raw_set("host_platform", read(lua, |c| c.options.platform.clone()))?;
            Ok(t)
        })?,
    )?;
    os.raw_set(
        "capabilities",
        lua.create_function(|lua, ()| {
            let t = lua.create_table()?;
            for k in [
                "date",
                "wall_time",
                "calendar_time",
                "difftime",
                "monotonic_time",
                "platform_info",
            ] {
                t.raw_set(k, true)?;
            }
            for k in ["isolated_remove", "isolated_rename"] {
                t.raw_set(k, read(lua, |c| c.saves.is_some()))?;
            }
            for k in [
                "process_execution",
                "process_exit",
                "environment",
                "temporary_files",
                "cpu_clock",
                "command_processor_available",
            ] {
                t.raw_set(k, false)?;
            }
            t.raw_set(
                "local_utc_offset_seconds",
                Local::now().offset().local_minus_utc(),
            )?;
            Ok(t)
        })?,
    )?;
    os.raw_set(
        "remove",
        lua.create_function(|lua, path: mlua::String| {
            let p = decode(lua, &path);
            let owner = read(lua, |c| if c.restoring { None } else { c.saves.clone() });
            let Some(store) = owner else { return Ok(false) };
            store
                .remove(&read(lua, |c| c.save_key(&p)).map_err(Error::runtime)?)
                .map_err(Error::external)
        })?,
    )?;
    os.raw_set(
        "rename",
        lua.create_function(|lua, (a, b): (mlua::String, mlua::String)| {
            let (a, b) = (decode(lua, &a), decode(lua, &b));
            let owner = read(lua, |c| if c.restoring { None } else { c.saves.clone() });
            let Some(store) = owner else { return Ok(false) };
            let (a, b) = read(lua, |c| (c.save_key(&a), c.save_key(&b)));
            store
                .rename(&a.map_err(Error::runtime)?, &b.map_err(Error::runtime)?)
                .map_err(Error::external)
        })?,
    )?;
    os.raw_set(
        "execute",
        lua.create_function(|_, arg: Value| {
            if arg.is_nil() {
                Ok(0)
            } else {
                Err(Error::runtime("external programs unavailable"))
            }
        })?,
    )?;
    for method in ["getenv", "setlocale", "tmpname", "clock", "exit"] {
        os.raw_set(
            method,
            lua.create_function(|_, _: MultiValue| Ok(Value::Nil))?,
        )?;
    }
    lua.globals().raw_set("os", os)?;
    let pluto = lua.create_table()?;
    pluto.raw_set(
        "persist",
        lua.create_function(|lua, (perms, v): (Table, Value)| {
            let graph = graph(v, Some(&perms))?;
            let bytes = selenis_content::encode_pluto(&graph, 8).map_err(Error::external)?;
            lua.create_string(bytes)
        })?,
    )?;
    pluto.raw_set(
        "unpersist",
        lua.create_function(|lua, (perms, bytes): (Table, mlua::String)| {
            let graph =
                selenis_content::decode_pluto(&bytes.as_bytes()).map_err(Error::external)?;
            restore_graph(lua, graph, Some(&perms))
        })?,
    )?;
    pluto.raw_set("_FORMAT", "native-pluto51-data-le64")?;
    pluto.raw_set("_NATIVE_DATA_IMPORT", true)?;
    pluto.raw_set("_NATIVE_DATA_EXPORT", true)?;
    lua.globals().raw_set("pluto", pluto)?;
    Ok(())
}
