// KM: the cmake_configure rule (spec §7.5): a CMake configure as a task whose
// named outputs join the library's include path, rerun only when what it read
// changes, kept inside the workspace and refused when an output holds a path
// of the checkout.
#include "hamr/test.h"

#include <chrono>
#include <thread>

#include "core/util.h"
#include "test_util.h"

using namespace kiln::testutil;

namespace {

const bool kNoCMake = kiln::util::find_in_path("cmake").empty();

int sh(const fs::path& dir, const std::vector<std::string>& argv, std::string* out = nullptr) {
    std::string sink;
    return kiln::util::run_process(argv, dir, out ? out : &sink,
                                   {{"GIT_AUTHOR_NAME", "t"}, {"GIT_AUTHOR_EMAIL", "t@t"},
                                    {"GIT_COMMITTER_NAME", "t"}, {"GIT_COMMITTER_EMAIL", "t@t"}});
}

// A CMake project writing gen/config.h: VALUE from an option, EXTRA from an
// included module, FAST from an ON option.
std::map<std::string, std::string> project_files(const std::string& extra_cmake = "") {
    return {
        {"CMakeLists.txt", "cmake_minimum_required(VERSION 3.14)\nproject(proj C CXX)\n"
                           "include(cmake/extra.cmake)\n" + extra_cmake +
                           "configure_file(config.h.in gen/config.h)\n"},
        {"cmake/extra.cmake", "set(EXTRA 2)\n"},
        {"config.h.in", "#define VALUE @VALUE@\n#define EXTRA @EXTRA@\n#cmakedefine FAST\n"},
        {"README", "not read by the configure\n"},
    };
}

// `app` returns VALUE + EXTRA from the configured header (a module), and
// `tool` returns the same through a c_library's.
std::map<std::string, std::string> workspace(const std::string& source = "proj",
                                             const std::string& options = "VALUE = \"7\", FAST = \"ON\"",
                                             const std::string& extra = "", const std::string& ws_extra = "") {
    const std::string cfg = "cmake_configure = { source = \"" + source + "\", options = { " + options +
                            " }, outputs = { \"gen/config.h\" }" + extra + " }";
    return {
        {"kiln.workspace.cluau", "workspace \"cm\" { strict_globs = true" + ws_extra + " }\n"},
        {"build/app.target.cluau", "target \"app\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"},
        {"build/tool.target.cluau", "target \"tool\" { platforms = { \"linux\" }, link = { \"app/tool\" } }\n"},
        {"plugins/app/plugin.build.cluau",
         "plugin \"app\" {}\n"
         "module \"main\" { sources = { \"src/main.cpp\" }, " + cfg + " }\n"
         "c_library \"value\" { sources = { \"src/value.c\" }, " + cfg + " }\n"
         "module \"tool\" { sources = { \"src/tool.cpp\" }, deps = { private = { \"app/value\" } } }\n"},
        {"plugins/app/src/main.cpp",
         "#include \"config.h\"\n#ifndef FAST\n#error FAST\n#endif\nint main() { return VALUE + EXTRA; }\n"},
        {"plugins/app/src/value.c", "#include \"config.h\"\nint value(void) { return VALUE + EXTRA + 1; }\n"},
        {"plugins/app/src/tool.cpp", "extern \"C\" int value(void);\nint main() { return value(); }\n"},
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

// The one variant folder under `base`.
fs::path variant_in(const fs::path& base) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(base, ec))
        if (e.is_directory(ec))
            return e.path();
    return base / "none";
}

int count_configures(const std::string& out) {
    int n = 0;
    for (size_t at = out.find("ok plugins/app/"); at != std::string::npos; at = out.find("ok plugins/app/", at + 1)) {
        const size_t eol = out.find('\n', at);
        if (out.substr(at, eol - at).find("/cmake_configure") != std::string::npos)
            ++n;
    }
    return n;
}

} // namespace

