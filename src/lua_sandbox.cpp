#include "lua_sandbox.h"

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/core/error_macros.hpp>
#include <godot_cpp/core/memory.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/packed_string_array.hpp>
#include <godot_cpp/variant/variant.hpp>

#include <climits>
#include <type_traits>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

using namespace godot;

namespace {

// A table can hold itself or share subtables, so it can describe far more data
// than it holds. Converting one to plain data stops at these.
constexpr int MAX_TABLE_DEPTH = 16;
constexpr int MAX_PLAIN_VALUES = 65536;

// Allocating this many bytes costs one unit of the instruction budget, so a
// loop of cheap instructions over big strings can't outrun the budget. Most
// work that allocates touches each byte (string.upper, gsub, concatenation)
// at about a nanosecond a byte; an instruction costs a few.
constexpr int64_t ALLOCATION_BYTES_PER_UNIT = 8;

// Registry key (by address) of the budget error string, which is allocated up
// front: the hook may have to raise it while the script is at its memory limit.
const char BUDGET_ERROR_KEY = 0;

String error_object_text(lua_State *p_state, int p_index) {
	if (lua_type(p_state, p_index) == LUA_TSTRING) {
		size_t length = 0;
		const char *text = lua_tolstring(p_state, p_index, &length);
		return String::utf8(text, int(length));
	}
	return vformat("(error object is a %s value)", luaL_typename(p_state, p_index));
}

String describe_call_error(const GDExtensionCallError &p_error, int p_argc) {
	switch (p_error.error) {
		case GDEXTENSION_CALL_ERROR_INVALID_ARGUMENT:
			return vformat("bad argument #%d (%s expected)", p_error.argument + 1,
					Variant::get_type_name(Variant::Type(p_error.expected)));
		case GDEXTENSION_CALL_ERROR_TOO_MANY_ARGUMENTS:
		case GDEXTENSION_CALL_ERROR_TOO_FEW_ARGUMENTS:
			return vformat("takes %d arguments, got %d", p_error.expected, p_argc);
		default:
			return "the host function can't be called";
	}
}

// load() that compiles text only: a precompiled chunk can crash the VM.
int sandboxed_load(lua_State *p_state) {
	// Pad to the mode argument, but leave a missing env missing: an explicit nil
	// env would give the chunk no globals at all.
	if (lua_gettop(p_state) < 3) {
		lua_settop(p_state, 3);
	}
	lua_pushliteral(p_state, "t");
	lua_replace(p_state, 3);
	lua_pushvalue(p_state, lua_upvalueindex(1));
	lua_insert(p_state, 1);
	lua_call(p_state, lua_gettop(p_state) - 1, LUA_MULTRET);
	return lua_gettop(p_state);
}

// setmetatable() that refuses finalizers: Lua runs __gc with hooks off, where
// the instruction budget can't stop it.
int sandboxed_setmetatable(lua_State *p_state) {
	if (lua_type(p_state, 2) == LUA_TTABLE) {
		lua_pushliteral(p_state, "__gc");
		if (lua_rawget(p_state, 2) != LUA_TNIL) {
			return luaL_error(p_state, "scripts can't give a table a finalizer (__gc)");
		}
		lua_pop(p_state, 1);
	}
	lua_pushvalue(p_state, lua_upvalueindex(1));
	lua_insert(p_state, 1);
	lua_call(p_state, lua_gettop(p_state) - 1, 1);
	return 1;
}

} // namespace

LuaSandbox *LuaSandbox::_from_state(lua_State *p_state) {
	return *static_cast<LuaSandbox **>(lua_getextraspace(p_state));
}

