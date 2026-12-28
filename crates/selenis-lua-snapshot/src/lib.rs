// SPDX-License-Identifier: GPL-3.0-or-later
//! One protected Lua 5.1 traversal. The checkpoint owns strong references to
//! the original graph and its old slots. It never calls game metamethods.
//! Native closures and their private captures remain opaque.
use mlua::{ffi, Function, Lua, MultiValue, Result, Table, Value};
use std::ffi::c_int;

const NODE_LIMIT: c_int = 32768;
const FIELD_LIMIT: c_int = 1 << 20;

// Stack positions during capture. Only the first four tables survive the call.
const ORIGINAL: c_int = 1;
const COPIES: c_int = 2;
const METAS: c_int = 3;
const CLOSURES: c_int = 4;
const ROOTS: c_int = 5;
const SEEN: c_int = 6;
const PENDING: c_int = 7;

type WalkResult = std::result::Result<(), &'static str>;

#[derive(Default)]
struct Walk {
    tables: c_int,
    functions: c_int,
    closures: c_int,
    fields: c_int,
}

impl Walk {
    // All stack operations here run inside a single Lua::exec_raw. Only
    // integers and borrowed pointers may be live across allocating Lua calls.
    // An identity set shared by tables and functions avoids exposing each
    // key/value to Rust via the mlua auxiliary reference stack.
    unsafe fn discover(&mut self, s: *mut ffi::lua_State, slot: c_int) -> WalkResult {
        let (list, count) = match ffi::lua_type(s, slot) {
            ffi::LUA_TTABLE => (ORIGINAL, &mut self.tables),
            ffi::LUA_TFUNCTION => (PENDING, &mut self.functions),
            _ => return Ok(()),
        };
        ffi::lua_pushvalue(s, slot);
        let seen = ffi::lua_rawget(s, SEEN) != ffi::LUA_TNIL;
        ffi::lua_pop(s, 1);
        if seen {
            return Ok(());
        }
        if *count >= NODE_LIMIT {
            return Err(if list == ORIGINAL {
                "Lua rollback table limit exceeded"
            } else {
                "Lua rollback function limit exceeded"
            });
        }
        *count += 1;
        ffi::lua_pushvalue(s, slot);
        ffi::lua_pushboolean(s, 1);
        ffi::lua_rawset(s, SEEN);
        ffi::lua_pushvalue(s, slot);
        ffi::lua_rawseti(s, list, *count as _);
        Ok(())
    }

    fn charge(&mut self) -> WalkResult {
        if self.fields >= FIELD_LIMIT {
            return Err("Lua rollback entry limit exceeded");
        }
        self.fields += 1;
        Ok(())
    }

    // Copy references, not recursively cloned values. In particular a table
    // used as its own key or reachable from a weak table keeps its identity.
    unsafe fn table(&mut self, s: *mut ffi::lua_State, index: c_int) -> WalkResult {
        ffi::lua_rawgeti(s, ORIGINAL, index as _);
        let source = ffi::lua_gettop(s);
        if ffi::lua_getmetatable(s, source) != 0 {
            self.discover(s, -1)?;
            ffi::lua_rawseti(s, METAS, index as _);
        }
        ffi::lua_createtable(s, 0, 0);
        let copy = ffi::lua_gettop(s);
        ffi::lua_pushnil(s);
        while ffi::lua_next(s, source) != 0 {
            self.charge()?;
            self.discover(s, -2)?;
            self.discover(s, -1)?;
            // Leave the original key in place for the next lua_next.
            ffi::lua_pushvalue(s, -2);
            ffi::lua_insert(s, -2);
            ffi::lua_rawset(s, copy);
        }
        ffi::lua_rawseti(s, COPIES, index as _);
        ffi::lua_pop(s, 1);
        Ok(())
    }

