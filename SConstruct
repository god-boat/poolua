#!/usr/bin/env python
import glob
from SCons.Script import ARGUMENTS

godot_env = SConscript("../gdsion/godot-cpp/SConstruct")
# A clone, so the exception flags below reach only this extension's sources and
# godot-cpp itself is built exactly as gdsion and pooly_midi_io build it.
env = godot_env.Clone()

# Same fix as pooly_audio_io: on posix toolchains (Android) SHOBJSUFFIX is a
# literal ".os" that ignores godot-cpp's build suffix, so debug and release
# objects would share names and clobber each other on every switch.
if env["suffix"] not in env.subst("$SHOBJSUFFIX"):
    env["SHOBJSUFFIX"] = env["suffix"] + env["SHOBJSUFFIX"]

# Lua is compiled as C++ so its errors are C++ exceptions: a Lua error raised
# under the sandbox's C++ frames then runs their destructors, where longjmp
# would skip them. godot-cpp builds without exceptions; this extension needs them.
if env.get("is_msvc", False):
    env["CPPDEFINES"] = [d for d in env["CPPDEFINES"] if d != ("_HAS_EXCEPTIONS", 0)]
    env.Append(CXXFLAGS=["/EHsc"])
else:
    env["CXXFLAGS"] = [f for f in env["CXXFLAGS"] if f != "-fno-exceptions"]
    env.Append(CXXFLAGS=["-fexceptions"])

outpath = ARGUMENTS.get("outpath", "../bin")


def add_source_files(self, sources, files):
    dir_path = self.Dir(".").abspath
    for path in sorted(glob.glob(dir_path + "/" + files)):
        obj = self.StaticObject(path) if self["platform"] == "ios" else self.SharedObject(path)
        sources.append(obj)


env.__class__.add_source_files = add_source_files

env.Append(CPPPATH=["#src/", "#thirdparty/lua/"])

if env["platform"] == "android":
    # 16 KB page alignment, required for Android 15+ devices.
    env.Append(LINKFLAGS=["-Wl,-z,max-page-size=16384"])

env.library_sources = []

Export("env")

SConscript("src/SCsub")

if env["target"] in ["editor", "template_debug"]:
    doc_data = env.GodotCPPDocData("src/gen/doc_data.gen.cpp", source=Glob("doc_classes/*.xml"))
    env.library_sources.append(doc_data)

if env["platform"] == "macos":
    library = env.SharedLibrary(
        "{}/{}.{}.{}.framework/{}.{}.{}".format(
            outpath, "libpooly_lua", env["platform"], env["target"],
            "libpooly_lua", env["platform"], env["target"]
        ),
        source=env.library_sources,
    )
elif env["platform"] == "ios":
    ios_variant = ".simulator" if env["ios_simulator"] else ""
    library = env.StaticLibrary(
        "{}/{}.ios.{}{}.a".format(outpath, "libpooly_lua", env["target"], ios_variant),
        source=env.library_sources,
    )
else:
    library = env.SharedLibrary(
        "{}/{}{}{}".format(outpath, "libpooly_lua", env["suffix"], env["SHLIBSUFFIX"]),
        source=env.library_sources,
    )

Default(library)