TEST_CASE("KM.1 a configured header compiles into a module and a c_library, and nothing reruns" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, workspace());
    write_tree(ws / "plugins/app/proj", project_files());
    auto r = run_kiln(ws, build({"app", "tool"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 9);
    CHECK(run_bin(ws, "tool") == 10);
    CHECK(count_configures(r.out) == 2);
    CHECK(file_exists(variant_in(ws / ".kiln/out/linux-dev/gen/app/cmake/main") / "config.h"));
    // A clean configure prints nothing.
    CHECK(r.out.find("The C compiler identification") == std::string::npos);

    auto again = run_kiln(ws, build({"app", "tool"}));
    REQUIRE(again.code == 0);
    CHECK(count_executed(again.out) == 0);

    // The manifest type-checks against the shipped types.
    auto check = run_kiln(ws, {"check", "--workspace", ".", "--defs",
                               (kiln::testutil::source_root() / "types/build.d.luau").string()});
    INFO(check.out);
    CHECK(check.code == 0);
}

TEST_CASE("KM.2 an option change or an edit to what CMake read reruns it; other edits don't" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, workspace());
    write_tree(ws / "plugins/app/proj", project_files());
    REQUIRE(run_kiln(ws, build({"app"})).code == 0);

    write_tree(ws, {{"plugins/app/plugin.build.cluau",
                     workspace("proj", "VALUE = \"10\", FAST = \"ON\"").at("plugins/app/plugin.build.cluau")}});
    auto opt = run_kiln(ws, build({"app"}));
    INFO(opt.out);
    REQUIRE(opt.code == 0);
    CHECK(count_configures(opt.out) == 2); // the module and the c_library
    CHECK(run_bin(ws, "app") == 12);

    write_tree(ws / "plugins/app/proj", {{"cmake/extra.cmake", "set(EXTRA 5)\n"}});
    auto mod = run_kiln(ws, build({"app"}));
    REQUIRE(mod.code == 0);
    CHECK(count_configures(mod.out) == 2);
    CHECK(run_bin(ws, "app") == 15);

    write_tree(ws / "plugins/app/proj", {{"README", "edited\n"}});
    auto other = run_kiln(ws, build({"app"}));
    REQUIRE(other.code == 0);
    CHECK(count_executed(other.out) == 0);

    // A file CMake reads without reporting it reruns the configure once it's
    // listed in `inputs`.
    write_tree(ws, {{"plugins/app/plugin.build.cluau",
                     workspace("proj", "VALUE = \"10\", FAST = \"ON\"", ", inputs = { \"proj/README\" }")
                         .at("plugins/app/plugin.build.cluau")}});
    REQUIRE(run_kiln(ws, build({"app"})).code == 0);
    write_tree(ws / "plugins/app/proj", {{"README", "edited again\n"}});
    auto listed = run_kiln(ws, build({"app"}));
    REQUIRE(listed.code == 0);
    CHECK(count_configures(listed.out) == 2);
}

TEST_CASE("KM.3 a dependency's folder configures from the store" * hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto up = tmp.path / "up";
    write_tree(up, project_files());
    sh(up, {"git", "init", "-q"});
    sh(up, {"git", "add", "."});
    sh(up, {"git", "commit", "-q", "-m", "proj"});
    std::string head;
    sh(up, {"git", "rev-parse", "HEAD"}, &head);
    auto ws = tmp.path / "ws";
    write_tree(ws, workspace("dep:proj", "VALUE = \"30\"", "",
                             " }\ndependency \"proj\" { git = \"" + up.string() + "\", commit = \"" +
                                 std::string(kiln::util::trim(head)) + "\""));
    write_tree(ws, {{"plugins/app/src/main.cpp", "#include \"config.h\"\nint main() { return VALUE + EXTRA; }\n"}});
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 32);
    auto again = run_kiln(ws, build({"app"}));
    REQUIRE(again.code == 0);
    CHECK(count_executed(again.out) == 0);
}

TEST_CASE("KM.4 a missing cmake names the library that needs it, and only a build that needs it fails" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, workspace("proj", "VALUE = \"7\", FAST = \"ON\"", "", ", tools = { cmake = \"no/such/cmake\" }"));
    write_tree(ws / "plugins/app/proj", project_files());
    // A target that never reaches the rule doesn't need cmake.
    write_tree(ws, {{"build/plain.target.cluau", "target \"plain\" { platforms = { \"linux\" }, disable_plugins = { \"app\" }, link = { \"plain/main\" } }\n"},
                    {"plugins/plain/plugin.build.cluau", "plugin \"plain\" {}\nmodule \"main\" { sources = { \"main.cpp\" } }\n"},
                    {"plugins/plain/main.cpp", "int main() { return 0; }\n"}});
    auto plain = run_kiln(ws, build({"plain"}));
    INFO(plain.out);
    CHECK(plain.code == 0);

    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    CHECK(r.code != 0);
    CHECK(r.out.find("cmake_configure of app/main needs cmake") != std::string::npos);
    CHECK(r.out.find("no/such/cmake doesn't exist") != std::string::npos);
}

