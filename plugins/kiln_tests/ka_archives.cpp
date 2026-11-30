// KA: release-archive dependencies (spec §6.9): fetched by URL or path,
// checked against their SHA-256, listed before they're extracted, stored
// beside git trees, and linked like them.
#include "hamr/test.h"

#include "core/sha256.h"
#include "core/util.h"
#include "test_util.h"

using namespace kiln::testutil;

namespace {

int sh(const fs::path& dir, const std::vector<std::string>& argv, std::string* out = nullptr) {
    std::string sink;
    return kiln::util::run_process(argv, dir, out ? out : &sink);
}

bool have(const std::string& tool) {
    std::string out;
    return kiln::util::run_process({"sh", "-c", "command -v " + tool}, fs::current_path(), &out) == 0;
}

// The tiny C library of the dependency tests, under `top/` (or at the root
// when `top` is empty).
void lib_files(const fs::path& dir, const std::string& top, int value) {
    const std::string at = top.empty() ? "" : top + "/";
    write_tree(dir, {{at + "include/lib.h", "int lib_value(void);\n"},
                     {at + "src/lib.c", "int lib_value(void) { return " + std::to_string(value) + "; }\n"}});
}

// tar.gz of everything in `dir`, written to `file`; returns its SHA-256.
std::string make_tar(const fs::path& dir, const fs::path& file, const std::vector<std::string>& extra = {}) {
    std::vector<std::string> argv = {"tar", "-czf", file.string()};
    for (auto& e : extra)
        argv.push_back(e);
    argv.push_back(".");
    REQUIRE(sh(dir, argv) == 0);
    return *kiln::sha256_file_hex(file);
}

std::string dep_line(const std::string& archive, const std::string& sha, const std::string& extra = "") {
    return "dependency \"lib\" { archive = \"" + archive + "\", sha256 = \"" + sha + "\"" + extra + " }\n";
}

std::map<std::string, std::string> app_workspace(const std::string& dependency) {
    return {
        {"kiln.workspace.cluau", "workspace \"ka\" { strict_globs = true }\n" + dependency},
        {"build/app.target.cluau", "target \"app\" { platforms = { \"linux\" }, link = { \"app/main\" } }\n"},
        {"plugins/lib/plugin.build.cluau",
         "plugin \"lib\" {}\n"
         "c_library \"lib\" { sources = glob(\"dep:lib/src/*.c\"), public_includes = { \"dep:lib/include\" } }\n"},
        {"plugins/app/plugin.build.cluau",
         "plugin \"app\" { public_deps = { \"lib\" } }\n"
         "module \"main\" { sources = glob(\"src/*.cpp\"), deps = { private = { \"lib/lib\" } } }\n"},
        {"plugins/app/src/main.cpp", "extern \"C\" {\n#include \"lib.h\"\n}\nint main() { return lib_value(); }\n"},
    };
}

std::vector<std::string> build() { return {"build", "--progress=plain", "--workspace", "."}; }

int run_app(const fs::path& ws) {
    std::string out;
    return kiln::util::run_process({(ws / ".kiln/out/linux-dev/bin/app").string()}, ws, &out);
}

int count_files(const fs::path& dir) {
    int n = 0;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dir, ec))
        n += e.is_regular_file(ec) ? 1 : 0;
    return n;
}

} // namespace