void *LuaSandbox::_allocate(void *p_ud, void *p_ptr, size_t p_old_size, size_t p_new_size) {
	LuaSandbox *sandbox = static_cast<LuaSandbox *>(p_ud);
	// Without a block, p_old_size names the kind of object, not a size.
	const int64_t old_size = p_ptr ? int64_t(p_old_size) : 0;
	if (p_new_size == 0) {
		if (p_ptr) {
			memfree(p_ptr);
		}
		sandbox->memory_used -= old_size;
		return nullptr;
	}
	const int64_t growth = int64_t(p_new_size) - old_size;
	// Lua never expects a shrink to fail, and the sandbox's own work between
	// runs must not fail on the script's limits.
	if (sandbox->running && growth > 0) {
		if (sandbox->memory_used + growth > sandbox->memory_limit) {
			sandbox->memory_limit_reached = true;
			return nullptr;
		}
		if (sandbox->running_thread) {
			sandbox->allocation_charge_remainder += growth;
			const int64_t units = sandbox->allocation_charge_remainder / ALLOCATION_BYTES_PER_UNIT;
			sandbox->allocation_charge_remainder %= ALLOCATION_BYTES_PER_UNIT;
			// The allocator can't run the hook, so a spent budget stops the
			// script at its next instruction.
			lua_chargework(sandbox->running_thread, int(MIN(units, int64_t(INT_MAX))), 0);
		}
	}
	void *block = memrealloc(p_ptr, p_new_size);
	if (block) {
		sandbox->memory_used += growth;
	}
	return block;
}

void LuaSandbox::_budget_hook(lua_State *p_state, lua_Debug *p_debug) {
	LuaSandbox *sandbox = _from_state(p_state);
	if (!sandbox->budget_exhausted) {
		sandbox->budget_exhausted = true;
		// From now on the hook runs before every instruction, so a script that
		// catches the error below can't run on.
		lua_sethook(p_state, _budget_hook, LUA_MASKCOUNT, 1);
	}
	if (lua_isyieldable(p_state)) {
		// The coroutine stops here and is never resumed.
		lua_yield(p_state, 0);
		return;
	}
	// Inside a call from C (a sort comparator, a metamethod C called) the
	// coroutine can't yield, so raise instead. A pcall can catch it, but then
	// the next instruction outside the C call yields.
	lua_rawgetp(p_state, LUA_REGISTRYINDEX, &BUDGET_ERROR_KEY);
	lua_error(p_state);
}

// Runs p_body(L) inside lua_pcall, so a Lua error it raises unwinds to here
// instead of panicking. Returns false with the error's text if one did.
template <typename F>
bool LuaSandbox::_protected(F &&p_body, String &r_error) {
	using Body = std::remove_reference_t<F>;
	lua_CFunction trampoline = [](lua_State *p_state) -> int {
		Body *body = static_cast<Body *>(lua_touserdata(p_state, 1));
		lua_settop(p_state, 0);
		(*body)(p_state);
		return 0;
	};
	lua_pushcfunction(L, trampoline);
	lua_pushlightuserdata(L, &p_body);
	if (lua_pcall(L, 1, 0, 0) == LUA_OK) {
		return true;
	}
	r_error = error_object_text(L, -1);
	lua_pop(L, 1);
	return false;
}

LuaSandbox::LuaSandbox() {
	L = lua_newstate(_allocate, this);
	CRASH_COND_MSG(L == nullptr, "LuaSandbox: out of memory creating a Lua state.");
	// Every thread of the state copies this, so hooks and C functions find the
	// sandbox from whichever thread they run on.
	*static_cast<LuaSandbox **>(lua_getextraspace(L)) = this;
	// The sandbox calls Lua only inside protected calls, so nothing can panic.
	lua_atpanic(L, [](lua_State *p_state) -> int {
		CRASH_NOW_MSG(vformat("LuaSandbox: unprotected Lua error: %s", error_object_text(p_state, -1)));
		return 0;
	});
	String failure;
	const bool opened = _protected([this](lua_State *p_state) { _open_libraries(p_state); }, failure);
	CRASH_COND_MSG(!opened, vformat("LuaSandbox: can't open the Lua libraries: %s", failure));
}

LuaSandbox::~LuaSandbox() {
	if (L) {
		lua_close(L);
	}
}

