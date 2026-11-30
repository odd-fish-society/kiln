// KW: composing workspaces (spec §6.10): a workspace inside another builds as
// part of it - its plugins and targets join, its helpers stay its own, a
// consumer's plugin of the same name stands in for its own, a dependency's
// wrapper gives way to any other plugin of its name, an included workspace
// includes its own (from a folder or a dependency, each workspace once), and
// `extend` appends the consumer's settings to its modules.
#include "hamr/test.h"

#include "core/util.h"
#include "test_util.h"

using namespace kiln::testutil;

namespace {

int sh(const fs::path& dir, const std::vector<std::string>& argv, std::string* out = nullptr) {
    std::string sink;
    return kiln::util::run_process(argv, dir, out ? out : &sink,
                                   {{"GIT_AUTHOR_NAME", "t"}, {"GIT_AUTHOR_EMAIL", "t@t"},
                                    {"GIT_COMMITTER_NAME", "t"}, {"GIT_COMMITTER_EMAIL", "t@t"}});
}

// A repository holding a C library returning `value`; returns the commit.
std::string commit_lib(const fs::path& repo, int value) {
    fs::create_directories(repo);
    if (!fs::exists(repo / ".git"))
        sh(repo, {"git", "init", "-q"});
    write_tree(repo, {{"include/lib.h", "int lib_value(void);\n"},
                      {"src/lib.c", "int lib_value(void) { return " + std::to_string(value) + "; }\n"}});
    sh(repo, {"git", "add", "."});
    sh(repo, {"git", "commit", "-q", "-m", "v" + std::to_string(value)});
    std::string head;
    sh(repo, {"git", "rev-parse", "HEAD"}, &head);
    return std::string(kiln::util::trim(head));
}

// A library workspace, as its own repository would hold it: `libw/core`
// (returning core_value() = LIBW_BASE + lib_value()), a `libw_tool` target, a
// build/flags helper of its own, and the dependency `lib` with its wrapper.
std::map<std::string, std::string> lib_workspace(const std::string& git, const std::string& commit) {
    return {
        {"kiln.workspace.cluau", "workspace \"libw\" { strict_globs = true }\n"
                                 "dependency \"lib\" { git = \"" + git + "\", commit = \"" + commit + "\" }\n"},
        {"build/flags.cluau", "return { defines = { \"LIBW_BASE=100\" } }\n"},
        {"build/libw_tool.target.cluau",
         "target \"libw_tool\" { platforms = { \"linux\" }, link = { \"libw/tool\" } }\n"},
        {"plugins/lib/plugin.build.cluau",
         "plugin \"lib\" {}\n"
         "c_library \"lib\" { sources = glob(\"dep:lib/src/*.c\"), public_includes = { \"dep:lib/include\" } }\n"},
        {"plugins/libw/plugin.build.cluau",
         "plugin \"libw\" { public_deps = { \"lib\" } }\n"
         "const flags = require \"build/flags\"\n"
         "module \"core\" { sources = { \"src/core.cpp\" }, public_includes = { \"include\" },\n"
         "    private_defines = flags.defines, deps = { private = { \"lib/lib\" } } }\n"
         "module \"tool\" { sources = { \"src/tool.cpp\" }, deps = { private = { \"libw/core\" } } }\n"},
        {"plugins/libw/include/core.h", "int core_value();\n"},
        {"plugins/libw/src/core.cpp",
         "#include \"core.h\"\nextern \"C\" {\n#include \"lib.h\"\n}\n"
         "#ifndef EXTRA\n#define EXTRA 0\n#endif\n"
         "int core_value() { return LIBW_BASE + lib_value() + EXTRA; }\n"},
        {"plugins/libw/src/tool.cpp", "#include \"core.h\"\nint main() { return core_value() % 256; }\n"},
    };
}

// The consumer: `app` returns core_value() - 100, and its build/flags says
// something else entirely (an included helper must not resolve to it).
std::map<std::string, std::string> consumer(const std::string& extra_ws = "", const std::string& extra_app = "") {
    return {
        {"kiln.workspace.cluau",
         "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/libw\" } }" + extra_ws + " }\n"},
        {"build/flags.cluau", "return { defines = { \"LIBW_BASE=0\" } }\n"},
        {"build/app.target.cluau", "target \"app\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"},
        {"plugins/app/plugin.build.cluau",
         "plugin \"app\" { public_deps = { \"libw\" } }\n"
         "module \"main\" { sources = { \"src/main.cpp\" }, deps = { private = { \"libw/core\" } } }\n" + extra_app},
        {"plugins/app/src/main.cpp", "#include \"core.h\"\nint main() { return core_value() - 100; }\n"},
    };
}

std::vector<std::string> build(const std::vector<std::string>& targets) {
    std::vector<std::string> a = {"build", "--progress=plain", "--workspace", "."};
    a.insert(a.end(), targets.begin(), targets.end());
    return a;
}

int run_bin(const fs::path& ws, const std::string& name) {
    std::string out;
    return kiln::util::run_process({(ws / ".kiln/out/linux-dev/bin" / name).string()}, ws, &out);
}

} // namespace