TEST_CASE("KM.5 an absolute path in an output, a reserved option and a bad output are refused" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    {
        auto ws = tmp.path / "abs";
        write_tree(ws, workspace());
        auto files = project_files();
        files["config.h.in"] += "#define BUILD_DIR \"@CMAKE_BINARY_DIR@\"\n";
        write_tree(ws / "plugins/app/proj", files);
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("gen/config.h holds the absolute path " + fs::absolute(ws).lexically_normal().generic_string()) !=
              std::string::npos);
    }
    {
        auto ws = tmp.path / "reserved";
        write_tree(ws, workspace("proj", "CMAKE_C_COMPILER = \"gcc\""));
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("cmake_configure sets CMAKE_C_COMPILER itself") != std::string::npos);
    }
    {
        auto ws = tmp.path / "number";
        write_tree(ws, workspace("proj", "VALUE = 7"));
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("cmake_configure option VALUE must be a string") != std::string::npos);
    }
    {
        auto ws = tmp.path / "escape";
        write_tree(ws, workspace());
        write_tree(ws, {{"plugins/app/plugin.build.cluau",
                         "plugin \"app\" {}\nmodule \"main\" { sources = { \"src/main.cpp\" }, cmake_configure = { "
                         "source = \"proj\", outputs = { \"../x.h\" } } }\n"}});
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("output ../x.h must be a path inside its build folder") != std::string::npos);
    }
    {
        auto ws = tmp.path / "nolists";
        write_tree(ws, workspace("nowhere"));
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("plugins/app/nowhere holds no CMakeLists.txt") != std::string::npos);
    }
}

TEST_CASE("KM.6 the configure runs disconnected, without the caller's settings, and writes only inside the workspace" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    write_tree(ws, workspace());
    write_tree(ws / "plugins/app/proj",
               project_files("if(NOT FETCHCONTENT_FULLY_DISCONNECTED OR CMAKE_FIND_USE_PACKAGE_REGISTRY)\n"
                             "  message(FATAL_ERROR \"not isolated\")\nendif()\n"
                             "if(DEFINED ENV{CFLAGS} OR DEFINED ENV{CMAKE_PREFIX_PATH})\n"
                             "  message(FATAL_ERROR \"the caller's environment leaked\")\nendif()\n"
                             "file(WRITE \"$ENV{HOME}/.cmake/probe\" \"x\")\n"));
    auto home = tmp.path / "home";
    fs::create_directories(home);
    auto r = run_kiln(ws, build({"app"}),
                      {{"HOME", home.string()}, {"CFLAGS", "-DLEAK"}, {"CMAKE_PREFIX_PATH", "/nowhere"}});
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(fs::is_empty(home));
    CHECK(file_exists(variant_in(ws / ".kiln/out/linux-dev/cmake/app/main") / "home/.cmake/probe"));
}

