#include "workspace/workspace.h"

#include <algorithm>
#include <deque>
#include <set>

#include "core/util.h"
#include "luau/manifest_env.h"

namespace kiln {

namespace {

bool declared_fully(const luau::DependencyDecl& d) {
    return (!d.git.empty() && !d.commit.empty()) || (!d.archive.empty() && !d.sha256.empty());
}

std::string missing_table(const luau::DependencyDecl& d) {
    return d.file + ": dependency '" + d.name + "' needs its table: dependency \"" + d.name +
           "\" { git = \"...\", commit = \"...\" } or { archive = \"...\", sha256 = \"...\" }";
}

DependencyConfig to_config(const luau::DependencyDecl& d) {
    DependencyConfig c;
    c.name = d.name;
    c.git = d.git;
    c.commit = d.commit;
    c.archive = d.archive;
    c.sha256 = d.sha256;
    c.format = d.format;
    c.strip = d.strip;
    c.site = d.file;
    return c;
}

} // namespace

std::string host_platform() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

Result<std::string> find_manifest(const fs::path& dir, const std::string& stem, const fs::path& root) {
    std::error_code ec;
    if (fs::is_regular_file(dir / (stem + ".luau"), ec)) {
        fs::path at = root.empty() ? dir / (stem + ".luau") : fs::relative(dir / (stem + ".luau"), root, ec);
        return Result<std::string>::fail(luau::cluau_only_error(util::norm(at.generic_string())));
    }
    return Result<std::string>::success(fs::is_regular_file(dir / (stem + ".cluau"), ec) ? stem + ".cluau" : "");
}

Result<fs::path> find_workspace_root(const fs::path& start) {
    fs::path dir = fs::absolute(start);
    for (;;) {
        auto file = find_manifest(dir, "kiln.workspace", {});
        if (!file.ok())
            return Result<fs::path>::fail(file.error);
        if (!file->empty())
            return Result<fs::path>::success(dir);
        auto parent = dir.parent_path();
        if (parent == dir)
            break;
        dir = parent;
    }
    return Result<fs::path>::fail(
        "no kiln.workspace.cluau found from " + start.generic_string() +
        " (are you inside a Kiln workspace?)");
}

Result<Workspace> load_workspace(const fs::path& root) {
    std::error_code ec;
    auto workspace_file = find_manifest(root, "kiln.workspace", root);
    if (!workspace_file.ok())
        return Result<Workspace>::fail(workspace_file.error);
    if (workspace_file->empty())
        return Result<Workspace>::fail("no kiln.workspace.cluau in " +
                                       root.generic_string());

    Workspace ws;
    std::vector<luau::PluginRootDecl> includes;
    ws.root = fs::absolute(root);
    ws.workspace_file = *workspace_file;
    ws.config.plugin_roots = {{"plugins", ""}}; // back-compat default (spec §0)

    // Workspace file.
    luau::ManifestEnvOptions wopts;
    wopts.workspace_root = ws.root;
    wopts.manifest_dir = ws.root;
    wopts.kind = luau::FileKind::Workspace;
    auto wres = luau::evaluate_file(ws.root / ws.workspace_file, wopts);
    if (!wres.ok())
        return Result<Workspace>::fail(ws.workspace_file + ": " + wres.error);
    ws.commands = wres->decls.commands;
    for (auto& d : wres->decls.dependencies) {
        if (!declared_fully(d))
            return Result<Workspace>::fail(missing_table(d));
        ws.config.dependencies.push_back(to_config(d));
    }
    if (wres->decls.workspace) {
        auto& w = *wres->decls.workspace;
        ws.config.name = w.name;
        ws.config.pools = w.pools;
        ws.config.jobs = w.jobs;
        ws.config.tools = w.tools;
        ws.config.rules = w.rules;
        ws.config.link_record = w.link_record;
        ws.config.test_target = w.test_target;
        if (!w.smoke_suite.empty())
            ws.config.smoke_suite = w.smoke_suite;
        ws.config.smoke_hamr = w.smoke_hamr;
        ws.config.strict_globs = w.strict_globs;
        ws.config.cpp_std = w.cpp_std;
        ws.config.c_std = w.c_std;
        ws.config.env_allow = w.env_allow;
        ws.config.default_config = w.default_config;
        ws.config.system_libs = w.system_libs;
        ws.config.share_store = w.share_store;
        includes = w.workspaces;
        if (w.plugin_roots_declared) {
            ws.config.plugin_roots.clear();
            for (auto& pr : w.plugin_roots) {
                ws.config.plugin_roots.push_back(
                    {util::norm(pr.path), pr.layer});
            }
        }
    }

    // ---- plugin_roots validation (spec §0) -----------------------------------
    auto& roots = ws.config.plugin_roots;
    {
        bool any_layered = false, any_unlayered = false;
        for (auto& pr : roots) {
            if (pr.path.empty())
                return Result<Workspace>::fail(
                    "plugin_roots: root path must not be empty");
            if (pr.path[0] == '/' || pr.path == ".." ||
                util::starts_with(pr.path, "../"))
                return Result<Workspace>::fail(
                    "plugin_roots: root path must be workspace-relative: '" +
                    pr.path + "'");
            if (pr.layer.empty())
                any_unlayered = true;
            else
                any_layered = true;
        }
        // Mixed layered/unlayered roots ⇒ config error.
        if (any_layered && any_unlayered)
            return Result<Workspace>::fail(
                "plugin_roots: either every root declares a layer or none do "
                "(mixed layered/unlayered roots)");
        ws.layered = any_layered;
        // No root may equal or be a path-prefix of another.
        for (size_t i = 0; i < roots.size(); ++i) {
            for (size_t j = i + 1; j < roots.size(); ++j) {
                auto& a = roots[i].path;
                auto& b = roots[j].path;
                if (a == b || util::starts_with(a, b + "/") ||
                    util::starts_with(b, a + "/"))
                    return Result<Workspace>::fail(
                        "plugin_roots: root '" + a + "' overlaps root '" + b +
                        "' (no root may equal or contain another)");
            }
        }
        // Duplicate layer names ⇒ config error (one root per layer).
        if (any_layered) {
            std::map<std::string, std::string> layer_of;
            for (auto& pr : roots) {
                auto [it, inserted] = layer_of.try_emplace(pr.layer, pr.path);
                if (!inserted)
                    return Result<Workspace>::fail(
                        "plugin_roots: duplicate layer '" + pr.layer +
                        "' (declared by '" + it->second + "' and '" + pr.path +
                        "')");
            }
        }
    }

    // ---- discovery: <root>/*/plugin.build.cluau, one level per root -----------
    for (size_t ri = 0; ri < roots.size(); ++ri) {
        auto dirs = util::list_dirs(ws.root / roots[ri].path);
        if (!dirs.ok())
            continue; // missing root directory is legal (zero plugins)
        for (auto& d : *dirs) {
            auto manifest = find_manifest(d, "plugin.build", ws.root);
            if (!manifest.ok())
                return Result<Workspace>::fail(manifest.error);
            if (!manifest->empty()) {
                std::string name = d.filename().generic_string();
                std::string manifest_rel = util::norm(
                    fs::relative(d / *manifest, ws.root).generic_string());
                auto [it, inserted] =
                    ws.plugin_manifest_paths.try_emplace(name, manifest_rel);
                if (!inserted)
                    return Result<Workspace>::fail(
                        "duplicate plugin '" + name + "' (" + it->second +
                        " vs " + manifest_rel + ")");
                ws.plugins.push_back(name);
                ws.plugin_layer[name] = roots[ri].layer;
                ws.plugin_layer_index[name] = static_cast<int>(ri);
            }
        }
    }
    std::sort(ws.plugins.begin(), ws.plugins.end());

    // Targets: <base>/build/*.target.cluau. A build/*.target.luau left from
    // before is an error; other .luau files in build/ are not Kiln's and are
    // left alone.
    auto load_targets = [&](const std::string& base) -> Result<void> {
        luau::ManifestEnvOptions topts;
        topts.workspace_root = ws.root;
        topts.manifest_dir = ws.root / base / "build";
        if (!base.empty())
            topts.require_root = ws.root / base;
        topts.kind = luau::FileKind::TargetFile;
        auto build_dir = ws.root / base / "build";
        if (!fs::is_directory(build_dir, ec))
            return Result<void>::success();
        std::vector<fs::path> files;
        for (auto& e : fs::directory_iterator(build_dir, ec)) {
            const std::string name = e.path().filename().generic_string();
            if (!e.is_regular_file(ec) || name.find(".target.") == std::string::npos)
                continue;
            std::string rel_name = util::norm(e.path().lexically_normal().lexically_relative(ws.root).generic_string());
            if (e.path().extension() == ".luau")
                return Result<void>::fail(luau::cluau_only_error(rel_name));
            if (e.path().extension() == ".cluau")
                files.push_back(e.path());
        }
        std::sort(files.begin(), files.end());
        for (auto& f : files) {
            auto tres = luau::evaluate_file(f, topts);
            if (!tres.ok())
                return Result<void>::fail(f.generic_string() + ": " + tres.error);
            if (!tres->decls.target)
                return Result<void>::fail(f.generic_string() + ": missing `target` declaration");
            auto t = *tres->decls.target;
            std::string rel = util::norm(f.lexically_normal().lexically_relative(ws.root).generic_string());
            if (ws.targets.count(t.name))
                return Result<void>::fail("duplicate target '" + t.name + "' (" + rel + " vs " +
                                          ws.target_files[t.name] + ")");
            ws.targets[t.name] = t;
            ws.target_files[t.name] = rel;
            if (!base.empty())
                ws.target_origin[t.name] = base;
        }
        return Result<void>::success();
    };
    if (auto r = load_targets(""); !r.ok())
        return Result<Workspace>::fail(r.error);

    // ---- composition: workspaces built as part of this one (spec §6.10) -------
    // The plugins currently held by an included workspace's wrapper of one of
    // its own dependencies, and the dependencies an included workspace added:
    // a wrapper gives way to any other plugin of its name, and its dependency
    // goes with it.
    std::set<std::string> wrapper_held;
    std::set<std::string> included_deps;
    // `p` inside `root` once links are resolved: a link to a folder outside
    // would read sources the workspace doesn't hold.
    auto inside = [](const fs::path& root, const fs::path& p, std::string* real_out) {
        std::error_code cec;
        const fs::path real_root = fs::weakly_canonical(root, cec);
        const fs::path real = fs::weakly_canonical(p, cec);
        *real_out = real.generic_string();
        const std::string rel = cec ? std::string() : util::norm(real.lexically_relative(real_root).generic_string());
        return !(cec || rel.empty() || rel == "." || rel == ".." || util::starts_with(rel, "../"));
    };
    // A dependency an included workspace brings: fetched into this workspace's
    // store unless one of that name is already declared (the first declaration
    // wins; a different pin is a warning).
    auto add_dependency = [&](const DependencyConfig& d) {
        auto same = std::find_if(ws.config.dependencies.begin(), ws.config.dependencies.end(),
                                 [&](const DependencyConfig& c) { return c.name == d.name; });
        if (same != ws.config.dependencies.end()) {
            if (same->pin() != d.pin() || same->source() != d.source())
                ws.warnings.push_back("dependency '" + d.name + "' is pinned at " + same->pin().substr(0, 12) + " (" +
                                      same->site + ") and at " + d.pin().substr(0, 12) + " (" + d.site +
                                      "); the first is used");
            return false;
        }
        ws.config.dependencies.push_back(d);
        return true;
    };
    // The commit a folder's own git checkout is at, or "" (not a checkout of
    // its own, or no git).
    auto folder_commit = [&](const std::string& base) -> std::string {
        std::error_code gec;
        if (!fs::exists(ws.root / base / ".git", gec))
            return "";
        std::string out;
        if (util::run_process({"git", "-C", (ws.root / base).string(), "rev-parse", "HEAD"}, ws.root, &out) != 0)
            return "";
        return std::string(util::trim(out));
    };

    // Entries are taken breadth first: every entry of a workspace before any
    // entry the workspaces they include bring, so the consumer's own come
    // first. A later entry naming a workspace already included gives way.
    struct Entry {
        luau::PluginRootDecl decl;
        std::string from;                   // the listing workspace's folder ("" = this one)
        std::string from_file;              // its workspace file, for messages
        std::vector<DependencyConfig> deps; // the dependencies that file declares
        bool nested = false;
        std::string layer;                  // a nested entry joins its includer's layer
        int layer_index = 0;
    };
    struct Seen {
        std::string base, commit, site;
        bool folder = false;
    };
    std::map<std::string, Seen> seen;
    std::deque<Entry> queue;
    for (auto& inc : includes)
        queue.push_back({inc, "", ws.workspace_file, ws.config.dependencies, false, "", 0});
    // A nested entry for a workspace already included is skipped; both pins
    // known and different is a warning.
    auto gives_way = [&](const std::string& name, const std::string& commit, const std::string& site) {
        auto it = seen.find(name);
        if (it == seen.end())
            return false;
        const std::string first = it->second.folder ? folder_commit(it->second.base) : it->second.commit;
        if (!commit.empty() && !first.empty() && commit != first)
            ws.warnings.push_back("workspace '" + name + "' is included at " + first.substr(0, 12) + " (" +
                                  it->second.site + ") and at " + commit.substr(0, 12) + " (" + site +
                                  "); the first is used");
        return true;
    };

    while (!queue.empty()) {
        Entry e = std::move(queue.front());
        queue.pop_front();
        const auto& inc = e.decl;
        std::string base, name, commit, site;
        const bool from_dependency = !inc.dependency.empty();
        if (from_dependency) {
            auto dep = std::find_if(e.deps.begin(), e.deps.end(),
                                    [&](const DependencyConfig& c) { return c.name == inc.dependency; });
            if (dep == e.deps.end())
                return Result<Workspace>::fail(e.from_file + ": workspaces: dependency '" + inc.dependency +
                                               "' isn't declared there (dependency \"" + inc.dependency +
                                               "\" { git = \"...\", commit = \"...\" })");
            name = dep->name;
            commit = dep->pin();
            site = dep->site;
            base = ".kiln/deps/" + name;
            ws.dependency_workspaces = true;
            if (e.nested && gives_way(name, commit, site))
                continue;
            if (e.nested)
                add_dependency(*dep);
            if (!fs::exists(ws.root / base, ec)) {
                // Not fetched yet: a build fetches it and loads the workspace again.
                ws.pending_workspaces.push_back(name);
                continue;
            }
        } else {
            const std::string rel = util::norm(inc.path);
            if (rel.empty() || rel == "." || rel[0] == '/' || rel == ".." || util::starts_with(rel, "../"))
                return Result<Workspace>::fail((e.nested ? e.from_file + ": " : std::string()) + "workspaces: '" +
                                               inc.path + "' must be a folder inside " +
                                               (e.nested ? "its workspace" : "the workspace"));
            base = e.from.empty() ? rel : util::norm(e.from + "/" + rel);
            std::string real;
            if (!inside(ws.root / e.from, ws.root / base, &real))
                return Result<Workspace>::fail((e.nested ? e.from_file + ": " : std::string()) + "workspaces: '" +
                                               inc.path + "' leads outside " +
                                               (e.nested ? "its workspace" : "the workspace") + " (" + real + ")");
            site = base;
        }
        auto inc_file = find_manifest(ws.root / base, "kiln.workspace", ws.root);
        if (!inc_file.ok())
            return Result<Workspace>::fail(inc_file.error);
        if (inc_file->empty())
            return Result<Workspace>::fail(
                from_dependency ? "workspaces: dependency '" + name + "' holds no kiln.workspace.cluau"
                                : "workspaces: " + base + " holds no kiln.workspace.cluau" +
                                      " (a git submodule not checked out?)");
        std::string layer = e.layer;
        int layer_index = e.layer_index;
        if (!e.nested) {
            layer = inc.layer;
            layer_index = 0;
            if (ws.layered) {
                if (inc.layer.empty())
                    return Result<Workspace>::fail("workspaces: '" + base +
                                                   "' needs a layer (the plugin roots declare layers)");
                int found = -1;
                for (size_t ri = 0; ri < roots.size(); ++ri)
                    if (roots[ri].layer == inc.layer)
                        found = static_cast<int>(ri);
                if (found < 0)
                    return Result<Workspace>::fail("workspaces: '" + base + "' names layer '" + inc.layer +
                                                   "', which no plugin root declares");
                layer_index = found;
            } else if (!inc.layer.empty()) {
                return Result<Workspace>::fail("workspaces: '" + base + "' names layer '" + inc.layer +
                                               "', but the plugin roots declare no layers");
            }
        }

        luau::ManifestEnvOptions iopts;
        iopts.workspace_root = ws.root;
        iopts.manifest_dir = ws.root / base;
        iopts.require_root = ws.root / base;
        iopts.kind = luau::FileKind::Workspace;
        auto ires = luau::evaluate_file(ws.root / base / *inc_file, iopts);
        if (!ires.ok())
            return Result<Workspace>::fail(base + "/" + *inc_file + ": " + ires.error);
        const std::string inc_file_rel = base + "/" + *inc_file;
        const std::string ws_name = ires->decls.workspace ? ires->decls.workspace->name : "";
        if (from_dependency && ws_name != name)
            return Result<Workspace>::fail(e.from_file + ": workspaces: dependency '" + name + "' holds workspace '" +
                                           ws_name + "'; a dependency is included only by its workspace's name");
        if (!from_dependency) {
            name = ws_name;
            if (e.nested && !name.empty() && gives_way(name, folder_commit(base), site))
                continue;
        }
        if (!name.empty() && !seen.count(name))
            seen[name] = {base, from_dependency ? commit : "", site, !from_dependency};

        std::vector<PluginRoot> inc_roots = {{"plugins", ""}};
        std::vector<luau::PluginRootDecl> nested;
        if (ires->decls.workspace) {
            auto& iw = *ires->decls.workspace;
            nested = iw.workspaces;
            if (iw.plugin_roots_declared) {
                inc_roots.clear();
                for (auto& pr : iw.plugin_roots) {
                    const std::string path = util::norm(pr.path);
                    std::string real;
                    if (path.empty() || path[0] == '/' || path == ".." || util::starts_with(path, "../") ||
                        (fs::exists(ws.root / base / path) && !inside(ws.root / base, ws.root / base / path, &real)))
                        return Result<Workspace>::fail(inc_file_rel +
                                                       ": plugin_roots: root path must be relative to its "
                                                       "workspace and inside it: '" + pr.path + "'");
                    inc_roots.push_back({path, pr.layer});
                }
            }
        }

        // Its plugins join in the given layer. A plugin of the consumer's own
        // with the same name replaces it. A plugin wrapping one of its own
        // dependencies (one named like a `dependency`) gives way to any other
        // plugin of that name, the first such wrapper included; a real plugin
        // arriving later replaces an earlier workspace's wrapper. Any other
        // duplicate is an error. Paths stay under the folder as written (a
        // dependency's is a link into the store).
        std::set<std::string> own_deps;
        for (auto& d : ires->decls.dependencies)
            own_deps.insert(d.name);
        for (auto& r : inc_roots) {
            auto dirs = util::list_dirs(ws.root / base / r.path);
            if (!dirs.ok())
                continue;
            for (auto& d : *dirs) {
                auto manifest = find_manifest(d, "plugin.build", ws.root);
                if (!manifest.ok())
                    return Result<Workspace>::fail(manifest.error);
                if (manifest->empty())
                    continue;
                std::string name_p = d.filename().generic_string();
                std::string manifest_rel = util::norm((d / *manifest).lexically_normal().lexically_relative(ws.root).generic_string());
                const bool wrapper = own_deps.count(name_p) > 0;
                auto have = ws.plugin_manifest_paths.find(name_p);
                if (have != ws.plugin_manifest_paths.end()) {
                    if (!ws.plugin_origin.count(name_p) || wrapper) {
                        ws.replaced_plugins[name_p] = manifest_rel;
                        continue;
                    }
                    if (!wrapper_held.count(name_p))
                        return Result<Workspace>::fail("duplicate plugin '" + name_p + "' (" + have->second +
                                                       " vs " + manifest_rel + ")");
                    // An earlier workspace's wrapper gives way to this plugin,
                    // and the dependency it wrapped isn't fetched.
                    ws.replaced_plugins[name_p] = have->second;
                    have->second = manifest_rel;
                    ws.plugin_layer[name_p] = layer;
                    ws.plugin_layer_index[name_p] = layer_index;
                    ws.plugin_origin[name_p] = base;
                    wrapper_held.erase(name_p);
                    if (included_deps.erase(name_p)) {
                        auto& deps = ws.config.dependencies;
                        deps.erase(std::remove_if(deps.begin(), deps.end(),
                                                  [&](const DependencyConfig& c) { return c.name == name_p; }),
                                   deps.end());
                    }
                    continue;
                }
                ws.plugin_manifest_paths[name_p] = manifest_rel;
                ws.plugins.push_back(name_p);
                ws.plugin_layer[name_p] = layer;
                ws.plugin_layer_index[name_p] = layer_index;
                ws.plugin_origin[name_p] = base;
                if (wrapper)
                    wrapper_held.insert(name_p);
            }
        }

        // Its dependencies: fetched into this workspace's store when its own
        // wrapper plugin of that name is the one used. The consumer's own
        // declaration of a name wins (a different pin is a warning). One its
        // own `workspaces` entry names is the entry's: fetched only if that
        // workspace is included.
        std::set<std::string> entry_deps;
        for (auto& n : nested)
            if (!n.dependency.empty())
                entry_deps.insert(n.dependency);
        std::vector<DependencyConfig> declared;
        for (auto& d : ires->decls.dependencies) {
            if (!declared_fully(d))
                return Result<Workspace>::fail(missing_table(d));
            declared.push_back(to_config(d));
            if (entry_deps.count(d.name))
                continue;
            auto same = std::find_if(ws.config.dependencies.begin(), ws.config.dependencies.end(),
                                     [&](const DependencyConfig& c) { return c.name == d.name; });
            if (same == ws.config.dependencies.end()) {
                auto owner = ws.plugin_origin.find(d.name);
                if (ws.plugin_manifest_paths.count(d.name) && (owner == ws.plugin_origin.end() || owner->second != base))
                    continue; // another plugin of that name stands in for it
            }
            if (add_dependency(declared.back()))
                included_deps.insert(d.name);
        }

        if (auto r = load_targets(base); !r.ok())
            return Result<Workspace>::fail(r.error);

        for (auto& n : nested)
            queue.push_back({n, base, inc_file_rel, declared, true, layer, layer_index});
    }
    std::sort(ws.plugins.begin(), ws.plugins.end());

    return Result<Workspace>::success(std::move(ws));
}

void apply_tool_overrides(Workspace& ws,
                          const std::vector<std::pair<std::string, std::string>>& tools) {
    for (auto& [name, path] : tools)
        ws.config.tools[name] = path;
}

} // namespace kiln
