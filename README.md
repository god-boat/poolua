# pooly_lua

Lua 5.4 for Pooly's controller scripts ([ControllerScriptsDesign.md](../docs/ControllerScriptsDesign.md)),
as a Godot 4 GDExtension. It registers one class, `LuaSandbox`, which runs one untrusted
script. Poolie's `globals/ScriptHost.gd` drives it.

## What a sandbox guarantees

- **Nothing reachable but the host functions.** The state opens the base, table, string,
  math and utf8 libraries only; coroutine, debug, io, os and package aren't even compiled.
  `dofile`, `loadfile` and `collectgarbage` are removed, `load` compiles text only,
  `setmetatable` refuses a `__gc` field, because Lua runs finalizers with hooks off, and
  `print` emits the `printed` signal instead of writing to stdout.
- **Only plain data crosses.** Host functions receive and return nil, booleans, numbers,
  strings, and tables of those. A table whose keys are exactly `1..n` arrives as an Array
  (an empty table too) and any other as a Dictionary. An Array, a packed array or a
  Dictionary reaches the script as a table. No Object, Callable or Lua reference crosses,
  and tables are read raw, so no metamethod runs during a conversion. A conversion stops at
  16 levels or 65536 values.
- **A budget per run.** The chunk, and each `call_function`, run in a fresh coroutine with
  a count hook, and `instruction_budget` (default 1,000,000) units to spend. Each VM
  instruction costs a unit. So do 8 bytes allocated and each step of a library loop that
  runs no instruction (pattern matching, `table.move`, `table.insert`, `table.sort`,
  `table.concat`, `utf8.len`); a long string comparison costs units by its length. When the
  budget runs out the hook yields the coroutine, which is never resumed. Inside a call
  from C, where it can't yield, it raises instead, and from then on it runs before every
  instruction, so a `pcall` that catches it can't run on.
- **A memory limit for the whole state.** The allocator refuses to grow past
  `memory_limit` (default 32 MB) while the script runs or its chunk compiles. The sandbox's
  own work between runs is never refused.
- **One failure ends the script.** A run that raises, spends its budget or meets the
  memory limit fails the sandbox, even if the script caught the error. `get_error()` gives
  the reason and the Lua traceback. The state is closed and every later call is refused.
- **Lua errors stay inside Lua.** Lua is compiled as C++, so its errors are C++ exceptions
  and C++ frames between Lua frames unwind cleanly. Every use of the Lua API happens inside
  a protected call, and a host function can't call back into its sandbox while the script
  is running, so no Lua error ever unwinds through Godot's frames.

## API

```gdscript
var sandbox := LuaSandbox.new()
sandbox.set_function("pooly.midi.send", _midi_send)   # dotted paths make tables
if not sandbox.load_script(source, "launchpad.lua"):  # the chunk returns a table
    print(sandbox.get_error())
var ports = sandbox.get_value("ports")                # a module value, as plain data
if sandbox.has_function("on_midi"):
    sandbox.call_function("on_midi", [bytes])         # false if the script failed
```

A host function reports a bad call with `sandbox.raise_error(message)`. After the
function returns, the script gets a Lua error at its call: `launchpad.lua:12:
pooly.midi.send: <message>`. A call with the wrong number or type of arguments for the
Callable's signature is raised the same way.

## Lua

`thirdparty/lua` is the Lua 5.4.8 release (`lua-5.4.8.tar.gz` from lua.org, sha256
`4f18ddae154e793e46eeab727c59ef1c0c0c2b744e7b94219710d76f530629ae`), without the
interpreter, the compiler and the libraries the sandbox doesn't open.
`src/lua_runtime.cpp` compiles it as one C++ translation unit, the way `onelua.c` does.

Pooly's changes are marked `POOLY` in the source:

| File | Change | Why |
|---|---|---|
| `lua.h`, `ldebug.c` | `lua_chargework(L, n, fire)` charges `n` instructions to the count hook. With `fire` it calls the hook when the count runs out; without, the hook runs before the next instruction | The budget has to cover C work that executes no instruction |
| `ldebug.c` | `luaG_errormsg` turns hooks back on before calling a message handler | An error raised by a hook leaves hooks off until a `pcall` restores them, so an `xpcall` handler would loop unhooked |
| `lstrlib.c` | `match`, `max_expand`, `matchbalance` and `lmemfind` charge their steps and scans | Pattern backtracking, `%b` scans and plain finds can run for minutes without an instruction |
| `ltablib.c` | `insert`, `remove`, `move`, `concat` and `sort` charge each step | Their ranges come from arguments or `__len`, not from memory |
| `lutf8lib.c` | `utf8.len` and `utf8.offset` charge the string's length | They decode a whole string per call |
| `lvm.c` | Long string equality and order comparisons charge their length | A single instruction compares megabytes |

## Building

`tools/build_native.py` builds it with the other extensions. To build only this one:

```
scons platform=windows target=template_debug arch=x86_64 debug_symbols=yes
scons platform=android target=template_release arch=arm64
```

Libraries go to `../bin`. `libpooly_lua.gdextension` lives in Poolie's `bin/`. It builds
against `gdsion/godot-cpp`, like `pooly_midi_io`, but only this extension's sources have
C++ exceptions on.

## Tests

`tools/controller_scripts/run_sandbox_tests.ps1` in Poolie: data conversion, errors, the
sandbox, hostile scripts against the budget and memory limit (each is timed), ScriptHost,
and the Phase 2 gate scripts.

## Known limits

- A unit of budget is calibrated on a desktop debug build, where every hostile case in the
  suite stops within about 60 ms, except a runaway recursion at 60 to 220 ms. A phone is
  slower; the hostile cases haven't been timed there.
- The first allocation the limit refuses fails the script, even when Lua's emergency
  collection would have made room.
- Host functions run outside the budget: they are trusted.
