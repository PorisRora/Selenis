/* SPDX-License-Identifier: GPL-3.0-or-later
 * Uses the bundled Lua 5.1.5 Table and GC barriers. The Lua vendor is unchanged.
 */
#include "lstate.h"
#include "lgc.h"

/* Both tables are rooted on the Lua stack. Move the preallocated backing
 * storage into the original identity without allocating or running Lua. */
void selenis_restore_lua_table(lua_State* state, int original, int saved) {
    Table* live = hvalue(state->base + original - 1);
    Table* copy = hvalue(state->base + saved - 1);
    Table previous = *live;
    live->flags = 0;
    live->lsizenode = copy->lsizenode;
    live->metatable = copy->metatable;
    live->array = copy->array;
    live->node = copy->node;
    live->lastfree = copy->lastfree;
    live->sizearray = copy->sizearray;
    copy->flags = 0;
    copy->lsizenode = previous.lsizenode;
    copy->metatable = previous.metatable;
    copy->array = previous.array;
    copy->node = previous.node;
    copy->lastfree = previous.lastfree;
    copy->sizearray = previous.sizearray;
    /* Either table can be black while the other table contains white values. */
    if (isblack(obj2gco(live))) luaC_barrierback(state, live);
    if (isblack(obj2gco(copy))) luaC_barrierback(state, copy);
}