TEST_CASE("KW.1 an included workspace's plugins, targets and dependencies join; its helpers stay its own") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer());
    write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), commit));

    auto r = run_kiln(ws, build({"app", "libw_tool"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 7);        // LIBW_BASE came from libw's own build/flags
    CHECK(run_bin(ws, "libw_tool") == 107); // the included target, built from the consumer
    // The dependency went into the consumer's store, never a nested one.
    CHECK(fs::is_symlink(ws / ".kiln/deps/lib"));
    CHECK(!fs::exists(ws / "libs/libw/.kiln"));

    // Nothing reruns; an edit to the included helper re-expands and rebuilds core.
    auto again = run_kiln(ws, build({"app"}));
    REQUIRE(again.code == 0);
    CHECK(count_executed(again.out) == 0);
    write_tree(ws / "libs/libw", {{"build/flags.cluau", "return { defines = { \"LIBW_BASE=110\" } }\n"}});
    REQUIRE(run_kiln(ws, build({"app"})).code == 0);
    CHECK(run_bin(ws, "app") == 17);

    // The library still builds alone, from its own folder.
    auto alone = run_kiln(ws / "libs/libw", {"build", "--progress=plain", "libw_tool"});
    INFO(alone.out);
    CHECK(alone.code == 0);
}

TEST_CASE("KW.2 the consumer's plugin of the same name stands in, and its dependency isn't fetched") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer());
    write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), commit));
    // The consumer's own `lib`: a plain library returning 3.
    write_tree(ws, {{"plugins/lib/plugin.build.cluau",
                     "plugin \"lib\" {}\nc_library \"lib\" { sources = { \"lib.c\" }, public_includes = { \"inc\" } }\n"},
                    {"plugins/lib/lib.c", "int lib_value(void) { return 3; }\n"},
                    {"plugins/lib/inc/lib.h", "int lib_value(void);\n"}});
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 3);
    CHECK(!fs::exists(ws / ".kiln/deps/lib"));
    CHECK(r.out.find("fetching") == std::string::npos);
}

TEST_CASE("KW.3 duplicates between included workspaces, and bad includes, are errors") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto lib = lib_workspace((tmp.path / "up").string(), commit);
    {
        auto ws = tmp.path / "two";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau",
                         "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/libw\" }, "
                         "{ path = \"libs/again\" } } }\n"}});
        write_tree(ws / "libs/libw", lib);
        write_tree(ws / "libs/again", lib);
        // Two wrappers of `lib` are no duplicate (KW.11); two `libw` plugins are.
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("duplicate plugin 'libw'") != std::string::npos);
        CHECK(r.out.find("libs/libw/plugins/libw/plugin.build.cluau") != std::string::npos);
        CHECK(r.out.find("libs/again/plugins/libw/plugin.build.cluau") != std::string::npos);
    }
    {
        auto ws = tmp.path / "target";
        write_tree(ws, consumer());
        write_tree(ws, {{"build/libw_tool.target.cluau",
                         "target \"libw_tool\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"}});
        write_tree(ws / "libs/libw", lib);
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("duplicate target 'libw_tool'") != std::string::npos);
    }
    {
        auto ws = tmp.path / "missing";
        write_tree(ws, consumer());
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("libs/libw holds no kiln.workspace.cluau") != std::string::npos);
    }
    {
        auto ws = tmp.path / "outside";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { workspaces = { { path = \"../x\" } } }\n"}});
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("must be a folder inside the workspace") != std::string::npos);
    }
}

TEST_CASE("KW.4 a dependency pinned differently by the consumer warns, and the consumer's pin is used") {
    TempDir tmp;
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto c9 = commit_lib(tmp.path / "up", 9);
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer());
    write_tree(ws, {{"kiln.workspace.cluau",
                     "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/libw\" } } }\n"
                     "dependency \"lib\" { git = \"" + (tmp.path / "up").string() + "\", commit = \"" + c9 + "\" }\n"}});
    write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), c7));
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(r.out.find("dependency 'lib' is pinned at " + c9.substr(0, 12)) != std::string::npos);
    CHECK(run_bin(ws, "app") == 9);
}