void LuaSandbox::_open_libraries(lua_State *p_state) {
	// No coroutine, debug, io, os or package library: they aren't compiled in.
	luaL_requiref(p_state, LUA_GNAME, luaopen_base, 1);
	luaL_requiref(p_state, LUA_TABLIBNAME, luaopen_table, 1);
	luaL_requiref(p_state, LUA_STRLIBNAME, luaopen_string, 1);
	luaL_requiref(p_state, LUA_MATHLIBNAME, luaopen_math, 1);
	luaL_requiref(p_state, LUA_UTF8LIBNAME, luaopen_utf8, 1);
	lua_settop(p_state, 0);

	lua_pushglobaltable(p_state);
	// dofile and loadfile read files with C stdio. A full collection costs one
	// instruction however big the heap is, so a loop of them would outrun the
	// budget's real cost.
	for (const char *name : { "dofile", "loadfile", "collectgarbage" }) {
		lua_pushnil(p_state);
		lua_setfield(p_state, -2, name);
	}
	lua_getfield(p_state, -1, "load");
	lua_pushcclosure(p_state, sandboxed_load, 1);
	lua_setfield(p_state, -2, "load");
	lua_getfield(p_state, -1, "setmetatable");
	lua_pushcclosure(p_state, sandboxed_setmetatable, 1);
	lua_setfield(p_state, -2, "setmetatable");
	// The base library's print writes to C stdout, which Android drops.
	lua_pushcfunction(p_state, _print);
	lua_setfield(p_state, -2, "print");
	lua_pop(p_state, 1);

	lua_pushliteral(p_state, "ran past its instruction budget");
	lua_rawsetp(p_state, LUA_REGISTRYINDEX, &BUDGET_ERROR_KEY);
}

// Called inside _protected. Runs the function below p_nargs arguments at the
// top of p_state's stack as the script runs: in a new coroutine, under the
// instruction budget and the memory limit. On success it replaces them with the
// function's first result. On failure it removes them and describes why.
bool LuaSandbox::_run(lua_State *p_state, int p_nargs, String &r_failure) {
	lua_State *thread = lua_newthread(p_state);
	lua_insert(p_state, -(p_nargs + 2));
	// lua_xmove doesn't grow the receiving stack.
	if (!lua_checkstack(thread, p_nargs + 1)) {
		luaL_error(p_state, "too many arguments");
	}
	lua_xmove(p_state, thread, p_nargs + 1);

	budget_exhausted = false;
	memory_limit_reached = false;
	allocation_charge_remainder = 0;
	lua_sethook(thread, _budget_hook, LUA_MASKCOUNT, int(instruction_budget));
	running = true;
	running_thread = thread;
	int nresults = 0;
	const int status = lua_resume(thread, p_state, p_nargs, &nresults);
	running = false;
	running_thread = nullptr;

	if (status != LUA_OK || budget_exhausted || memory_limit_reached) {
		r_failure = _describe_failure(thread, status);
		lua_pop(p_state, 1);
		return false;
	}
	luaL_checkstack(p_state, 2, nullptr);
	if (nresults == 0) {
		lua_pushnil(p_state);
	} else {
		lua_pop(thread, nresults - 1);
		lua_xmove(thread, p_state, 1);
	}
	lua_remove(p_state, -2);
	return true;
}

String LuaSandbox::_describe_failure(lua_State *p_thread, int p_status) {
	String message;
	if (memory_limit_reached) {
		message = vformat("went over its memory limit of %d bytes", memory_limit);
	} else if (budget_exhausted) {
		message = vformat("ran past its instruction budget of %d", instruction_budget);
	} else {
		message = error_object_text(p_thread, -1);
	}
	// The thread's stack is left as it failed, so the traceback shows where.
	const CharString text = message.utf8();
	luaL_traceback(L, p_thread, text.get_data(), 0);
	const String traceback = error_object_text(L, -1);
	lua_pop(L, 1);
	return traceback;
}

void LuaSandbox::_fail(const String &p_message) {
	state = State::FAILED;
	error = p_message;
	// Nothing runs in a failed sandbox again, so its memory goes now.
	lua_close(L);
	L = nullptr;
}

