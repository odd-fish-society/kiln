// KM: the cmake_configure rule (spec §7.5): a CMake configure as a task whose
// named outputs join the library's include path, rerun only when what it read
// changes, kept inside the workspace and refused when an output holds a path
// of the checkout.
#include "hamr/test.h"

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
    CHECK(file_exists(ws / ".kiln/out/linux-dev/gen/app/cmake/main/config.h"));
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
    CHECK(file_exists(ws / ".kiln/out/linux-dev/cmake/app/main/home/.cmake/probe"));
}