TEST_CASE("KW.5 extend appends the consumer's settings to an included module") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer("", "extend \"libw/core\" { private_defines = { \"EXTRA=20\" } }\n"));
    write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), commit));
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 27);

    // Two extensions both apply; dropping one recompiles core.
    write_tree(ws, consumer("", "extend \"libw/core\" { private_defines = { \"EXTRA=20\" } }\n"
                                "extend \"libw/core\" { flags = { \"-DUNUSED_BY_CODE=1\" } }\n"));
    REQUIRE(run_kiln(ws, build({"app"})).code == 0);
    write_tree(ws, consumer());
    REQUIRE(run_kiln(ws, build({"app"})).code == 0);
    CHECK(run_bin(ws, "app") == 7);

    // A module that doesn't exist, or a bad name, is an error.
    write_tree(ws, consumer("", "extend \"libw/nope\" { flags = { \"-g\" } }\n"));
    auto missing = run_kiln(ws, build({"app"}));
    CHECK(missing.code != 0);
    CHECK(missing.out.find("plugin 'libw' has no module 'nope'") != std::string::npos);
    write_tree(ws, consumer("", "extend \"nowhere/core\" { flags = { \"-g\" } }\n"));
    auto unknown = run_kiln(ws, build({"app"}));
    CHECK(unknown.code != 0);
    CHECK(unknown.out.find("no plugin 'nowhere'") != std::string::npos);
    write_tree(ws, consumer("", "extend \"core\" { flags = { \"-g\" } }\n"));
    auto bad = run_kiln(ws, build({"app"}));
    CHECK(bad.code != 0);
    CHECK(bad.out.find("name a module as \"plugin/module\"") != std::string::npos);
}

TEST_CASE("KW.6 an included workspace's plugins join the layer it names") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto ws = tmp.path / "ws";
    auto files = consumer();
    files["kiln.workspace.cluau"] =
        "workspace \"c\" { strict_globs = true,\n"
        "    plugin_roots = { { path = \"third\", layer = \"low\" }, { path = \"plugins\", layer = \"high\" } },\n"
        "    workspaces = { { path = \"libs/libw\", layer = \"low\" } } }\n";
    write_tree(ws, files);
    write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), commit));
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 7);
    auto listing = run_kiln(ws, {"plugins", "--target", "app", "--workspace", "."});
    CHECK(listing.out.find("libw") != std::string::npos);

    // A layer no plugin root declares, or none at all in a layered
    // workspace, is an error.
    files["kiln.workspace.cluau"] =
        "workspace \"c\" { plugin_roots = { { path = \"plugins\", layer = \"high\" } },\n"
        "    workspaces = { { path = \"libs/libw\", layer = \"nope\" } } }\n";
    write_tree(ws, files);
    auto bad = run_kiln(ws, build({"app"}));
    CHECK(bad.code != 0);
    CHECK(bad.out.find("names layer 'nope', which no plugin root declares") != std::string::npos);
    files["kiln.workspace.cluau"] =
        "workspace \"c\" { plugin_roots = { { path = \"plugins\", layer = \"high\" } },\n"
        "    workspaces = { { path = \"libs/libw\" } } }\n";
    write_tree(ws, files);
    auto unlayered = run_kiln(ws, build({"app"}));
    CHECK(unlayered.code != 0);
    CHECK(unlayered.out.find("needs a layer") != std::string::npos);
}

TEST_CASE("KW.7 kiln check checks the consumer's manifests, not an included workspace's") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer());
    auto lib = lib_workspace((tmp.path / "up").string(), commit);
    // A type error in the library's manifest is its own repository's to find.
    lib["plugins/libw/plugin.build.cluau"] += "module \"odd\" { sources = {}, cpp_std = 20 }\n";
    write_tree(ws / "libs/libw", lib);
    auto r = run_kiln(ws, {"check", "--workspace", "."});
    INFO(r.out);
    CHECK(r.code == 0);
    CHECK(r.out.find("libs/libw") == std::string::npos);
    CHECK(r.out.find("0 error(s)") != std::string::npos);
    // The library's own check finds it.
    auto own = run_kiln(ws / "libs/libw", {"check"});
    CHECK(own.code != 0);
    CHECK(own.out.find("plugins/libw/plugin.build.cluau") != std::string::npos);
}

TEST_CASE("KW.8 one module built for two variants keeps a precompiled header per variant") {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, {
        {"kiln.workspace.cluau", "workspace \"p\" { strict_globs = true }\n"},
        {"build/a.target.cluau", "target \"a\" { platforms = { \"linux\" }, link = { \"m/main\" } }\n"},
        {"build/b.target.cluau",
         "target \"b\" { platforms = { \"linux\" }, link = { \"m/main\" }, features = { flavor = \"b\" } }\n"},
        {"plugins/m/plugin.build.cluau",
         "plugin \"m\" {}\n"
         "module \"main\" { sources = { \"main.cpp\" }, pch = \"pch.h\",\n"
         "    private_defines = { config.features.flavor == \"b\" && \"FLAVOR=2\" || \"FLAVOR=1\" } }\n"},
        {"plugins/m/pch.h", "#pragma once\n#include <vector>\n"},
        {"plugins/m/main.cpp", "#include \"pch.h\"\nint main() { return FLAVOR; }\n"},
    });
    auto r = run_kiln(ws, build({"a", "b"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "a") == 1);
    CHECK(run_bin(ws, "b") == 2);
    int variants = 0;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(ws / ".kiln/out/linux-dev/pch/m/main", ec))
        if (e.is_directory(ec))
            ++variants;
    CHECK(variants == 2);
}