// print(...): Lua's print, tostring and tabs included, emitted as printed.
int LuaSandbox::_print(lua_State *p_state) {
	const int argc = lua_gettop(p_state);
	luaL_Buffer buffer;
	luaL_buffinit(p_state, &buffer);
	for (int i = 1; i <= argc; i++) {
		if (i > 1) {
			luaL_addchar(&buffer, '\t');
		}
		// Runs __tostring inside the script's run, under its budget.
		luaL_tolstring(p_state, i, nullptr);
		luaL_addvalue(&buffer);
	}
	luaL_pushresult(&buffer);
	size_t length = 0;
	const char *text = lua_tolstring(p_state, -1, &length);
	LuaSandbox *sandbox = _from_state(p_state);
	sandbox->in_host_function = true;
	sandbox->emit_signal("printed", String::utf8(text, int(length)));
	sandbox->in_host_function = false;
	return 0;
}

int LuaSandbox::_host_function_closure(lua_State *p_state) {
	return _from_state(p_state)->_call_host_function(p_state, int(lua_tointeger(p_state, lua_upvalueindex(1))));
}

int LuaSandbox::_call_host_function(lua_State *p_state, int p_index) {
	// Copies: a host function may not reach set_function(), but these must
	// outlive any reallocation all the same.
	const String path = host_functions[p_index].path;
	Variant callable = host_functions[p_index].callable;

	const int argc = lua_gettop(p_state);
	LocalVector<Variant> args;
	args.resize(argc);
	LocalVector<const Variant *> argv;
	argv.resize(argc);
	int values = 0;
	for (int i = 0; i < argc; i++) {
		args[i] = _to_variant(p_state, i + 1, 0, values);
		argv[i] = &args[i];
	}

	Variant result;
	GDExtensionCallError call_error;
	in_host_function = true;
	host_error = String();
	callable.callp("call", argv.ptr(), argc, result, call_error);
	in_host_function = false;

	if (call_error.error != GDEXTENSION_CALL_OK) {
		const CharString message = vformat("%s: %s", path, describe_call_error(call_error, argc)).utf8();
		return luaL_error(p_state, "%s", message.get_data());
	}
	if (!host_error.is_empty()) {
		const CharString message = vformat("%s: %s", path, host_error).utf8();
		host_error = String();
		return luaL_error(p_state, "%s", message.get_data());
	}
	_push_variant(p_state, result);
	return 1;
}

Variant LuaSandbox::_to_variant(lua_State *p_state, int p_index, int p_depth, int &r_values) {
	if (++r_values > MAX_PLAIN_VALUES) {
		luaL_error(p_state, "data passed to the host can't hold more than %d values", MAX_PLAIN_VALUES);
	}
	switch (lua_type(p_state, p_index)) {
		case LUA_TNIL:
			return Variant();
		case LUA_TBOOLEAN:
			return bool(lua_toboolean(p_state, p_index));
		case LUA_TNUMBER:
			if (lua_isinteger(p_state, p_index)) {
				return int64_t(lua_tointeger(p_state, p_index));
			}
			return double(lua_tonumber(p_state, p_index));
		case LUA_TSTRING: {
			size_t length = 0;
			const char *text = lua_tolstring(p_state, p_index, &length);
			return String::utf8(text, int(length));
		}
		case LUA_TTABLE:
			break;
		default:
			luaL_error(p_state, "%s values can't be passed to the host", luaL_typename(p_state, p_index));
	}
	if (p_depth >= MAX_TABLE_DEPTH) {
		luaL_error(p_state, "tables passed to the host can't nest deeper than %d", MAX_TABLE_DEPTH);
	}
	// Raw reads only: a metamethod here would run outside the budget.
	const int table = lua_absindex(p_state, p_index);
	luaL_checkstack(p_state, 3, nullptr);

	// Keys exactly 1..n make an Array; any other keys a Dictionary. An empty
	// table is an empty Array.
	const lua_Integer length = lua_Integer(lua_rawlen(p_state, table));
	lua_Integer keys = 0;
	bool sequence = true;
	lua_pushnil(p_state);
	while (lua_next(p_state, table)) {
		lua_pop(p_state, 1);
		keys++;
		if (!lua_isinteger(p_state, -1) || lua_tointeger(p_state, -1) < 1 || lua_tointeger(p_state, -1) > length) {
			sequence = false;
			lua_pop(p_state, 1);
			break;
		}
	}
	if (sequence && keys == length) {
		Array array;
		array.resize(length);
		for (lua_Integer i = 1; i <= length; i++) {
			lua_rawgeti(p_state, table, i);
			array[i - 1] = _to_variant(p_state, -1, p_depth + 1, r_values);
			lua_pop(p_state, 1);
		}
		return array;
	}
	Dictionary dictionary;
	lua_pushnil(p_state);
	while (lua_next(p_state, table)) {
		const Variant key = _to_variant(p_state, -2, p_depth + 1, r_values);
		dictionary[key] = _to_variant(p_state, -1, p_depth + 1, r_values);
		lua_pop(p_state, 1);
	}
	return dictionary;
}

