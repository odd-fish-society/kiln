// KP: a workspace's platform toolchains - a target for another platform
// builds with that platform's tools and executable suffix while the host
// tool targets it runs keep the host's (spec §6.2, §6.8, §7.2b).
#include "hamr/test.h"

#include "core/config.h"
#include "core/util.h"
#include "test_util.h"

using namespace kiln::testutil;

namespace {

// A wrapper that logs its arguments to <workspace>/<log>, then runs `real`.
std::string wrapper(const std::string& log, const std::string& real) {
    return "#!/bin/sh\necho \"$@\" >> \"$(dirname \"$0\")/../" + log + "\"\nexec " + real + " \"$@\"\n";
}

std::map<std::string, std::string> fixture() {
    return {
        {"kiln.workspace.cluau",
         "workspace \"kp\" {\n  strict_globs = true,\n  link_record = { \"dev\" },\n"
         "  platform_toolchains = {\n"
         "    web = {\n"
         "      tools = { cc = \"tools/web-cc.sh\", cxx = \"tools/web-cxx.sh\", ar = \"tools/web-ar.sh\" },\n"
         "      exe_suffix = \".js\",\n"
         "    },\n"
         "  },\n}\n"},
        {"tools/web-cc.sh", wrapper("web.log", "cc")},
        {"tools/web-cxx.sh", wrapper("web.log", "c++")},
        {"tools/web-ar.sh", wrapper("web.log", "ar")},
        {"tools/other-cxx.sh", wrapper("other.log", "c++")},
        {"build/genproto.target.cluau",
         "target \"genproto\" {\n  platforms = { \"linux\" },\n  default_config = \"dev\",\n"
         "  enable_plugins = { \"gen\" },\n  link = { \"gen/main\" },\n}\n"},
        {"build/app.target.cluau",
         "target \"app\" {\n  platforms = { \"web\" },\n  default_config = \"dev\",\n"
         "  enable_plugins = { \"thing\" },\n  link = { \"thing/main\" },\n}\n"},
        {"plugins/gen/plugin.build.cluau",
         "plugin \"gen\" { enabled_by_default = false }\n"
         "module \"main\" {\n  sources = glob(\"src/*.cpp\"),\n}\n"},
        // A proto "compiler": writes <stem>.pb.h/.pb.cc into --cpp_out.
        {"plugins/gen/src/genmain.cpp",
         "#include <cstdio>\n#include <cstring>\n#include <string>\n"
         "int main(int argc, char** argv) {\n"
         "  std::string out;\n"
         "  for (int i = 1; i < argc; ++i)\n"
         "    if (std::strncmp(argv[i], \"--cpp_out=\", 10) == 0) out = argv[i] + 10;\n"
         "  for (int i = 1; i < argc; ++i) {\n"
         "    std::string a = argv[i];\n"
         "    if (a.size() < 6 || a.substr(a.size() - 6) != \".proto\") continue;\n"
         "    std::string stem = a.substr(a.rfind('/') + 1);\n"
         "    stem = stem.substr(0, stem.size() - 6);\n"
         "    FILE* h = std::fopen((out + \"/\" + stem + \".pb.h\").c_str(), \"w\");\n"
         "    std::fprintf(h, \"int proto_%s();\\n\", stem.c_str());\n"
         "    std::fclose(h);\n"
         "    FILE* c = std::fopen((out + \"/\" + stem + \".pb.cc\").c_str(), \"w\");\n"
         "    std::fprintf(c, \"int proto_%s() { return 0; }\\n\", stem.c_str());\n"
         "    std::fclose(c);\n"
         "  }\n"
         "  return 0;\n"
         "}\n"},
        {"plugins/thing/plugin.build.cluau",
         "plugin \"thing\" { enabled_by_default = false }\n"
         "c_library \"msgs\" {\n  sources = { \"lib/uses.cpp\" },\n"
         "  proto_sources = { \"proto/hello.proto\" },\n"
         "  proto_tool = \".kiln/out/linux-\" .. config.config .. \"/bin/genproto\",\n"
         "  public_includes = { \"lib\" },\n}\n"
         "module \"main\" {\n  sources = glob(\"src/*.cpp\"),\n"
         "  deps = { public = { \"thing/msgs\" } },\n}\n"},
        {"plugins/thing/proto/hello.proto", "syntax = \"proto2\";\n"},
        {"plugins/thing/lib/uses.cpp", "#include \"hello.pb.h\"\nint uses() { return proto_hello(); }\n"},
        {"plugins/thing/lib/uses.h", "int uses();\n"},
        {"plugins/thing/src/webmain.cpp",
         "#include \"uses.h\"\n#ifndef KILN_PLATFORM_WEB\n#error not built for web\n#endif\n"
         "int main() { return uses(); }\n"},
    };
}

void make_executable(const fs::path& root) {
    for (const char* f : {"tools/web-cc.sh", "tools/web-cxx.sh", "tools/web-ar.sh", "tools/other-cxx.sh"})
        fs::permissions(root / f, fs::perms::owner_all);
}

} // namespace