namespace {

// One workspace (an extension needs no composition): `lib` uses its plugin's
// default include folder, and `app` extends it.
std::map<std::string, std::string> extended(const std::string& app_extra) {
    return {
        {"kiln.workspace.cluau", "workspace \"x\" { strict_globs = true }\n"},
        {"build/app.target.cluau", "target \"app\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"},
        {"plugins/base/plugin.build.cluau", "plugin \"base\" {}\nmodule \"base\" { sources = { \"src/base.cpp\" } }\n"},
        {"plugins/base/include/base.h", "int base_value();\n"},
        {"plugins/base/src/base.cpp", "#include \"base.h\"\nint base_value() { return 1; }\n"},
        {"plugins/lib/plugin.build.cluau",
         "plugin \"lib\" { public_deps = { \"base\" } }\n"
         "module \"lib\" { sources = { \"src/lib.cpp\" } }\n"
         "c_library \"clib\" { sources = { \"src/clib.c\" } }\n"},
        {"plugins/lib/include/lib.h", "int lib_value();\nextern \"C\" int clib_value(void);\n"},
        {"plugins/lib/src/lib.cpp",
         "#include \"lib.h\"\n#ifdef WITH_BASE\n#include \"base.h\"\nint lib_value() { return 2 + base_value(); }\n"
         "#else\nint lib_value() { return 2; }\n#endif\n"},
        {"plugins/lib/src/clib.c", "#ifndef CLIB_PRIVATE\n#define CLIB_PRIVATE 0\n#endif\n"
                                   "int clib_value(void) { return CLIB_PRIVATE; }\n"},
        {"plugins/zzz/plugin.build.cluau", "plugin \"zzz\" {}\nmodule \"zzz\" { sources = { \"zzz.cpp\" } }\n"},
        {"plugins/zzz/zzz.cpp", "int zzz_value() { return 4; }\n"},
        {"plugins/app/plugin.build.cluau",
         "plugin \"app\" { public_deps = { \"lib\", \"zzz\" } }\n"
         "module \"main\" { sources = { \"src/main.cpp\" }, deps = { private = { \"lib/lib\", \"lib/clib\" } } }\n" +
             app_extra},
        {"plugins/app/extra/extra.h", "#define EXTRA_VALUE 10\n"},
        {"plugins/app/src/main.cpp",
         "#include \"lib.h\"\n#ifdef __has_include\n#if __has_include(\"extra.h\")\n#include \"extra.h\"\n#endif\n#endif\n"
         "#ifndef EXTRA_VALUE\n#define EXTRA_VALUE 0\n#endif\n#ifdef CLIB_PRIVATE\n#error a private define leaked\n#endif\n"
         "int main() { return lib_value() + clib_value() + EXTRA_VALUE; }\n"},
    };
}

} // namespace

TEST_CASE("KW.9 an extension only appends: the default include stays, private defines stay private, "
          "and a dependency must be one the plugin already has") {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, extended("extend \"lib/lib\" { public_includes = { \"extra\" } }\n"
                            "extend \"lib/clib\" { private_defines = { \"CLIB_PRIVATE=20\" } }\n"
                            "extend \"lib/lib\" { private_defines = { \"WITH_BASE\" }, deps = { private = { \"base/base\" } } }\n"));
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 3 + 20 + 10);

    // A module relying on its own default include keeps it for its compiles
    // when its plugin's interface has other public includes.
    write_tree(ws, {{"plugins/lib/plugin.build.cluau",
                     "plugin \"lib\" { public_deps = { \"base\" } }\n"
                     "module \"lib\" { sources = { \"src/lib.cpp\" } }\n"
                     "module \"other\" { sources = { \"src/other.cpp\" }, public_includes = { \"include\" } }\n"
                     "c_library \"clib\" { sources = { \"src/clib.c\" } }\n"},
                    {"plugins/lib/src/other.cpp", "int other_value() { return 0; }\n"}});
    write_tree(ws, extended("extend \"lib/lib\" { public_includes = { \"extra\" } }\n"));
    auto own = run_kiln(ws, build({"app"}));
    INFO(own.out);
    REQUIRE(own.code == 0);
    CHECK(run_bin(ws, "app") == 2 + 0 + 10);

    // A dependency on a plugin `lib` doesn't depend on could lower after it.
    write_tree(ws, extended("extend \"lib/lib\" { deps = { private = { \"zzz/zzz\" } } }\n"));
    auto bad = run_kiln(ws, build({"app"}));
    INFO(bad.out);
    CHECK(bad.code != 0);
    CHECK(bad.out.find("plugins/app/plugin.build.cluau:3: extend \"lib/lib\": its dependency 'zzz/zzz' is in plugin "
                       "'zzz', which 'lib' doesn't depend on") != std::string::npos);
    CHECK(bad.out.find("internal") == std::string::npos);

    // A module's dependency on a plugin its own doesn't list says so.
    write_tree(ws, extended(""));
    write_tree(ws, {{"build/aaa.target.cluau", "target \"aaa\" { platforms = { \"linux\" }, link = { \"aaa/main\" } }\n"},
                    {"plugins/aaa/plugin.build.cluau",
                     "plugin \"aaa\" {}\nmodule \"main\" { sources = { \"main.cpp\" }, deps = { private = { \"zzz/zzz\" } } }\n"},
                    {"plugins/aaa/main.cpp", "int main() { return 0; }\n"}});
    auto undeclared = run_kiln(ws, build({"aaa"}));
    INFO(undeclared.out);
    CHECK(undeclared.code != 0);
    CHECK(undeclared.out.find("module 'aaa/main' depends on plugin 'zzz', but plugin 'aaa' doesn't list it in "
                              "public_deps, private_deps or optional_deps") != std::string::npos);
}