void LuaSandbox::_push_variant(lua_State *p_state, const Variant &p_value) {
	luaL_checkstack(p_state, 3, nullptr);
	switch (p_value.get_type()) {
		case Variant::NIL:
			lua_pushnil(p_state);
			return;
		case Variant::BOOL:
			lua_pushboolean(p_state, bool(p_value));
			return;
		case Variant::INT:
			lua_pushinteger(p_state, int64_t(p_value));
			return;
		case Variant::FLOAT:
			lua_pushnumber(p_state, double(p_value));
			return;
		case Variant::STRING:
		case Variant::STRING_NAME: {
			const CharString text = String(p_value).utf8();
			lua_pushlstring(p_state, text.get_data(), text.length());
			return;
		}
		case Variant::DICTIONARY: {
			const Dictionary dictionary = p_value;
			const Array keys = dictionary.keys();
			lua_createtable(p_state, 0, int(keys.size()));
			for (int64_t i = 0; i < keys.size(); i++) {
				_push_variant(p_state, keys[i]);
				_push_variant(p_state, dictionary[keys[i]]);
				lua_rawset(p_state, -3);
			}
			return;
		}
		case Variant::ARRAY:
		case Variant::PACKED_BYTE_ARRAY:
		case Variant::PACKED_INT32_ARRAY:
		case Variant::PACKED_INT64_ARRAY:
		case Variant::PACKED_FLOAT32_ARRAY:
		case Variant::PACKED_FLOAT64_ARRAY:
		case Variant::PACKED_STRING_ARRAY: {
			const Array array = p_value;
			lua_createtable(p_state, int(array.size()), 0);
			for (int64_t i = 0; i < array.size(); i++) {
				_push_variant(p_state, array[i]);
				lua_rawseti(p_state, -2, i + 1);
			}
			return;
		}
		default: {
			const CharString type = Variant::get_type_name(p_value.get_type()).utf8();
			luaL_error(p_state, "the host can't pass a %s value to a script", type.get_data());
		}
	}
}

void LuaSandbox::set_instruction_budget(int64_t p_budget) {
	ERR_FAIL_COND_MSG(p_budget < 1 || p_budget > INT_MAX, "LuaSandbox: the instruction budget must be between 1 and 2^31 - 1.");
	instruction_budget = p_budget;
}

int64_t LuaSandbox::get_instruction_budget() const {
	return instruction_budget;
}

void LuaSandbox::set_memory_limit(int64_t p_bytes) {
	ERR_FAIL_COND_MSG(p_bytes < 1, "LuaSandbox: the memory limit must be positive.");
	memory_limit = p_bytes;
}

int64_t LuaSandbox::get_memory_limit() const {
	return memory_limit;
}

int64_t LuaSandbox::get_memory_used() const {
	return memory_used;
}

