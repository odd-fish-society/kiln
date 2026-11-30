// The cmake_configure rule (spec §7.5): a library's `cmake_configure` runs a
// CMake configure of a copy of a source folder and copies the files it names
// into the library's include folder. CMake runs on the copy, with downloads
// and package registries off and its home inside the task's folder, so it
// can't change the source (zlib's renames a header in it), fetches nothing
// and writes nothing outside the workspace; the files it reports reading
// (CMake's file API) become the task's inputs.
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

// The source as CMake gets it: every file and link, without version-control
// folders or Kiln's state, each file writable as in a checkout of its own. A
// link that stays inside the source is copied as it is; one leading out of it
// points at its target, so the copy reads what the source would.
Result<void> copy_source(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::create_directories(to, ec);
    if (ec)
        return Result<void>::fail("can't create " + to.generic_string() + ": " + ec.message());
    fs::recursive_directory_iterator it(from, fs::directory_options::none, ec), end;
    if (ec)
        return Result<void>::fail("can't read " + from.generic_string() + ": " + ec.message());
    for (; it != end; it.increment(ec)) {
        if (ec)
            return Result<void>::fail("can't read " + from.generic_string() + ": " + ec.message());
        // Lexically: fs::relative resolves links, which would name a link by
        // its target.
        const fs::path rel = it->path().lexically_relative(from);
        const std::string name = it->path().filename().generic_string();
        const fs::path dst = to / rel;
        const auto st = it->symlink_status(ec);
        if (name == ".git" || name == ".jj" || name == ".hg" || name == ".svn" || name == ".kiln") {
            if (fs::is_directory(st))
                it.disable_recursion_pending();
            continue;
        }
        if (fs::is_symlink(st)) {
            const fs::path target = fs::read_symlink(it->path(), ec);
            if (ec)
                return Result<void>::fail("can't read the link " + it->path().generic_string() + ": " + ec.message());
            const fs::path within = target.is_absolute()
                                        ? target
                                        : (it->path().parent_path() / target).lexically_normal();
            const std::string inner = within.lexically_relative(from).generic_string();
            if (!target.is_absolute() && !inner.empty() && inner != ".." && !util::starts_with(inner, "../"))
                fs::create_symlink(target, dst, ec);
            else
                fs::create_symlink(fs::weakly_canonical(within, ec), dst, ec);
        } else if (fs::is_directory(st)) {
            fs::create_directories(dst, ec);
        } else if (fs::is_regular_file(st)) {
            fs::copy_file(it->path(), dst, fs::copy_options::overwrite_existing, ec);
            if (!ec)
                fs::permissions(dst, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, ec);
        }
        if (ec)
            return Result<void>::fail("can't copy " + it->path().generic_string() + ": " + ec.message());
    }
    return Result<void>::success();
}