TEST_CASE("KW.10 an included folder or plugin root leading outside is refused, and an included workspace "
          "file is an input of its plugins") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 7);
    {
        auto ws = tmp.path / "linked";
        write_tree(ws, consumer());
        write_tree(tmp.path / "outside", lib_workspace((tmp.path / "up").string(), commit));
        fs::create_directories(ws / "libs");
        fs::create_symlink(tmp.path / "outside", ws / "libs/libw");
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("workspaces: 'libs/libw' leads outside the workspace") != std::string::npos);
    }
    {
        auto ws = tmp.path / "roots";
        write_tree(ws, consumer());
        auto lib = lib_workspace((tmp.path / "up").string(), commit);
        lib["kiln.workspace.cluau"] = "workspace \"libw\" { plugin_roots = { { path = \"../../elsewhere\" } } }\n";
        write_tree(ws / "libs/libw", lib);
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("plugin_roots: root path must be relative to its workspace and inside it: '../../elsewhere'") !=
              std::string::npos);
    }
    {
        auto ws = tmp.path / "rootlink";
        write_tree(ws, consumer());
        auto lib = lib_workspace((tmp.path / "up").string(), commit);
        lib["kiln.workspace.cluau"] = "workspace \"libw\" { plugin_roots = { { path = \"roots\" } } }\n";
        write_tree(ws / "libs/libw", lib);
        fs::create_directories(tmp.path / "elsewhere");
        fs::create_symlink(tmp.path / "elsewhere", ws / "libs/libw/roots");
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("plugin_roots: root path must be relative to its workspace and inside it: 'roots'") !=
              std::string::npos);
    }
    {
        auto ws = tmp.path / "input";
        write_tree(ws, consumer());
        write_tree(ws / "libs/libw", lib_workspace((tmp.path / "up").string(), commit));
        REQUIRE(run_kiln(ws, build({"app"})).code == 0);
        // Dropping the dependency the wrapper's `dep:` paths name fails the
        // next build instead of keeping the cached expansion.
        write_tree(ws / "libs/libw", {{"kiln.workspace.cluau", "workspace \"libw\" { strict_globs = true }\n"}});
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("'dep:lib' names dependency 'lib'") != std::string::npos);
    }
}

TEST_CASE("KW.11 an included wrapper of a dependency gives way to another included workspace's plugin of "
          "that name, in either order, and two wrappers share the first one's pin") {
    TempDir tmp;
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto c9 = commit_lib(tmp.path / "up", 9);
    // A workspace holding the real `lib` (returning 5) and depending on nothing.
    const std::map<std::string, std::string> real = {
        {"kiln.workspace.cluau", "workspace \"libr\" { strict_globs = true }\n"},
        {"plugins/lib/plugin.build.cluau",
         "plugin \"lib\" {}\nc_library \"lib\" { sources = { \"lib.c\" }, public_includes = { \"inc\" } }\n"},
        {"plugins/lib/lib.c", "int lib_value(void) { return 5; }\n"},
        {"plugins/lib/inc/lib.h", "int lib_value(void);\n"},
    };
    const std::string up = (tmp.path / "up").string();
    for (const bool real_first : {true, false}) {
        CAPTURE(real_first);
        auto ws = tmp.path / (real_first ? "real-first" : "wrapper-first");
        write_tree(ws, consumer());
        const std::string order = real_first ? "{ path = \"libs/libr\" }, { path = \"libs/libw\" }"
                                             : "{ path = \"libs/libw\" }, { path = \"libs/libr\" }";
        write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { strict_globs = true, workspaces = { " + order +
                                                     " } }\n"}});
        write_tree(ws / "libs/libw", lib_workspace(up, c7));
        write_tree(ws / "libs/libr", real);
        auto r = run_kiln(ws, build({"app", "libw_tool"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 5);
        CHECK(run_bin(ws, "libw_tool") == 105);
        CHECK(!fs::exists(ws / ".kiln/deps/lib"));
        CHECK(r.out.find("fetching") == std::string::npos);
    }
    {
        // Two wrappers of `lib` at different commits: the first is used, and
        // the second's pin is a warning.
        auto ws = tmp.path / "two-wrappers";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau",
                         "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/libw\" }, "
                         "{ path = \"libs/libv\" } } }\n"}});
        write_tree(ws / "libs/libw", lib_workspace(up, c7));
        write_tree(ws / "libs/libv",
                   {{"kiln.workspace.cluau", "workspace \"libv\" { strict_globs = true }\n"
                                             "dependency \"lib\" { git = \"" + up + "\", commit = \"" + c9 + "\" }\n"},
                    {"plugins/lib/plugin.build.cluau",
                     "plugin \"lib\" {}\n"
                     "c_library \"lib\" { sources = glob(\"dep:lib/src/*.c\"), public_includes = { \"dep:lib/include\" } }\n"}});
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 7);
        CHECK(r.out.find("dependency 'lib' is pinned at " + c7.substr(0, 12)) != std::string::npos);
    }
}