    unsafe fn closure(&mut self, s: *mut ffi::lua_State, index: c_int) -> WalkResult {
        ffi::lua_rawgeti(s, PENDING, index as _);
        if ffi::lua_iscfunction(s, -1) != 0 {
            ffi::lua_pop(s, 1);
            return Ok(());
        }
        let function = ffi::lua_gettop(s);
        ffi::lua_createtable(s, 3, 0);
        let row = ffi::lua_gettop(s);
        ffi::lua_pushvalue(s, function);
        ffi::lua_rawseti(s, row, 1);
        ffi::lua_getfenv(s, function);
        self.charge()?;
        self.discover(s, -1)?;
        ffi::lua_rawseti(s, row, 2);
        let mut count = 0;
        // The explicit count includes nil holes, including a final nil.
        for i in 1..=255 {
            if ffi::lua_getupvalue(s, function, i).is_null() {
                break;
            }
            self.charge()?;
            self.discover(s, -1)?;
            ffi::lua_rawseti(s, row, (3 + i) as _);
            count = i;
        }
        ffi::lua_pushinteger(s, count as _);
        ffi::lua_rawseti(s, row, 3);
        self.closures += 1;
        ffi::lua_rawseti(s, CLOSURES, self.closures as _);
        ffi::lua_pop(s, 1);
        Ok(())
    }

    unsafe fn capture(&mut self, s: *mut ffi::lua_State, nroots: c_int) -> WalkResult {
        // Five initial tables, two work tables, and at most six transient
        // slots. Process each upvalue on its own, regardless of graph depth.
        if ffi::lua_checkstack(s, 16) == 0 {
            return Err("Lua rollback stack limit");
        }
        ffi::lua_createtable(s, 0, 0);
        ffi::lua_createtable(s, 0, 0);
        for i in 1..=nroots {
            ffi::lua_rawgeti(s, ROOTS, i as _);
            self.discover(s, -1)?;
            ffi::lua_pop(s, 1);
        }
        let (mut table, mut function) = (0, 0);
        loop {
            while function < self.functions {
                function += 1;
                self.closure(s, function)?;
            }
            if table == self.tables {
                return Ok(());
            }
            table += 1;
            self.table(s, table)?;
        }
    }
}

pub struct Checkpoint {
    originals: Table,
    copies: Table,
    metatables: Table,
    roots: Table,
    count: usize,
    tables: usize,
}

impl Checkpoint {
    pub fn capture(lua: &Lua, named: &[(&str, Value)]) -> Result<Self> {
        if named.len() >= NODE_LIMIT as usize {
            return Err(mlua::Error::runtime("too many Lua checkpoint roots"));
        }
        let input = lua.create_table_with_capacity(1 + named.len(), 0)?;
        input.raw_set(1, lua.globals())?;
        for (i, (_, value)) in named.iter().enumerate() {
            input.raw_set(i + 2, value)?;
        }
        let originals = lua.create_table()?;
        let copies = lua.create_table()?;
        let metatables = lua.create_table()?;
        let roots = lua.create_table()?;
        let args = (
            originals.clone(),
            copies.clone(),
            metatables.clone(),
            roots.clone(),
            input,
        );
        let nroots = (named.len() + 1) as c_int;
        let mut walk = Walk::default();
        let mut failure = None;
        // SAFETY: mlua protects the call and restores the caller's stack on
        // Lua errors. No nontrivial Rust destructors or callbacks in the walk.
        // The five input tables are private and only accessible by this call.
        unsafe {
            lua.exec_raw::<()>(args, |s| {
                failure = walk.capture(s, nroots).err();
                ffi::lua_settop(s, 0);
            })?;
        }
        if let Some(message) = failure {
            return Err(mlua::Error::runtime(message));
        }
        Ok(Self {
            originals,
            copies,
            metatables,
            roots,
            count: walk.closures as usize,
            tables: walk.tables as usize,
        })
    }