TEST_CASE("KA.1 SHA-256 matches the published vectors") {
    CHECK(kiln::sha256_hex("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(kiln::sha256_hex("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(kiln::sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(kiln::sha256_hex(std::string(1000000, 'a')) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    // Every length around a block's end.
    TempDir tmp;
    for (size_t n : {55, 56, 63, 64, 65}) {
        const std::string data(n, 'x');
        write_tree(tmp.path, {{"f", data}});
        CHECK(*kiln::sha256_file_hex(tmp.path / "f") == kiln::sha256_hex(data));
    }
}

TEST_CASE("KA.2 an archive is fetched once, checked, stripped, linked and built from") {
    TempDir tmp;
    lib_files(tmp.path / "src", "lib-1.0", 51);
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "lib-1.0.tar.gz");
    auto ws = tmp.path / "ws";
    // A workspace-relative path first.
    write_tree(ws, app_workspace(dep_line("../lib-1.0.tar.gz", sha, ", strip = 1")));

    auto first = run_kiln(ws, build());
    REQUIRE(first.code == 0);
    CHECK(first.out.find("fetching dependency lib") != std::string::npos);
    CHECK(run_app(ws) == 51);
    CHECK(fs::is_symlink(ws / ".kiln/deps/lib"));
    CHECK(file_exists(ws / ".kiln/deps/lib/src/lib.c"));
    CHECK(file_exists(ws / ".kiln/store/archives" / (sha + ".tar.gz")));
    CHECK(fs::is_directory(ws / ".kiln/store/src/sha256" / sha / "lib-1.0"));
    auto perms = fs::status(ws / ".kiln/deps/lib/src/lib.c").permissions();
    CHECK((perms & fs::perms::owner_write) == fs::perms::none);

    auto again = run_kiln(ws, build());
    REQUIRE(again.code == 0);
    CHECK(again.out.find("fetching") == std::string::npos);
    INFO(again.out);
    CHECK(count_executed(again.out) == 0);
    auto db = read_file(ws / ".kiln/compile_commands/linux-dev/compile_commands.json");
    CHECK(db.find(".kiln/deps/lib/src/lib.c") != std::string::npos);
    CHECK(db.find(".kiln/store") == std::string::npos);

    // A URL, downloaded by curl: the same tree, nothing extracted again.
    if (have("curl")) {
        write_tree(ws, app_workspace(dep_line("file://" + (tmp.path / "lib-1.0.tar.gz").string(), sha,
                                              ", strip = 1")));
        auto url = run_kiln(ws, build());
        REQUIRE(url.code == 0);
        CHECK(url.out.find("fetching") == std::string::npos);
        CHECK(run_app(ws) == 51);
    }

    // A new archive is fetched and rebuilds what uses it.
    fs::remove_all(tmp.path / "src");
    lib_files(tmp.path / "src", "lib-1.1", 52);
    const std::string sha2 = make_tar(tmp.path / "src", tmp.path / "lib-1.1.tar.gz");
    write_tree(ws, app_workspace(dep_line("../lib-1.1.tar.gz", sha2, ", strip = 1")));
    auto moved = run_kiln(ws, build());
    REQUIRE(moved.code == 0);
    CHECK(run_app(ws) == 52);
}

TEST_CASE("KA.3 an archive that doesn't match its pin is refused and not kept") {
    TempDir tmp;
    lib_files(tmp.path / "src", "lib", 3);
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "lib.tar.gz");
    const std::string wrong(64, '0');
    auto ws = tmp.path / "ws";
    write_tree(ws, app_workspace(dep_line("../lib.tar.gz", wrong, ", strip = 1")));
    auto r = run_kiln(ws, build());
    CHECK(r.code != 0);
    CHECK(r.out.find("has SHA-256 " + sha) != std::string::npos);
    CHECK(r.out.find("not the pinned " + wrong) != std::string::npos);
    CHECK(count_files(ws / ".kiln/store/archives") == 0);
    CHECK(!fs::exists(ws / ".kiln/deps/lib"));
}

TEST_CASE("KA.4 strip needs one folder at each level; a zip without a top folder uses strip 0") {
    TempDir tmp;
    lib_files(tmp.path / "src", "", 4);
    write_tree(tmp.path / "src", {{"README", "two top-level entries\n"}});
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "flat.tar.gz");
    auto ws = tmp.path / "ws";
    write_tree(ws, app_workspace(dep_line("../flat.tar.gz", sha, ", strip = 1")));
    auto r = run_kiln(ws, build());
    CHECK(r.code != 0);
    CHECK(r.out.find("strip = 1, but the archive holds") != std::string::npos);

    write_tree(ws, app_workspace(dep_line("../flat.tar.gz", sha)));
    auto flat = run_kiln(ws, build());
    REQUIRE(flat.code == 0);
    CHECK(run_app(ws) == 4);

    const bool zip = have("zip"), bsdtar = have("bsdtar");
    if (!have("unzip") || (!zip && !bsdtar)) {
        MESSAGE("no zip or bsdtar to make a zip with, or no unzip: the zip half is skipped");
        return;
    }
    const fs::path file = tmp.path / "flat.zip";
    REQUIRE(sh(tmp.path / "src", zip ? std::vector<std::string>{"zip", "-qr", file.string(), "."}
                                     : std::vector<std::string>{"bsdtar", "--format", "zip", "-cf",
                                                                file.string(), "include", "src", "README"}) == 0);
    const std::string zsha = *kiln::sha256_file_hex(file);
    write_tree(ws, app_workspace(dep_line("../flat.zip", zsha)));
    auto z = run_kiln(ws, build());
    REQUIRE(z.code == 0);
    CHECK(file_exists(ws / ".kiln/store/archives" / (zsha + ".zip")));
    CHECK(run_app(ws) == 4);
}

TEST_CASE("KA.5 an archive whose entries leave its folder is refused before or after extracting") {
    TempDir tmp;
    auto ws = tmp.path / "ws";
    auto refused = [&](const fs::path& file, const std::string& why) {
        const std::string sha = *kiln::sha256_file_hex(file);
        write_tree(ws, app_workspace(dep_line(file.string(), sha)));
        auto r = run_kiln(ws, build());
        INFO(r.out);
        CHECK(r.code != 0);
        CHECK(r.out.find(why) != std::string::npos);
        CHECK(!fs::exists(ws / ".kiln/store/src/sha256" / sha));
        CHECK(!fs::exists(tmp.path / "escaped"));
    };

    // A `..` name, kept with -P when the archive is made.
    write_tree(tmp.path / "a/in", {{"x", "1\n"}});
    write_tree(tmp.path / "escaped-src", {{"escaped", "1\n"}});
    REQUIRE(sh(tmp.path / "a/in", {"tar", "-P", "-czf", (tmp.path / "dotdot.tar.gz").string(), "x",
                                   "../../escaped-src/escaped"}) == 0);
    refused(tmp.path / "dotdot.tar.gz", "which leaves its folder");

    // A symbolic link pointing out of the tree.
    fs::create_directories(tmp.path / "b");
    fs::create_symlink("../../escaped", tmp.path / "b/out");
    write_tree(tmp.path / "b", {{"x", "1\n"}});
    make_tar(tmp.path / "b", tmp.path / "link.tar.gz");
    refused(tmp.path / "link.tar.gz", "holds the link out -> ../../escaped");

    // A hard link.
    write_tree(tmp.path / "c", {{"x", "1\n"}});
    fs::create_hard_link(tmp.path / "c/x", tmp.path / "c/y");
    make_tar(tmp.path / "c", tmp.path / "hard.tar.gz");
    refused(tmp.path / "hard.tar.gz", "holds a hard link");

    // A link that stays inside is fine.
    write_tree(tmp.path / "d", {{"include/lib.h", "int lib_value(void);\n"},
                                {"src/lib.c", "int lib_value(void) { return 5; }\n"},
                                {"doc/a.html", "a\n"}});
    fs::create_symlink("a.html", tmp.path / "d/doc/b.html");
    const std::string sha = make_tar(tmp.path / "d", tmp.path / "inside.tar.gz");
    write_tree(ws, app_workspace(dep_line((tmp.path / "inside.tar.gz").string(), sha)));
    auto ok = run_kiln(ws, build());
    REQUIRE(ok.code == 0);
    CHECK(fs::is_symlink(ws / ".kiln/deps/lib/doc/b.html"));
    CHECK(run_app(ws) == 5);
}

TEST_CASE("KA.6 a kept archive extracts again offline; kiln cache counts and prunes archives") {
    TempDir tmp;
    lib_files(tmp.path / "src", "lib", 6);
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "lib.tar.gz");
    auto ws = tmp.path / "ws";
    write_tree(ws, app_workspace(dep_line("../lib.tar.gz", sha, ", strip = 1")));
    REQUIRE(run_kiln(ws, build()).code == 0);

    // The source archive is gone and the tree lost its stamp: the kept copy
    // extracts again.
    fs::remove(tmp.path / "lib.tar.gz");
    fs::remove(ws / ".kiln/store/src/sha256" / (sha + ".ok"));
    auto again = run_kiln(ws, build());
    REQUIRE(again.code == 0);
    CHECK(file_exists(ws / ".kiln/deps/lib/src/lib.c"));
    CHECK(run_app(ws) == 6);

    auto c = run_kiln(ws, {"cache", "--workspace", "."});
    REQUIRE(c.code == 0);
    CHECK(c.out.find("archives: ") != std::string::npos);
    CHECK(c.out.find("used by .") != std::string::npos);

    // No longer declared: the tree and the archive go with a prune.
    write_tree(ws, {{"kiln.workspace.cluau", "workspace \"ka\" {}\n"}});
    fs::remove_all(ws / "plugins/lib");
    write_tree(ws, {{"plugins/app/plugin.build.cluau",
                     "plugin \"app\" {}\nmodule \"main\" { sources = glob(\"src/*.cpp\") }\n"},
                    {"plugins/app/src/main.cpp", "int main() { return 0; }\n"}});
    REQUIRE(run_kiln(ws, build()).code == 0);
    auto p = run_kiln(ws, {"cache", "--prune", "--workspace", "."});
    REQUIRE(p.code == 0);
    CHECK(!fs::exists(ws / ".kiln/store/src/sha256" / sha));
    CHECK(count_files(ws / ".kiln/store/archives") == 0);
}