TEST_CASE("KP.1 a tool is the --tool override's, then the platform's, then the workspace's") {
    kiln::WorkspaceConfig c;
    c.tools["cxx"] = "ws-cxx";
    c.tools["ar"] = "ws-ar";
    c.platform_toolchains["web"].tools["cxx"] = "web-cxx";
    c.platform_toolchains["web"].exe_suffix = ".js";

    CHECK(*c.tool("cxx", "web") == "web-cxx");
    CHECK(*c.tool("cxx", "linux") == "ws-cxx");
    CHECK(*c.tool("ar", "web") == "ws-ar");
    CHECK(c.tool("cc", "web") == nullptr);
    CHECK(c.tool_or("cc", "web", "cc") == "cc");
    CHECK(c.exe_suffix("web") == ".js");
    CHECK(c.exe_suffix("linux").empty());

    c.tool_overrides["cxx"] = "override-cxx";
    CHECK(*c.tool("cxx", "web") == "override-cxx");
    CHECK(*c.tool("cxx", "linux") == "override-cxx");
    CHECK(*c.tool("ar", "web") == "ws-ar");
}

TEST_CASE("KP.2 a web target builds with the web tools, the host tool it runs with the host's") {
    TempDir tmp;
    write_tree(tmp.path, fixture());
    make_executable(tmp.path);
    const std::vector<std::string> build = {"build", "app:web-dev", "--progress=plain", "--workspace", "."};

    auto r = run_kiln(tmp.path, build);
    INFO(r.out);
    REQUIRE(r.code == 0);

    // The tool target is a host binary, named without the suffix; the web
    // target's link output carries it.
    CHECK(file_exists(tmp.path / ".kiln/out/linux-dev/bin/genproto"));
    CHECK(file_exists(tmp.path / ".kiln/out/web-dev/bin/app.js"));
    CHECK_FALSE(file_exists(tmp.path / ".kiln/out/web-dev/bin/app"));
    CHECK(kiln::util::run_process({(tmp.path / ".kiln/out/web-dev/bin/app.js").string()}, tmp.path, nullptr) == 0);

    // Only the web target's compiles, archives and link went through the
    // web tools.
    const std::string log = read_file(tmp.path / "web.log");
    CHECK(log.find("webmain.cpp") != std::string::npos);
    CHECK(log.find("uses.cpp") != std::string::npos);
    CHECK(log.find("hello.pb.cc") != std::string::npos);
    CHECK(log.find("rcsDT") != std::string::npos);
    CHECK(log.find("bin/app.js") != std::string::npos);
    CHECK(log.find("genmain.cpp") == std::string::npos);
    CHECK(log.find("bin/genproto") == std::string::npos);

    // A link record is the host's only: dev is a link_record config.
    CHECK(file_exists(tmp.path / ".kiln/out/linux-dev/bin/genproto.live.json"));
    CHECK_FALSE(file_exists(tmp.path / ".kiln/out/web-dev/bin/app.js.live.json"));
    auto web_cc = read_file(tmp.path / ".kiln/compile_commands/web-dev/compile_commands.json");
    CHECK(web_cc.find("webmain.cpp") != std::string::npos);
    CHECK(web_cc.find("-falign-functions=16") == std::string::npos);

    // `kiln test` runs the suffixed binary.
    auto t = run_kiln(tmp.path, {"test", "app:web-dev", "--workspace", "."});
    INFO(t.out);
    CHECK(t.code == 0);
    CHECK(t.out.find("bin/app.js") != std::string::npos);

    // `--tool` wins over the platform's for the run, on every platform.
    fs::remove(tmp.path / "web.log");
    auto args = build;
    args.push_back("--tool");
    args.push_back("cxx=tools/other-cxx.sh");
    auto o = run_kiln(tmp.path, args);
    INFO(o.out);
    REQUIRE(o.code == 0);
    const std::string other = read_file(tmp.path / "other.log");
    CHECK(other.find("webmain.cpp") != std::string::npos);
    CHECK(other.find("genmain.cpp") != std::string::npos);
    CHECK(read_file(tmp.path / "web.log").find("webmain.cpp") == std::string::npos);
}

TEST_CASE("KP.3 a badly shaped platform_toolchains is an error naming what is wrong") {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"\"web\"", "platform_toolchains must be a table"},
        {"{ web = 3 }", "platform_toolchains.web must be a table"},
        {"{ \"web\" }", "platform_toolchains keys must be platform names"},
        {"{ [\"web-x\"] = {} }", "'web-x' is not a platform name"},
        {"{ web = { tool = {} } }", "unknown field 'tool' (did you mean 'tools'?)"},
        {"{ web = { tools = \"emcc\" } }", "platform_toolchains.web.tools must be a table"},
        {"{ web = { tools = { cc = true } } }", "platform_toolchains.web.tools.cc must be a non-empty string"},
        {"{ web = { tools = { cc = \"\" } } }", "platform_toolchains.web.tools.cc must be a non-empty string"},
        {"{ web = { exe_suffix = 1 } }", "platform_toolchains.web.exe_suffix must be a string"},
        {"{ web = { exe_suffix = \"/x\" } }", "platform_toolchains.web.exe_suffix must not hold a '/'"},
    };
    for (auto& [value, message] : cases) {
        TempDir tmp;
        auto files = fixture();
        files["kiln.workspace.cluau"] = "workspace \"kp\" {\n  platform_toolchains = " + value + ",\n}\n";
        write_tree(tmp.path, files);
        auto r = run_kiln(tmp.path, {"build", "app:web-dev", "--progress=plain", "--workspace", "."});
        INFO(value);
        INFO(r.out);
        CHECK(r.code == 2);
        CHECK(r.out.find(message) != std::string::npos);
        CHECK(r.out.find("kiln.workspace.cluau:1:") != std::string::npos);
    }
}