    pub fn restore(self, lua: &Lua) -> Result<()> {
        for i in 1..=self.count {
            let row = self.roots.raw_get::<Table>(i)?;
            let f = row.raw_get::<Function>(1)?;
            f.set_environment(row.raw_get::<Table>(2)?)?;
            let n = row.raw_get::<usize>(3)?;
            if n == 0 {
                continue;
            }
            let mut stack = MultiValue::with_capacity(n + 1);
            stack.push_back(Value::Function(f));
            for j in 0..n {
                stack.push_back(row.raw_get::<Value>(j + 4)?);
            }
            // SAFETY: private roots contain the original Lua function followed
            // by its own upvalues (including nil). Assigning a value updates
            // the existing shared cell, preserving all alias relationships.
            let mut invalid = false;
            unsafe {
                lua.exec_raw::<()>(stack, |s| {
                    if ffi::lua_isfunction(s, 1) != 0 && ffi::lua_iscfunction(s, 1) == 0 {
                        for j in (1..ffi::lua_gettop(s)).rev() {
                            if ffi::lua_setupvalue(s, 1, j).is_null() {
                                invalid = true;
                                break;
                            }
                        }
                    } else {
                        invalid = true;
                    }
                    ffi::lua_settop(s, 0);
                })?;
            }
            if invalid {
                return Err(mlua::Error::runtime("changed Lua closure during load"));
            }
        }
        for i in 1..=self.tables {
            let table = self.originals.raw_get::<Table>(i)?;
            let copy = self.copies.raw_get::<Table>(i)?;
            // Lua allows deletion of existing fields during next(). Retain
            // unchanged slots and restore the same objects, even inside cycles.
            table.for_each::<Value, Value>(|k, _| {
                if copy.raw_get::<Value>(&k)?.is_nil() {
                    table.raw_set(k, Value::Nil)?;
                }
                Ok(())
            })?;
            copy.for_each::<Value, Value>(|k, v| table.raw_set(k, v))?;
            table.set_metatable(self.metatables.raw_get::<Option<Table>>(i)?)?;
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn aliases_cycles_closure_environments_and_raw_keys() -> Result<()> {
        let lua = Lua::new();
        lua.load(
            r#"
            local shared, gap, tail = 7, nil, nil
            local tab = {}
            tab[tab] = tab
            local mt={__index=function() error("index") end,
                      __newindex=function() error("newindex") end}
            setmetatable(tab, mt)
            local env = { x=19 }
            function old() return x, shared, gap, tab, tail end
            setfenv(old,env)
            function change()
                shared, gap, tail=99, 0, "bad"
                env.x=42
                setfenv(old,{ x=-1 })
                setmetatable(tab,nil)
                tab[tab]=nil
                tab.junk=true
                mt.__index=nil
            end
            function verify()
                local x,v,g,t,last=old()
                assert(x==19 and v==7 and g==nil and last==nil)
                assert(getfenv(old)==env and t==tab and t[t]==t)
                assert(rawget(t,"junk")==nil and getmetatable(t)==mt)
                assert(type(mt.__index)=="function")
            end
        "#,
        )
        .exec()?;
        let extra: Table = lua
            .load("local a={};a.f=function()return a end; return a")
            .eval()?;
        let snapshot = Checkpoint::capture(
            &lua,
            &[
                ("absent", Value::Nil),
                ("hidden", Value::Table(extra.clone())),
            ],
        )?;
        lua.load("change(); old=nil; verify2=verify; verify=nil")
            .exec()?;
        extra.clear()?;
        lua.gc_collect()?;
        snapshot.restore(&lua)?;
        lua.load("verify(); assert(verify2==nil)").exec()?;
        let back: Table = extra.raw_get::<Function>("f")?.call(())?;
        assert_eq!(back.to_pointer(), extra.to_pointer());
        Ok(())
    }

    #[test]
    fn too_many_tables_leave_caller_usable() -> Result<()> {
        let lua = Lua::new();
        lua.load("many={}; for i=1,32769 do many[i]={} end")
            .exec()?;
        let err = Checkpoint::capture(&lua, &[]).err().unwrap();
        assert!(err.to_string().contains("table limit"));
        lua.load("assert(#many==32769); many=nil").exec()?;
        lua.gc_collect()?;
        Checkpoint::capture(&lua, &[])?.restore(&lua)
    }
}