void LuaSandbox::set_function(const String &p_path, const Callable &p_callable) {
	ERR_FAIL_COND_MSG(in_host_function, "LuaSandbox: a host function can't define host functions.");
	ERR_FAIL_COND_MSG(state == State::FAILED, "LuaSandbox: the script has failed.");
	const PackedStringArray parts = p_path.split(".");
	const int index = int(host_functions.size());
	host_functions.push_back({ p_path, p_callable });
	String failure;
	const bool defined = _protected([&](lua_State *p_state) {
		lua_pushglobaltable(p_state);
		for (int64_t i = 0; i < parts.size() - 1; i++) {
			const CharString part = parts[i].utf8();
			lua_pushlstring(p_state, part.get_data(), part.length());
			const int type = lua_rawget(p_state, -2);
			if (type == LUA_TNIL) {
				lua_pop(p_state, 1);
				lua_newtable(p_state);
				lua_pushlstring(p_state, part.get_data(), part.length());
				lua_pushvalue(p_state, -2);
				lua_rawset(p_state, -4);
			} else if (type != LUA_TTABLE) {
				luaL_error(p_state, "'%s' is not a table", part.get_data());
			}
			lua_remove(p_state, -2);
		}
		const CharString name = parts[parts.size() - 1].utf8();
		lua_pushlstring(p_state, name.get_data(), name.length());
		lua_pushinteger(p_state, index);
		lua_pushcclosure(p_state, _host_function_closure, 1);
		lua_rawset(p_state, -3);
		lua_pop(p_state, 1);
	},
			failure);
	ERR_FAIL_COND_MSG(!defined, vformat("LuaSandbox: can't define %s: %s", p_path, failure));
}

bool LuaSandbox::load_script(const String &p_source, const String &p_chunk_name) {
	ERR_FAIL_COND_V_MSG(in_host_function, false, "LuaSandbox: a host function can't load a script.");
	ERR_FAIL_COND_V_MSG(state != State::EMPTY, false, "LuaSandbox: a sandbox runs one script, and this one has had one.");
	const Ref<LuaSandbox> keep_alive(this);
	const CharString source = p_source.utf8();
	// '@' makes messages name the chunk as a file: "launchpad.lua:12: ...".
	const CharString chunk_name = ("@" + p_chunk_name).utf8();
	String failure;
	String error_text;
	const bool ran = _protected([&](lua_State *p_state) {
		// Compiling counts against the memory limit, but not the budget.
		memory_limit_reached = false;
		running = true;
		const int status = luaL_loadbufferx(p_state, source.get_data(), source.length(), chunk_name.get_data(), "t");
		running = false;
		if (status != LUA_OK) {
			failure = memory_limit_reached ? vformat("went over its memory limit of %d bytes", memory_limit)
										   : error_object_text(p_state, -1);
			lua_pop(p_state, 1);
			return;
		}
		if (!_run(p_state, 0, failure)) {
			return;
		}
		if (!lua_istable(p_state, -1)) {
			failure = vformat("the script must return a table, not %s", luaL_typename(p_state, -1));
			lua_pop(p_state, 1);
			return;
		}
		module_ref = luaL_ref(p_state, LUA_REGISTRYINDEX);
	},
			error_text);
	if (!ran) {
		failure = error_text;
	}
	if (!failure.is_empty()) {
		_fail(failure);
		return false;
	}
	state = State::LOADED;
	return true;
}

bool LuaSandbox::has_function(const String &p_name) {
	ERR_FAIL_COND_V_MSG(in_host_function, false, "LuaSandbox: a host function can't call back into its script.");
	ERR_FAIL_COND_V_MSG(state != State::LOADED, false, "LuaSandbox: no script is loaded.");
	const CharString name = p_name.utf8();
	bool is_function = false;
	String error_text;
	const bool read = _protected([&](lua_State *p_state) {
		lua_rawgeti(p_state, LUA_REGISTRYINDEX, module_ref);
		lua_pushlstring(p_state, name.get_data(), name.length());
		is_function = lua_rawget(p_state, -2) == LUA_TFUNCTION;
		lua_pop(p_state, 2);
	},
			error_text);
	ERR_FAIL_COND_V_MSG(!read, false, vformat("LuaSandbox: can't read %s: %s", p_name, error_text));
	return is_function;
}