TEST_CASE("KM.7 CMake configures a copy, so the source and the store stay as they were; dependents see "
          "the outputs" * hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    // zlib's configure renames a header of its source folder; this one does
    // the same, and writes a public header under include/.
    auto files = project_files("file(RENAME ${CMAKE_SOURCE_DIR}/shipped.h ${CMAKE_SOURCE_DIR}/shipped.h.moved)\n"
                               "configure_file(config.h.in include/proj/public.h)\n");
    files["shipped.h"] = "#define SHIPPED 1\n";
    auto up = tmp.path / "up";
    write_tree(up, files);
    sh(up, {"git", "init", "-q"});
    sh(up, {"git", "add", "."});
    sh(up, {"git", "commit", "-q", "-m", "proj"});
    std::string head;
    sh(up, {"git", "rev-parse", "HEAD"}, &head);
    const std::string commit(kiln::util::trim(head));

    auto ws = tmp.path / "ws";
    auto lib = [](const std::string& source) {
        return "plugin \"lib\" {}\n"
               "c_library \"lib\" { sources = { \"lib.c\" }, public_includes = { \"include\" }, cmake_configure = { "
               "source = \"" + source + "\", options = { VALUE = \"40\" }, outputs = { \"include/proj/public.h\" }, "
               "base = \"include\" } }\n";
    };
    write_tree(ws, {
        {"kiln.workspace.cluau", "workspace \"cm\" { strict_globs = true }\n"
                                 "dependency \"proj\" { git = \"" + up.string() + "\", commit = \"" + commit + "\" }\n"},
        {"build/app.target.cluau", "target \"app\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"},
        {"plugins/lib/plugin.build.cluau", lib("dep:proj")},
        {"plugins/lib/include/lib.h", "#include \"proj/public.h\"\nint lib_value(void);\n"},
        {"plugins/lib/lib.c", "#include \"lib.h\"\nint lib_value(void) { return VALUE; }\n"},
        {"plugins/app/plugin.build.cluau",
         "plugin \"app\" { private_deps = { \"lib\" } }\n"
         "module \"main\" { sources = { \"main.cpp\" }, deps = { private = { \"lib/lib\" } } }\n"},
        // The dependent reads the configured header through the library's.
        {"plugins/app/main.cpp", "extern \"C\" {\n#include \"lib.h\"\n}\nint main() { return lib_value() + EXTRA; }\n"},
    });
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 42);
    auto tree = fs::canonical(ws / ".kiln/deps/proj");
    CHECK(file_exists(tree / "shipped.h"));
    CHECK(!file_exists(tree / "shipped.h.moved"));
    auto again = run_kiln(ws, build({"app"}));
    INFO(again.out);
    CHECK(count_executed(again.out) == 0);

    // A source folder of the workspace's own is left alone too.
    write_tree(ws / "plugins/lib/proj", files);
    write_tree(ws, {{"plugins/lib/plugin.build.cluau", lib("proj")}});
    // A source written in the last 50 ms isn't trusted (the configure would
    // run again next time), so let it age first.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto own = run_kiln(ws, build({"app"}));
    INFO(own.out);
    REQUIRE(own.code == 0);
    CHECK(file_exists(ws / "plugins/lib/proj/shipped.h"));
    CHECK(!file_exists(ws / "plugins/lib/proj/shipped.h.moved"));
    auto own_again = run_kiln(ws, build({"app"}));
    INFO(own_again.out);
    CHECK(count_executed(own_again.out) == 0);
}

TEST_CASE("KM.8 NAME:TYPE options, dropped outputs, a cmake named in `tools`, and options that differ "
          "between two targets" * hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    {
        auto ws = tmp.path / "typed";
        write_tree(ws, workspace("proj", "[\"FETCHCONTENT_FULLY_DISCONNECTED:BOOL\"] = \"OFF\""));
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app"}));
        CHECK(r.code != 0);
        CHECK(r.out.find("cmake_configure sets FETCHCONTENT_FULLY_DISCONNECTED itself") != std::string::npos);
        write_tree(ws, workspace("proj", "[\"VALUE:STRING\"] = \"7\", FAST = \"ON\""));
        auto ok = run_kiln(ws, build({"app"}));
        INFO(ok.out);
        REQUIRE(ok.code == 0);
        CHECK(run_bin(ws, "app") == 9);
    }
    {
        // An output dropped from the manifest leaves the include path.
        auto ws = tmp.path / "dropped";
        write_tree(ws, workspace("proj", "VALUE = \"7\", FAST = \"ON\"", ""));
        auto files = project_files("configure_file(config.h.in gen/other.h)\n");
        write_tree(ws / "plugins/app/proj", files);
        auto two = workspace("proj", "VALUE = \"7\", FAST = \"ON\"").at("plugins/app/plugin.build.cluau");
        const std::string one = "outputs = { \"gen/config.h\" }";
        two.replace(two.find(one), one.size(), "outputs = { \"gen/config.h\", \"gen/other.h\" }");
        write_tree(ws, {{"plugins/app/plugin.build.cluau", two}});
        REQUIRE(run_kiln(ws, build({"app"})).code == 0);
        write_tree(ws, {{"plugins/app/plugin.build.cluau",
                         workspace("proj", "VALUE = \"7\", FAST = \"ON\"").at("plugins/app/plugin.build.cluau")},
                        {"plugins/app/src/main.cpp", "#include \"other.h\"\nint main() { return 0; }\n"}});
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("other.h") != std::string::npos);
    }
    {
        // `tools = { cmake = "cmake" }` is looked up on PATH, and that
        // binary's hash is the one recorded: another cmake reruns it.
        auto ws = tmp.path / "tool";
        write_tree(ws, workspace("proj", "VALUE = \"7\", FAST = \"ON\"", "", ", tools = { cmake = \"cmake\" }"));
        write_tree(ws / "plugins/app/proj", project_files());
        const std::string real = kiln::util::find_in_path("cmake");
        for (const char* which : {"a", "b"}) {
            auto dir = tmp.path / which;
            write_tree(dir, {{"cmake", std::string("#!/bin/sh\n# ") + which + "\nexec " + real + " \"$@\"\n"}});
            fs::permissions(dir / "cmake", fs::perms::owner_all);
        }
        const std::string path = getenv("PATH") ? getenv("PATH") : "";
        auto first = run_kiln(ws, build({"app"}), {{"PATH", (tmp.path / "a").string() + ":" + path}});
        INFO(first.out);
        REQUIRE(first.code == 0);
        auto second = run_kiln(ws, build({"app"}), {{"PATH", (tmp.path / "b").string() + ":" + path}});
        INFO(second.out);
        REQUIRE(second.code == 0);
        CHECK(count_configures(second.out) == 2);
    }
    {
        // Two targets configuring the library differently keep a folder each.
        auto ws = tmp.path / "features";
        write_tree(ws, workspace("proj", "VALUE = \"7\", FAST = config.features.fast == \"1\" && \"ON\" || \"OFF\""));
        write_tree(ws, {{"build/slow.target.cluau", "target \"slow\" { platforms = { \"linux\" }, link = { \"app/tool\" } }\n"},
                        {"build/app.target.cluau",
                         "target \"app\" { platforms = { \"linux\" }, features = { fast = \"1\" }, link = { \"app/main\" } }\n"},
                        // Both targets compile every module of the plugin.
                        {"plugins/app/src/main.cpp", "#include \"config.h\"\n#ifdef FAST\nint main() { return 9; }\n"
                                                     "#else\nint main() { return 3; }\n#endif\n"},
                        {"plugins/app/src/value.c",
                         "#include \"config.h\"\n#ifdef FAST\nint value(void) { return 1; }\n#else\n"
                         "int value(void) { return 2; }\n#endif\n"}});
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app", "slow"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 9);
        CHECK(run_bin(ws, "slow") == 2);
    }
}