TEST_CASE("KA.7 nested workspaces share an archive's tree; another pin of one archive is a warning") {
    TempDir tmp;
    lib_files(tmp.path / "src", "lib", 7);
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "lib.tar.gz");
    auto outer = tmp.path / "outer";
    const std::string archive = (tmp.path / "lib.tar.gz").string();
    write_tree(outer, {{"kiln.workspace.cluau", "workspace \"outer\" {}\n"}});
    write_tree(outer / "a", app_workspace(dep_line(archive, sha, ", strip = 1")));
    write_tree(outer / "b", app_workspace(dep_line(archive, sha, ", strip = 1")));
    REQUIRE(run_kiln(outer / "a", build()).code == 0);
    auto b = run_kiln(outer / "b", build());
    REQUIRE(b.code == 0);
    CHECK(b.out.find("fetching") == std::string::npos);
    CHECK(!fs::exists(outer / "a/.kiln/store"));
    CHECK(fs::is_directory(outer / ".kiln/store/src/sha256" / sha));

    // b pins another archive at the same path: built, with a warning.
    lib_files(tmp.path / "src", "lib", 8);
    write_tree(tmp.path / "src", {{"lib/NEWS", "8\n"}});
    const std::string sha2 = make_tar(tmp.path / "src", tmp.path / "lib.tar.gz");
    write_tree(outer / "b", app_workspace(dep_line(archive, sha2, ", strip = 1")));
    auto moved = run_kiln(outer / "b", build());
    REQUIRE(moved.code == 0);
    CHECK(moved.out.find("of the same archive") != std::string::npos);
    CHECK(run_app(outer / "b") == 8);
}