namespace {

// A git repository holding `files`, committed; returns the commit.
std::string commit_tree(const fs::path& repo, const std::map<std::string, std::string>& files) {
    fs::create_directories(repo);
    if (!fs::exists(repo / ".git"))
        sh(repo, {"git", "init", "-q"});
    write_tree(repo, files);
    sh(repo, {"git", "add", "-A"});
    sh(repo, {"git", "commit", "-q", "--allow-empty", "-m", "c"});
    std::string head;
    sh(repo, {"git", "rev-parse", "HEAD"}, &head);
    return std::string(kiln::util::trim(head));
}

std::string dependency_decl(const std::string& name, const std::string& git, const std::string& commit) {
    return "dependency \"" + name + "\" { git = \"" + git + "\", commit = \"" + commit + "\" }\n";
}

// A workspace `mid` that includes libw's workspace from its dependency.
std::map<std::string, std::string> mid_workspace(const std::string& name, const std::string& git,
                                                 const std::string& commit) {
    return {{"kiln.workspace.cluau", "workspace \"" + name + "\" { workspaces = { { dependency = \"libw\" } } }\n" +
                                         dependency_decl("libw", git, commit)}};
}

} // namespace

TEST_CASE("KW.12 a workspace entry names a dependency: its workspace is fetched and joins, and builds alone") {
    TempDir tmp;
    const std::string up = (tmp.path / "up").string();
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto libw = commit_tree(tmp.path / "libw", lib_workspace(up, c7));
    auto ws = tmp.path / "ws";
    write_tree(ws, consumer());
    write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { strict_globs = true, workspaces = { { dependency = "
                                             "\"libw\" } } }\n" +
                                                 dependency_decl("libw", (tmp.path / "libw").string(), libw)}});
    auto r = run_kiln(ws, build({"app", "libw_tool"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 7);
    CHECK(run_bin(ws, "libw_tool") == 107);
    CHECK(fs::is_symlink(ws / ".kiln/deps/libw"));
    CHECK(fs::is_symlink(ws / ".kiln/deps/lib")); // libw's own dependency, in the consumer's store

    auto again = run_kiln(ws, build({"app"}));
    REQUIRE(again.code == 0);
    CHECK(count_executed(again.out) == 0);

    // A fresh `kiln fetch` brings in both, as a build does.
    fs::remove_all(ws / ".kiln/deps");
    auto fetched = run_kiln(ws, {"fetch", "--workspace", "."});
    INFO(fetched.out);
    REQUIRE(fetched.code == 0);
    CHECK(fs::is_symlink(ws / ".kiln/deps/libw"));
    CHECK(fs::is_symlink(ws / ".kiln/deps/lib"));

    // A new pin of the dependency, whose workspace pins its own dependency
    // anew, is picked up by the next build.
    auto c9 = commit_lib(tmp.path / "up", 9);
    auto libw9 = commit_tree(tmp.path / "libw", lib_workspace(up, c9));
    write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { strict_globs = true, workspaces = { { dependency = "
                                             "\"libw\" } } }\n" +
                                                 dependency_decl("libw", (tmp.path / "libw").string(), libw9)}});
    auto bumped = run_kiln(ws, build({"app"}));
    INFO(bumped.out);
    REQUIRE(bumped.code == 0);
    CHECK(run_bin(ws, "app") == 9);
}

TEST_CASE("KW.13 an included workspace includes workspaces of its own, in the layer of the entry that brought it") {
    TempDir tmp;
    const std::string up = (tmp.path / "up").string();
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto libw = commit_tree(tmp.path / "libw", lib_workspace(up, c7));
    {
        // mid includes libw from its dependency; the consumer only includes mid.
        auto ws = tmp.path / "dep";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau",
                         "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/mid\" } } }\n"}});
        write_tree(ws / "libs/mid", mid_workspace("mid", (tmp.path / "libw").string(), libw));
        auto r = run_kiln(ws, build({"app", "libw_tool"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 7);
        CHECK(fs::is_symlink(ws / ".kiln/deps/libw"));
        CHECK(!fs::exists(ws / "libs/mid/.kiln"));
    }
    {
        // A nested folder entry, relative to its own workspace.
        auto ws = tmp.path / "folder";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau",
                         "workspace \"c\" { strict_globs = true, workspaces = { { path = \"libs/mid\" } } }\n"}});
        write_tree(ws / "libs/mid",
                   {{"kiln.workspace.cluau", "workspace \"mid\" { workspaces = { { path = \"vendor/libw\" } } }\n"}});
        write_tree(ws / "libs/mid/vendor/libw", lib_workspace(up, c7));
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 7);
        // ... and one leading out of its workspace is refused.
        write_tree(ws / "libs/mid",
                   {{"kiln.workspace.cluau", "workspace \"mid\" { workspaces = { { path = \"../../x\" } } }\n"}});
        auto bad = run_kiln(ws, build({"app"}));
        CHECK(bad.code != 0);
        CHECK(bad.out.find("libs/mid/kiln.workspace.cluau: workspaces: '../../x' must be a folder inside its "
                           "workspace") != std::string::npos);
    }
    {
        // Layers: libw joins mid's layer, so a plugin below it can't use it.
        auto ws = tmp.path / "layers";
        auto files = consumer();
        files["kiln.workspace.cluau"] =
            "workspace \"c\" { strict_globs = true,\n"
            "    plugin_roots = { { path = \"third\", layer = \"low\" }, { path = \"plugins\", layer = \"high\" } },\n"
            "    workspaces = { { path = \"libs/mid\", layer = \"high\" } } }\n";
        write_tree(ws, files);
        write_tree(ws / "libs/mid", mid_workspace("mid", (tmp.path / "libw").string(), libw));
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 7);
        write_tree(ws, {{"third/low/plugin.build.cluau",
                         "plugin \"low\" { public_deps = { \"libw\" } }\n"
                         "module \"m\" { sources = {}, deps = { public = { \"libw/core\" } } }\n"},
                        {"build/low.target.cluau",
                         "target \"low\" { platforms = { \"linux\" }, enable_plugins = { \"low\" }, link = { \"low/m\" } }\n"}});
        auto bad = run_kiln(ws, build({"low"}));
        INFO(bad.out);
        CHECK(bad.code != 0);
        CHECK(bad.out.find("libw") != std::string::npos);
    }
}