// Whether `text` holds `path` as a whole path: not the start of a longer
// name ("/app" in "/apples") and not the end of a longer path ("/app" in
// "/usr/app"), though it may follow a flag ("-I/app").
bool holds_path(const std::string& text, const std::string& path) {
    auto name_char = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
               c == '_' || c == '-' || c == '~' || c == '+';
    };
    for (size_t at = text.find(path); at != std::string::npos; at = text.find(path, at + 1)) {
        const size_t after_at = at + path.size();
        if (after_at < text.size() && name_char(text[after_at]))
            continue;
        // The name before it, if any, must not itself follow a '/'.
        size_t b = at;
        while (b > 0 && name_char(text[b - 1]))
            --b;
        if (b > 0 && text[b - 1] == '/')
            continue;
        return true;
    }
    return false;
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
                                                  const fs::path& copy, const std::string& source_rel) {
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

    // The copy CMake configured stands for the source folder; a file outside
    // it is the workspace's. Each is matched as written and resolved.
    const std::string source_abs = strip_slash(copy.lexically_normal().generic_string());
    std::vector<std::pair<std::string, std::string>> bases = {{source_abs + "/", source_rel + "/"}};
    if (auto canon = fs::canonical(copy, ec); !ec)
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

    // A fresh folder every run: a cache left from earlier options would keep
    // a value that was since removed from the manifest, and an output since
    // dropped from it would stay on the include path.
    const fs::path task_dir = root / build_rel;
    const fs::path copy = task_dir / "source";
    const fs::path build = task_dir / "build";
    std::error_code ec;
    fs::remove_all(task_dir, ec);
    fs::remove_all(root / include_rel, ec);
    if (auto c = copy_source(root / source, copy); !c.ok()) {
        r.error = who + ": " + c.error;
        return r;
    }
    const fs::path home = task_dir / "home";
    fs::create_directories(home, ec);
    fs::create_directories(build / ".cmake/api/v1/query", ec);
    if (auto w = util::write_file(build / ".cmake/api/v1/query/cmakeFiles-v1", ""); !w.ok()) {
        r.error = who + ": " + w.error;
        return r;
    }

    std::vector<std::string> argv = {
        param(decl, "tool"),
        "-S", copy.generic_string(),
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
        const std::string key = it->first.substr(option_prefix.size());
        const bool path = decl.params.count("path_option." + key) != 0;
        argv.push_back("-D" + key + "=" +
                       (path ? (root / it->second).lexically_normal().generic_string() : it->second));
    }
    // The caller's CMake settings, compilers and flags never reach the
    // configure; its home-directory files go to the build folder.
    const std::map<std::string, std::string> env = {
        {"HOME", home.generic_string()},
        {"XDG_CONFIG_HOME", (home / ".config").generic_string()},
        {"XDG_CACHE_HOME", (home / ".cache").generic_string()},
        {"XDG_DATA_HOME", (home / ".local/share").generic_string()},
        {"XDG_STATE_HOME", (home / ".local/state").generic_string()},
        {"GIT_CEILING_DIRECTORIES", task_dir.generic_string()},
    };
    // Nor do pkg-config's variables or the compilers' search paths, nor git's
    // (a configure asking git for a version must not reach the caller's
    // repository, nor, through the copy's place inside .kiln/, the
    // workspace's: discovery stops at the task's folder).
    const std::vector<std::string> unset = {"CMAKE_", "CTEST_", "CC", "CXX", "CFLAGS", "CXXFLAGS", "CPPFLAGS",
                                            "LDFLAGS", "XDG_", "DESTDIR", "PKG_CONFIG", "CPATH",
                                            "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH",
                                            "LIBRARY_PATH", "GIT_"};
    std::string out;
    // From the build folder: a configure's commands run there, so a git it
    // asks finds no repository below the task's folder.
    fs::create_directories(build, ec);
    const int rc = util::run_process(argv, build, &out, env, unset, true);
    // CMake 4 calls --no-warn-unused-cli deprecated; older ones have no other
    // spelling, so the notice is dropped.
    const std::string deprecated = "The --no-warn-unused-cli option is deprecated.  Use -Wno-unused-cli instead.\n";
    for (size_t at = out.find(deprecated); at != std::string::npos; at = out.find(deprecated))
        out.erase(at, deprecated.size());
    // A clean configure says nothing; a failed one or one with warnings
    // shows CMake's output.
    if (!out.empty() && (rc != 0 || out.find("CMake Warning") != std::string::npos ||
                         out.find("CMake Deprecation Warning") != std::string::npos))
        ctx.log(out);
    if (rc != 0) {
        r.error = who + " failed (" + std::to_string(rc) + "); CMake's logs are in " + build_rel +
                  "/build/CMakeFiles/";
        return r;
    }

    auto inputs = configure_inputs(root, build, copy, source);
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
            r.error = who + ": the configure wrote no " + outputs[i] + " (in " + build_rel + "/build)";
            return r;
        }
        for (auto& f : forbidden)
            if (holds_path(*bytes, f)) {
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
