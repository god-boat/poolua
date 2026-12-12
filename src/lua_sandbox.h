#pragma once

#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/templates/local_vector.hpp>
#include <godot_cpp/variant/callable.hpp>
#include <godot_cpp/variant/string.hpp>

struct lua_State;
struct lua_Debug;

namespace godot {

// Runs one untrusted Lua script. The script reaches nothing but the host
// functions given to set_function(), and only plain data crosses between them:
// nil, booleans, numbers, strings, and tables of those, which arrive as Arrays
// or Dictionaries. No Object, Callable or Lua reference ever crosses.
//
// The script's chunk returns a table, its module. The host calls the module's
// functions with call_function() and reads its values with get_value(). Each
// run of the script (the chunk, then each call) has an instruction budget and
// the whole state a memory limit. A script that runs past either, or raises an
// error, fails: get_error() describes it and the sandbox refuses further calls.
// The script's print() emits printed.
class LuaSandbox : public RefCounted {
	GDCLASS(LuaSandbox, RefCounted)

public:
	LuaSandbox();
	~LuaSandbox() override;

	void set_instruction_budget(int64_t p_budget);
	int64_t get_instruction_budget() const;
	void set_memory_limit(int64_t p_bytes);
	int64_t get_memory_limit() const;
	int64_t get_memory_used() const;

	void set_function(const String &p_path, const Callable &p_callable);
	bool load_script(const String &p_source, const String &p_chunk_name);
	bool has_function(const String &p_name);
	Variant get_value(const String &p_name);
	bool call_function(const String &p_name, const Array &p_args);
	void raise_error(const String &p_message);
	String get_error() const;

protected:
	static void _bind_methods();

private:
	enum class State {
		EMPTY, // No script loaded yet.
		LOADED, // The module is loaded and callable.
		FAILED, // The script failed; error holds why.
	};

	struct HostFunction {
		String path;
		Callable callable;
	};

	lua_State *L = nullptr;
	State state = State::EMPTY;
	String error;
	int module_ref = 0;
	LocalVector<HostFunction> host_functions;

	int64_t instruction_budget = 1000000;
	int64_t memory_limit = 32 * 1024 * 1024;
	int64_t memory_used = 0;

	// Set while the script itself runs (its chunk is compiled, or a coroutine
	// is resumed). Only then do allocations count against the budget and the
	// memory limit; the sandbox's own work between runs never fails on them.
	bool running = false;
	lua_State *running_thread = nullptr;
	int64_t allocation_charge_remainder = 0;
	bool budget_exhausted = false;
	bool memory_limit_reached = false;

	// Set while a host function or a printed handler runs, so a host function
	// can raise_error() and nothing can reach the Lua state mid-run.
	bool in_host_function = false;
	String host_error;

	static void *_allocate(void *p_ud, void *p_ptr, size_t p_old_size, size_t p_new_size);
	static void _budget_hook(lua_State *p_state, lua_Debug *p_debug);
	static int _host_function_closure(lua_State *p_state);
	static int _print(lua_State *p_state);
	static LuaSandbox *_from_state(lua_State *p_state);

	template <typename F>
	bool _protected(F &&p_body, String &r_error);
	void _open_libraries(lua_State *p_state);
	bool _run(lua_State *p_state, int p_nargs, String &r_failure);
	int _call_host_function(lua_State *p_state, int p_index);
	void _fail(const String &p_message);
	String _describe_failure(lua_State *p_thread, int p_status);

	static Variant _to_variant(lua_State *p_state, int p_index, int p_depth, int &r_values);
	static void _push_variant(lua_State *p_state, const Variant &p_value);
};

} // namespace godot