Variant LuaSandbox::get_value(const String &p_name) {
	ERR_FAIL_COND_V_MSG(in_host_function, Variant(), "LuaSandbox: a host function can't call back into its script.");
	ERR_FAIL_COND_V_MSG(state != State::LOADED, Variant(), "LuaSandbox: no script is loaded.");
	const CharString name = p_name.utf8();
	Variant value;
	String error_text;
	const bool read = _protected([&](lua_State *p_state) {
		lua_rawgeti(p_state, LUA_REGISTRYINDEX, module_ref);
		lua_pushlstring(p_state, name.get_data(), name.length());
		lua_rawget(p_state, -2);
		int values = 0;
		value = _to_variant(p_state, -1, 0, values);
		lua_pop(p_state, 2);
	},
			error_text);
	if (!read) {
		// The script's module holds something that isn't plain data.
		_fail(vformat("its %s: %s", p_name, error_text));
		return Variant();
	}
	return value;
}

bool LuaSandbox::call_function(const String &p_name, const Array &p_args) {
	ERR_FAIL_COND_V_MSG(in_host_function, false, "LuaSandbox: a host function can't call back into its script.");
	ERR_FAIL_COND_V_MSG(state != State::LOADED, false, "LuaSandbox: no script is loaded.");
	const Ref<LuaSandbox> keep_alive(this);
	const CharString name = p_name.utf8();
	bool missing = false;
	String failure;
	String error_text;
	const bool ran = _protected([&](lua_State *p_state) {
		lua_rawgeti(p_state, LUA_REGISTRYINDEX, module_ref);
		lua_pushlstring(p_state, name.get_data(), name.length());
		const int type = lua_rawget(p_state, -2);
		lua_remove(p_state, -2);
		if (type != LUA_TFUNCTION) {
			missing = true;
			lua_pop(p_state, 1);
			return;
		}
		luaL_checkstack(p_state, int(p_args.size()) + 1, nullptr);
		for (int64_t i = 0; i < p_args.size(); i++) {
			_push_variant(p_state, p_args[i]);
		}
		if (_run(p_state, int(p_args.size()), failure)) {
			lua_pop(p_state, 1);
		}
	},
			error_text);
	ERR_FAIL_COND_V_MSG(missing, false, vformat("LuaSandbox: the script has no function %s; check has_function() first.", p_name));
	if (!ran) {
		failure = error_text;
	}
	if (!failure.is_empty()) {
		_fail(failure);
		return false;
	}
	return true;
}

void LuaSandbox::raise_error(const String &p_message) {
	ERR_FAIL_COND_MSG(!in_host_function, "LuaSandbox: raise_error() is for a host function the script is calling.");
	host_error = p_message;
}

String LuaSandbox::get_error() const {
	return error;
}

void LuaSandbox::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_instruction_budget", "budget"), &LuaSandbox::set_instruction_budget);
	ClassDB::bind_method(D_METHOD("get_instruction_budget"), &LuaSandbox::get_instruction_budget);
	ClassDB::bind_method(D_METHOD("set_memory_limit", "bytes"), &LuaSandbox::set_memory_limit);
	ClassDB::bind_method(D_METHOD("get_memory_limit"), &LuaSandbox::get_memory_limit);
	ClassDB::bind_method(D_METHOD("get_memory_used"), &LuaSandbox::get_memory_used);
	ClassDB::bind_method(D_METHOD("set_function", "path", "callable"), &LuaSandbox::set_function);
	ClassDB::bind_method(D_METHOD("load_script", "source", "chunk_name"), &LuaSandbox::load_script);
	ClassDB::bind_method(D_METHOD("has_function", "name"), &LuaSandbox::has_function);
	ClassDB::bind_method(D_METHOD("get_value", "name"), &LuaSandbox::get_value);
	ClassDB::bind_method(D_METHOD("call_function", "name", "args"), &LuaSandbox::call_function, DEFVAL(Array()));
	ClassDB::bind_method(D_METHOD("raise_error", "message"), &LuaSandbox::raise_error);
	ClassDB::bind_method(D_METHOD("get_error"), &LuaSandbox::get_error);

	ADD_SIGNAL(MethodInfo("printed", PropertyInfo(Variant::STRING, "text")));

	ADD_PROPERTY(PropertyInfo(Variant::INT, "instruction_budget"), "set_instruction_budget", "get_instruction_budget");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "memory_limit"), "set_memory_limit", "get_memory_limit");
}