TEST_CASE("KM.9 links in the source, a configure asking git, a path after a flag, and a precompiled "
          "header" * hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    {
        // A link inside the source copies as a link; one leading out of it
        // reads its target.
        auto ws = tmp.path / "links";
        write_tree(ws, workspace());
        auto files = project_files();
        files["config.h.in.real"] = files["config.h.in"];
        files.erase("config.h.in");
        files.erase("cmake/extra.cmake");
        write_tree(ws / "plugins/app/proj", files);
        write_tree(ws / "plugins/app/shared", {{"extra.cmake", "set(EXTRA 2)\n"}});
        fs::create_symlink("config.h.in.real", ws / "plugins/app/proj/config.h.in");
        fs::create_directories(ws / "plugins/app/proj/cmake");
        fs::create_symlink("../../shared/extra.cmake", ws / "plugins/app/proj/cmake/extra.cmake");
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 9);
    }
    {
        // git finds no repository from the copy: not the workspace's.
        auto ws = tmp.path / "git";
        write_tree(ws, workspace("proj", "VALUE = \"7\", FAST = \"ON\""));
        write_tree(ws / "plugins/app/proj",
                   project_files("execute_process(COMMAND git rev-parse HEAD RESULT_VARIABLE GIT_FAILED "
                                 "OUTPUT_QUIET ERROR_QUIET)\nif(GIT_FAILED EQUAL 0)\n"
                                 "  message(FATAL_ERROR \"git found a repository\")\nendif()\n"));
        sh(ws, {"git", "init", "-q"});
        sh(ws, {"git", "add", "."});
        sh(ws, {"git", "commit", "-q", "-m", "ws"});
        auto r = run_kiln(ws, build({"app"}), {{"GIT_DIR", (ws / ".git").string()}});
        INFO(r.out);
        CHECK(r.code == 0);
    }
    {
        auto ws = tmp.path / "flag";
        write_tree(ws, workspace());
        auto files = project_files();
        files["config.h.in"] += "#define FLAGS \"-I@CMAKE_CURRENT_BINARY_DIR@\"\n";
        write_tree(ws / "plugins/app/proj", files);
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find("gen/config.h holds the absolute path") != std::string::npos);
    }
    {
        // A precompiled header including an output waits for the configure.
        auto ws = tmp.path / "pch";
        auto files = workspace();
        std::string& manifest = files["plugins/app/plugin.build.cluau"];
        manifest.replace(manifest.find("sources = { \"src/main.cpp\" }"),
                         std::string("sources = { \"src/main.cpp\" }").size(),
                         "sources = { \"src/main.cpp\" }, pch = \"src/pch.h\"");
        files["plugins/app/src/pch.h"] = "#pragma once\n#include \"config.h\"\n";
        files["plugins/app/src/main.cpp"] = "#include \"pch.h\"\nint main() { return VALUE + EXTRA; }\n";
        write_tree(ws, files);
        write_tree(ws / "plugins/app/proj", project_files());
        auto r = run_kiln(ws, build({"app"}));
        INFO(r.out);
        REQUIRE(r.code == 0);
        CHECK(run_bin(ws, "app") == 9);
    }
}