TEST_CASE("KW.14 a workspace included again gives way to the first: the consumer's own wins, in either order") {
    TempDir tmp;
    const std::string up = (tmp.path / "up").string();
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto c9 = commit_lib(tmp.path / "up", 9);
    auto libw7 = commit_tree(tmp.path / "libw", lib_workspace(up, c7));
    for (const bool mid_first : {true, false}) {
        CAPTURE(mid_first);
        // The consumer's own libw (its lib at 9), and mid's libw from its
        // dependency (at 7): the consumer's is used, mid's isn't fetched.
        auto ws = tmp.path / (mid_first ? "mid-first" : "own-first");
        write_tree(ws, consumer());
        const std::string order = mid_first ? "{ path = \"libs/mid\" }, { path = \"libs/libw\" }"
                                            : "{ path = \"libs/libw\" }, { path = \"libs/mid\" }";
        write_tree(ws, {{"kiln.workspace.cluau",
                         "workspace \"c\" { strict_globs = true, workspaces = { " + order + " } }\n"}});
        write_tree(ws / "libs/libw", lib_workspace(up, c9));
        write_tree(ws / "libs/mid", mid_workspace("mid", (tmp.path / "libw").string(), libw7));
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 9);
        CHECK(!fs::exists(ws / ".kiln/deps/libw"));
    }
    {
        // Two nested includes of libw at different commits: the first is
        // used, and the second pin is a warning.
        auto libw9 = commit_tree(tmp.path / "libw", lib_workspace(up, c9));
        auto ws = tmp.path / "two";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { strict_globs = true, workspaces = { "
                                                 "{ path = \"libs/a\" }, { path = \"libs/b\" } } }\n"}});
        write_tree(ws / "libs/a", mid_workspace("a", (tmp.path / "libw").string(), libw7));
        write_tree(ws / "libs/b", mid_workspace("b", (tmp.path / "libw").string(), libw9));
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 7);
        CHECK(r.out.find("workspace 'libw' is included at " + libw7.substr(0, 12)) != std::string::npos);
    }
    {
        // The consumer's libw a git checkout at another commit than mid's pin:
        // a warning, and the consumer's is used.
        auto ws = tmp.path / "checkout";
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau", "workspace \"c\" { strict_globs = true, workspaces = { "
                                                 "{ path = \"libs/libw\" }, { path = \"libs/mid\" } } }\n"}});
        fs::create_directories(ws / "libs");
        sh(ws / "libs", {"git", "clone", "-q", (tmp.path / "libw").string(), "libw"});
        std::string head;
        sh(ws / "libs/libw", {"git", "rev-parse", "HEAD"}, &head);
        REQUIRE(std::string(kiln::util::trim(head)) != libw7);
        write_tree(ws / "libs/mid", mid_workspace("mid", (tmp.path / "libw").string(), libw7));
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 9);
        CHECK(r.out.find("workspace 'libw' is included at") != std::string::npos);
        CHECK(r.out.find("and at " + libw7.substr(0, 12)) != std::string::npos);
    }
}

