// The cmake_configure rule (spec §7.5): a library's `cmake_configure` runs a
// CMake configure of a source folder in its own build folder and copies the
// files it names into the library's include folder. CMake runs with downloads
// and package registries off and its home inside the build folder, so it
// fetches nothing and writes nothing outside the workspace; the files it
// reports reading (CMake's file API) become the task's inputs.
#include "rules/registry.h"

#include <algorithm>
#include <set>

#include "core/util.h"
#include "nlohmann/json.hpp"

namespace kiln::rules {
namespace builtin {

namespace {

std::string param(const TaskDecl& decl, const std::string& key) {
    auto it = decl.params.find(key);
    return it == decl.params.end() ? std::string() : it->second;
}

std::vector<std::string> indexed(const TaskDecl& decl, const std::string& key) {
    std::vector<std::string> out;
    for (size_t i = 0;; ++i) {
        char k[64];
        snprintf(k, sizeof(k), "%s.%04zu", key.c_str(), i);
        auto it = decl.params.find(k);
        if (it == decl.params.end())
            break;
        out.push_back(it->second);
    }
    return out;
}

// A tool as the manifest spelled it: a path (workspace-relative unless
// absolute) or a name looked up on PATH.
std::string resolve_tool(const fs::path& root, const std::string& spelling) {
    if (spelling.find('/') == std::string::npos) {
        std::string found = util::find_in_path(spelling);
        return found.empty() ? spelling : found;
    }
    fs::path p(spelling);
    return (p.is_absolute() ? p : root / p).lexically_normal().generic_string();
}

std::string strip_slash(std::string s) {
    while (s.size() > 1 && s.back() == '/')
        s.pop_back();
    return s;
}

// The files CMake read to configure, from the file API's cmakeFiles reply,
// as workspace-relative paths. CMake's own modules are left out (the cmake
// binary's hash covers them), and so is anything it generated.
Result<std::vector<std::string>> configure_inputs(const fs::path& root, const fs::path& build,
                                                  const std::string& source_rel) {
    using R = Result<std::vector<std::string>>;
    const fs::path reply = build / ".cmake/api/v1/reply";
    std::error_code ec;
    std::string index;
    for (auto& e : fs::directory_iterator(reply, ec)) {
        const std::string name = e.path().filename().generic_string();
        if (util::starts_with(name, "index-") && name > index)
            index = name;
    }
    if (index.empty())
        return R::fail("CMake wrote no file-API reply (cmake_configure needs CMake 3.14 or newer)");
    auto text = util::read_file(reply / index);
    if (!text.ok())
        return R::fail(text.error);
    auto j = nlohmann::json::parse(*text, nullptr, false);
    std::string files_json;
    if (j.is_object())
        for (auto& o : j.value("objects", nlohmann::json::array()))
            if (o.is_object() && o.value("kind", "") == "cmakeFiles")
                files_json = o.value("jsonFile", "");
    if (files_json.empty())
        return R::fail("CMake's file-API reply has no cmakeFiles object");
    auto files_text = util::read_file(reply / files_json);
    if (!files_text.ok())
        return R::fail(files_text.error);
    auto files = nlohmann::json::parse(*files_text, nullptr, false);
    if (!files.is_object())
        return R::fail("CMake's cmakeFiles reply is not a JSON object");

    // The source folder as CMake saw it (a dependency's link, or the folder
    // it points to), and the workspace root, each as written and resolved.
    const std::string source_abs = strip_slash((root / source_rel).lexically_normal().generic_string());
    std::vector<std::pair<std::string, std::string>> bases = {{source_abs + "/", source_rel + "/"}};
    if (auto canon = fs::canonical(root / source_rel, ec); !ec)
        bases.push_back({strip_slash(canon.generic_string()) + "/", source_rel + "/"});
    const std::string root_abs = strip_slash(root.lexically_normal().generic_string());
    bases.push_back({root_abs + "/", ""});
    if (auto canon = fs::canonical(root, ec); !ec)
        bases.push_back({strip_slash(canon.generic_string()) + "/", ""});
    const std::string reported_source = strip_slash(files.value("paths", nlohmann::json::object()).value("source", ""));

    std::set<std::string> out;
    for (auto& in : files.value("inputs", nlohmann::json::array())) {
        if (!in.is_object() || in.value("isCMake", false) || in.value("isGenerated", false))
            continue;
        std::string p = in.value("path", "");
        if (p.empty())
            continue;
        if (p[0] != '/')
            p = (reported_source.empty() ? source_abs : reported_source) + "/" + p;
        p = fs::path(p).lexically_normal().generic_string();
        for (auto& [abs, rel] : bases)
            if (util::starts_with(p, abs)) {
                const std::string ws_rel = rel + p.substr(abs.size());
                if (fs::is_regular_file(root / ws_rel, ec))
                    out.insert(ws_rel);
                break;
            }
    }
    return R::success(std::vector<std::string>(out.begin(), out.end()));
}

TaskResult run_cmake_configure(TaskCtx& ctx) {
    TaskResult r;
    const TaskDecl& decl = *ctx.decl;
    const fs::path root = fs::absolute(ctx.workspace_root).lexically_normal();
    const std::string source = param(decl, "source");
    const std::string build_rel = param(decl, "build_dir");
    const std::string include_rel = param(decl, "include_dir");
    const auto outputs = indexed(decl, "output");
    const auto entries = indexed(decl, "entry");
    if (source.empty() || build_rel.empty() || include_rel.empty() || outputs.size() != entries.size()) {
        r.error = "cmake_configure: missing params";
        return r;
    }
    const std::string who = "cmake_configure of " + source;

    // A fresh build folder every run: a cache left from earlier options
    // would keep a value that was since removed from the manifest.
    const fs::path build = root / build_rel;
    std::error_code ec;
    fs::remove_all(build, ec);
    const fs::path home = build / "home";
    fs::create_directories(home, ec);
    fs::create_directories(build / ".cmake/api/v1/query", ec);
    if (auto w = util::write_file(build / ".cmake/api/v1/query/cmakeFiles-v1", ""); !w.ok()) {
        r.error = who + ": " + w.error;
        return r;
    }

    std::vector<std::string> argv = {
        param(decl, "tool"),
        "-S", (root / source).lexically_normal().generic_string(),
        "-B", build.generic_string(),
        "-G", param(decl, "generator"),
        "--no-warn-unused-cli",
        "-DCMAKE_MAKE_PROGRAM=" + resolve_tool(root, param(decl, "make_program")),
        "-DCMAKE_BUILD_TYPE=" + param(decl, "build_type"),
        "-DCMAKE_C_COMPILER=" + resolve_tool(root, param(decl, "cc")),
        "-DCMAKE_CXX_COMPILER=" + resolve_tool(root, param(decl, "cxx")),
        "-DFETCHCONTENT_FULLY_DISCONNECTED=ON",
        "-DCMAKE_EXPORT_PACKAGE_REGISTRY=OFF",
        "-DCMAKE_EXPORT_NO_PACKAGE_REGISTRY=ON",
        "-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF",
        "-DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF",
        "-DCMAKE_FIND_PACKAGE_NO_PACKAGE_REGISTRY=ON",
        "-DCMAKE_FIND_PACKAGE_NO_SYSTEM_PACKAGE_REGISTRY=ON",
    };
    const std::string option_prefix = "option.";
    for (auto it = decl.params.lower_bound(option_prefix); it != decl.params.end(); ++it) {
        if (it->first.compare(0, option_prefix.size(), option_prefix) != 0)
            break;
        argv.push_back("-D" + it->first.substr(option_prefix.size()) + "=" + it->second);
    }
    // The caller's CMake settings, compilers and flags never reach the
    // configure; its home-directory files go to the build folder.
    const std::map<std::string, std::string> env = {
        {"HOME", home.generic_string()},
        {"XDG_CONFIG_HOME", (home / ".config").generic_string()},
        {"XDG_CACHE_HOME", (home / ".cache").generic_string()},
        {"XDG_DATA_HOME", (home / ".local/share").generic_string()},
        {"XDG_STATE_HOME", (home / ".local/state").generic_string()},
    };
    const std::vector<std::string> unset = {"CMAKE_", "CTEST_", "CC", "CXX", "CFLAGS", "CXXFLAGS",
                                            "CPPFLAGS", "LDFLAGS", "XDG_", "DESTDIR"};
    std::string out;
    const int rc = util::run_process(argv, root, &out, env, unset, true);
    // A clean configure says nothing; a failed one or one with warnings
    // shows CMake's output.
    if (!out.empty() && (rc != 0 || out.find("CMake Warning") != std::string::npos ||
                         out.find("CMake Deprecation Warning") != std::string::npos))
        ctx.log(out);
    if (rc != 0) {
        r.error = who + " failed (" + std::to_string(rc) + "); CMake's log is " + build_rel +
                  "/CMakeFiles/CMakeConfigureLog.yaml";
        return r;
    }

    auto inputs = configure_inputs(root, build, source);
    if (!inputs.ok()) {
        r.error = who + ": " + inputs.error;
        return r;
    }
    for (auto& in : *inputs)
        ctx.report_dep(in);

    // An output holding a path of this checkout would make everything built
    // from it differ between checkouts.
    std::set<std::string> forbidden = {strip_slash(root.generic_string()),
                                       strip_slash((root / source).lexically_normal().generic_string())};
    if (auto canon = fs::canonical(root, ec); !ec)
        forbidden.insert(strip_slash(canon.generic_string()));
    if (auto canon = fs::canonical(root / source, ec); !ec)
        forbidden.insert(strip_slash(canon.generic_string()));
    for (size_t i = 0; i < outputs.size(); ++i) {
        auto bytes = util::read_file(build / outputs[i]);
        if (!bytes.ok()) {
            r.error = who + ": the configure wrote no " + outputs[i] + " (in " + build_rel + ")";
            return r;
        }
        for (auto& f : forbidden)
            if (bytes->find(f) != std::string::npos) {
                r.error = who + ": " + outputs[i] + " holds the absolute path " + f +
                          ", so what's built from it would differ between checkouts; it can't be an output";
                return r;
            }
        const fs::path dst = root / include_rel / entries[i];
        fs::create_directories(dst.parent_path(), ec);
        if (auto w = util::write_file(dst, *bytes); !w.ok()) {
            r.error = who + ": " + w.error;
            return r;
        }
    }
    r.outputs = decl.declared_outputs;
    r.ok = true;
    return r;
}

} // namespace

void register_cmake_configure() {
    register_rule("cmake_configure", 1, run_cmake_configure);
}

} // namespace builtin
} // namespace kiln::rules