TEST_CASE("KM.10 a dep: option names another dependency's folder; moving either pin reruns the configure" *
          hamr::test::skip(kNoCMake)) {
    TempDir tmp;
    auto commit = [&](const fs::path& repo) {
        if (!fs::exists(repo / ".git"))
            sh(repo, {"git", "init", "-q"});
        sh(repo, {"git", "add", "."});
        sh(repo, {"git", "commit", "-q", "-m", "c"});
        std::string head;
        sh(repo, {"git", "rev-parse", "HEAD"}, &head);
        return std::string(kiln::util::trim(head));
    };
    // EXTRA comes from the other dependency's header, read through OTHER_DIR.
    auto proj = tmp.path / "proj";
    write_tree(proj, project_files("file(STRINGS \"${OTHER_DIR}/version.h\" line REGEX \"OTHER \")\n"
                                   "string(REGEX REPLACE \".*OTHER ([0-9]+).*\" \"\\\\1\" EXTRA \"${line}\")\n"));
    auto other = tmp.path / "other";
    write_tree(other, {{"include/version.h", "#define OTHER 5\n"}});
    std::string proj_at = commit(proj), other_at = commit(other);
    auto ws = tmp.path / "ws";
    auto write_ws = [&] {
        write_tree(ws, workspace("dep:proj", "VALUE = \"30\", OTHER_DIR = \"dep:other/include\"", "",
                                 " }\ndependency \"proj\" { git = \"" + proj.string() + "\", commit = \"" + proj_at +
                                     "\" }\ndependency \"other\" { git = \"" + other.string() + "\", commit = \"" +
                                     other_at + "\""));
        write_tree(ws, {{"plugins/app/src/main.cpp", "#include \"config.h\"\nint main() { return VALUE + EXTRA; }\n"}});
    };
    write_ws();
    auto r = run_kiln(ws, build({"app"}));
    INFO(r.out);
    REQUIRE(r.code == 0);
    CHECK(run_bin(ws, "app") == 35);
    auto again = run_kiln(ws, build({"app"}));
    REQUIRE(again.code == 0);
    CHECK(count_executed(again.out) == 0);

    // The other dependency moves: no file the configure lists changed, but
    // its pin did.
    write_tree(other, {{"include/version.h", "#define OTHER 6\n"}});
    other_at = commit(other);
    write_ws();
    auto moved = run_kiln(ws, build({"app"}));
    REQUIRE(moved.code == 0);
    CHECK(count_configures(moved.out) == 2); // the module's and the c_library's
    CHECK(run_bin(ws, "app") == 36);

    // The source moves with CMakeLists.txt unchanged: the configure reruns.
    write_tree(proj, {{"config.h.in", "#define VALUE (@VALUE@ + 10)\n#define EXTRA @EXTRA@\n#cmakedefine FAST\n"}});
    proj_at = commit(proj);
    write_ws();
    auto source = run_kiln(ws, build({"app"}));
    REQUIRE(source.code == 0);
    CHECK(count_configures(source.out) == 2);
    CHECK(run_bin(ws, "app") == 46);

    // A dep: option naming nothing declared is an error at the manifest.
    write_tree(ws, workspace("dep:proj", "OTHER_DIR = \"dep:nope/include\"", "",
                             " }\ndependency \"proj\" { git = \"" + proj.string() + "\", commit = \"" + proj_at + "\""));
    auto bad = run_kiln(ws, build({"app"}));
    CHECK(bad.code != 0);
    CHECK(bad.out.find("names dependency 'nope'") != std::string::npos);
}