TEST_CASE("KA.8 --dependency links your own folder over an archive dependency") {
    TempDir tmp;
    lib_files(tmp.path / "src", "lib", 9);
    const std::string sha = make_tar(tmp.path / "src", tmp.path / "lib.tar.gz");
    auto ws = tmp.path / "ws";
    write_tree(ws, app_workspace(dep_line("../lib.tar.gz", sha, ", strip = 1")));
    lib_files(tmp.path / "mine", "", 10);
    auto r = run_kiln(ws, {"build", "--progress=plain", "--workspace", ".", "--dependency",
                           "lib=" + (tmp.path / "mine").string()});
    REQUIRE(r.code == 0);
    CHECK(r.out.find("fetching") == std::string::npos);
    CHECK(run_app(ws) == 10);
    REQUIRE(run_kiln(ws, build()).code == 0);
    CHECK(run_app(ws) == 9);
}

TEST_CASE("KA.9 an archive dependency's declaration is checked") {
    TempDir tmp;
    const std::string sha(64, 'a');
    auto fails = [&](const std::string& decl, const std::string& why) {
        auto ws = tmp.path / ("ws" + std::to_string(std::hash<std::string>{}(decl) % 100000));
        write_tree(ws, app_workspace(decl));
        auto r = run_kiln(ws, build());
        CHECK(r.code != 0);
        CHECK(r.out.find(why) != std::string::npos);
    };
    fails("dependency \"lib\" { git = \"x\", commit = \"" + std::string(40, 'a') + "\", archive = \"a.zip\", "
          "sha256 = \"" + sha + "\" }\n",
          "is a git commit { git, commit } or a release archive { archive, sha256 }");
    fails("dependency \"lib\" { archive = \"a.zip\" }\n", "needs both `archive` and `sha256`");
    fails("dependency \"lib\" { archive = \"a.zip\", sha256 = \"ABC\" }\n", "sha256 must be 64 lowercase hex digits");
    fails("dependency \"lib\" { archive = \"a.zip\", sha256 = \"" + sha + "\", strip = -1 }\n",
          "strip must be a whole number");
    fails("dependency \"lib\" { archive = \"a.zip\", sha256 = \"" + sha + "\", format = \"rar\" }\n",
          "format 'rar' isn't one of");
    fails("dependency \"lib\" { git = \"x\", commit = \"" + std::string(40, 'a') + "\", strip = 1 }\n",
          "`strip` and `format` are for an archive");
    fails("dependency \"lib\" { archive = \"lib.bin\", sha256 = \"" + sha + "\" }\n",
          "can't tell lib.bin's format from its name");
}