TEST_CASE("KW.15 a dependency entry names a declared dependency holding a workspace of its name") {
    TempDir tmp;
    const std::string up = (tmp.path / "up").string();
    auto c7 = commit_lib(tmp.path / "up", 7);
    auto libw = commit_tree(tmp.path / "libw", lib_workspace(up, c7));
    const std::string git = (tmp.path / "libw").string();
    auto attempt = [&](const std::string& name, const std::string& workspace_file) {
        auto ws = tmp.path / name;
        write_tree(ws, consumer());
        write_tree(ws, {{"kiln.workspace.cluau", workspace_file}});
        return run_kiln(ws, build({"app"}));
    };
    auto undeclared = attempt("undeclared", "workspace \"c\" { workspaces = { { dependency = \"libw\" } } }\n");
    CHECK(undeclared.code != 0);
    CHECK(undeclared.out.find("workspaces: dependency 'libw' isn't declared there") != std::string::npos);
    auto renamed = attempt("renamed", "workspace \"c\" { workspaces = { { dependency = \"other\" } } }\n" +
                                          dependency_decl("other", git, libw));
    INFO(renamed.out);
    CHECK(renamed.code != 0);
    CHECK(renamed.out.find("dependency 'other' holds workspace 'libw'") != std::string::npos);
    auto both = attempt("both", "workspace \"c\" { workspaces = { { path = \"x\", dependency = \"libw\" } } }\n" +
                                    dependency_decl("libw", git, libw));
    CHECK(both.code != 0);
    CHECK(both.out.find("names a path or a dependency, not both") != std::string::npos);
    auto neither = attempt("neither", "workspace \"c\" { workspaces = { { layer = \"x\" } } }\n");
    CHECK(neither.code != 0);
    CHECK(neither.out.find("names a path or a dependency, not neither") != std::string::npos);
}

TEST_CASE("KW.16 an included plugin the target leaves disabled needs its dependency for no command") {
    TempDir tmp;
    auto commit = commit_lib(tmp.path / "up", 0);
    auto libw = lib_workspace((tmp.path / "up").string(), commit);
    // `gone` can't be fetched at all, and only a plugin no target enables names it.
    libw["kiln.workspace.cluau"] += "dependency \"gone\" { git = \"" + (tmp.path / "no-such-repo").string() +
                                    "\", commit = \"" + std::string(40, 'a') + "\" }\n";
    libw["plugins/unused/plugin.build.cluau"] =
        "plugin \"unused\" { enabled_by_default = false }\n"
        "c_library \"gone\" { sources = glob(\"dep:gone/src/*.c\"), public_includes = { \"dep:gone/include\" } }\n";
    auto make = [&](const std::string& name) {
        auto ws = tmp.path / name;
        write_tree(ws, consumer());
        write_tree(ws / "libs/libw", libw);
        return ws;
    };
    // The commands that only read the project, after a build linked `lib`.
    auto reads_clean = [](const fs::path& ws) {
        auto plugins = run_kiln(ws, {"plugins", "--target=app", "--workspace", "."});
        INFO(plugins.out);
        CHECK(plugins.code == 0);
        CHECK(plugins.out.find("unused") != std::string::npos);
        auto hash = run_kiln(ws, {"build", "--workspace", ".", "--print-config-hash", "app"});
        INFO(hash.out);
        CHECK(hash.code == 0);
        CHECK(hash.out.find("app:linux-dev ") != std::string::npos);
        CHECK(!fs::exists(ws / ".kiln/deps/gone"));
    };

    {
        // A fresh clone: an enabled plugin's dependency is what's missing, and
        // `kiln test` builds (fetching `lib` only) before it looks for its binary.
        auto ws = make("fresh");
        auto fresh = run_kiln(ws, {"plugins", "--target=app", "--workspace", "."});
        INFO(fresh.out);
        CHECK(fresh.code != 0);
        CHECK(fresh.out.find("libs/libw/plugins/lib/plugin.build.cluau") != std::string::npos);
        CHECK(fresh.out.find("dependency 'lib' isn't fetched yet") != std::string::npos);
        auto test = run_kiln(ws, {"test", "--workspace", ".", "app"});
        INFO(test.out);
        CHECK(test.code == 0);
        CHECK(test.out.find("fetching dependency lib") != std::string::npos);
        CHECK(test.out.find("dependency gone") == std::string::npos);
        CHECK(test.out.find("kiln: running") != std::string::npos);
        reads_clean(ws);
    }
    {
        // Built first: `kiln test` and the reads never expand `unused` strictly.
        auto ws = make("built");
        auto built = run_kiln(ws, build({"app"}));
        INFO(built.out);
        REQUIRE(built.code == 0);
        auto test = run_kiln(ws, {"test", "--workspace", ".", "app"});
        INFO(test.out);
        CHECK(test.code == 0);
        reads_clean(ws);
    }
}
