#include "luau/decl.h"

#include <algorithm>

#include "nlohmann/json.hpp"

namespace kiln::luau {

using json = nlohmann::json;

namespace {
json strvec(const std::vector<std::string>& v) {
    json j = json::array();
    for (auto& s : v)
        j.push_back(s);
    return j;
}
std::vector<std::string> to_strvec(const json& j) {
    std::vector<std::string> out;
    if (j.is_array())
        for (auto& s : j)
            out.push_back(s.get<std::string>());
    return out;
}

json cmake_to_json(const CMakeConfigureDecl& c) {
    json options = json::object();
    for (auto& [k, v] : c.options)
        options[k] = v;
    return {{"source", c.source},           {"options", options},
            {"path_options", strvec(c.path_options)}, {"outputs", strvec(c.outputs)},
            {"entries", strvec(c.entries)},         {"inputs", strvec(c.inputs)}};
}

void cmake_from_json(const json& v, std::optional<CMakeConfigureDecl>& out) {
    if (!v.contains("cmake_configure"))
        return;
    const json& j = v["cmake_configure"];
    CMakeConfigureDecl c;
    c.source = j.value("source", "");
    const json& options = j.value("options", json::object());
    for (auto it = options.begin(); it != options.end(); ++it)
        c.options[it.key()] = it.value().get<std::string>();
    c.path_options = to_strvec(j.value("path_options", json::array()));
    c.outputs = to_strvec(j.value("outputs", json::array()));
    c.entries = to_strvec(j.value("entries", json::array()));
    c.inputs = to_strvec(j.value("inputs", json::array()));
    out = std::move(c);
}
json strmap(const std::map<std::string, std::string>& m) {
    json j = json::object();
    for (auto& [k, v] : m)
        j[k] = v;
    return j;
}
json actions_json(const std::vector<ActionDecl>& actions) {
    json j = json::array();
    for (auto& a : actions)
        j.push_back({{"primary", a.primary},
                     {"kind", a.kind},
                     {"tool", a.tool},
                     {"tool_path", a.tool_path},
                     {"args", strvec(a.args)},
                     {"env", strmap(a.env)},
                     {"inputs", strvec(a.inputs)},
                     {"outputs", strvec(a.outputs)},
                     {"depfile", a.depfile},
                     {"dyndep", a.dyndep},
                     {"scan", a.scan},
                     {"asset", a.asset}});
    // Written only when set, so a DeclSet without them keeps its bytes.
    for (size_t i = 0; i < actions.size(); ++i) {
        const ActionDecl& a = actions[i];
        if (!a.optional_inputs.empty())
            j[i]["optional_inputs"] = strvec(a.optional_inputs);
        if (!a.provides.empty())
            j[i]["provides"] = strmap(a.provides);
        if (!a.asset_id.empty())
            j[i]["asset_id"] = a.asset_id;
        if (!a.asset_tags.empty())
            j[i]["asset_tags"] = strvec(a.asset_tags);
        if (a.asset_type >= 0)
            j[i]["asset_type"] = a.asset_type;
        if (!a.stdout_path.empty())
            j[i]["stdout"] = a.stdout_path;
        if (!a.scan_dirs.empty())
            j[i]["scan_dirs"] = strvec(a.scan_dirs);
        if (!a.module_sources.empty())
            j[i]["module_sources"] = strvec(a.module_sources);
    }
    return j;
}
std::vector<ActionDecl> actions_from_json(const json& j) {
    std::vector<ActionDecl> out;
    if (!j.is_array())
        return out;
    for (auto& v : j) {
        ActionDecl a;
        a.primary = v.value("primary", "");
        a.kind = v.value("kind", "exec");
        a.tool = v.value("tool", "");
        a.tool_path = v.value("tool_path", "");
        a.args = to_strvec(v.value("args", json::array()));
        const json& env = v.value("env", json::object());
        for (auto it = env.begin(); it != env.end(); ++it)
            a.env[it.key()] = it.value().get<std::string>();
        a.inputs = to_strvec(v.value("inputs", json::array()));
        a.outputs = to_strvec(v.value("outputs", json::array()));
        a.depfile = v.value("depfile", "");
        a.dyndep = v.value("dyndep", "");
        a.scan = v.value("scan", "");
        a.asset = v.value("asset", "");
        a.optional_inputs = to_strvec(v.value("optional_inputs", json::array()));
        const json& provides = v.value("provides", json::object());
        for (auto it = provides.begin(); it != provides.end(); ++it)
            a.provides[it.key()] = it.value().get<std::string>();
        a.asset_id = v.value("asset_id", "");
        a.asset_tags = to_strvec(v.value("asset_tags", json::array()));
        a.asset_type = v.value("asset_type", int64_t(-1));
        a.stdout_path = v.value("stdout", "");
        a.scan_dirs = to_strvec(v.value("scan_dirs", json::array()));
        a.module_sources = to_strvec(v.value("module_sources", json::array()));
        out.push_back(std::move(a));
    }
    return out;
}
} // namespace

std::string decl_set_to_json(const DeclSet& decls) {
    json j;
    j["schema"] = "declset";
    j["version"] = 1;
    if (decls.plugin) {
        auto& p = *decls.plugin;
        j["plugin"] = {{"name", p.name},
                       {"enabled_by_default", p.enabled_by_default},
                       {"supported_platforms", strvec(p.supported_platforms)},
                       {"supported_configs", strvec(p.supported_configs)},
                       {"public_deps", strvec(p.public_deps)},
                       {"private_deps", strvec(p.private_deps)},
                       {"optional_deps", strvec(p.optional_deps)},
                       {"version", p.version},
                       {"file", p.file},
                       {"line", p.line}};
    }
    auto mods = json::array();
    for (auto& m : decls.modules) {
        mods.push_back({{"plugin", m.plugin},
                        {"name", m.name},
                        {"sources", strvec(m.sources)},
                        {"exclude", strvec(m.exclude)},
                        {"public_includes", strvec(m.public_includes)},
                        {"private_includes", strvec(m.private_includes)},
                        {"public_defines", strvec(m.public_defines)},
                        {"private_defines", strvec(m.private_defines)},
                        {"deps_public", strvec(m.deps_public)},
                        {"deps_private", strvec(m.deps_private)},
                        {"platforms", strvec(m.platforms)},
                        {"configs", strvec(m.configs)},
                        {"cpp_std", m.cpp_std},
                        {"c_std", m.c_std},
                        {"pch", m.pch},
                        {"syslibs", strvec(m.syslibs)},
                        {"public_syslibs", strvec(m.public_syslibs)},
                        {"public_link_flags", strvec(m.public_link_flags)},
                        {"link_inputs", strvec(m.link_inputs)},
                        {"flags", strvec(m.flags)},
                        {"file", m.file},
                        {"line", m.line}});
        if (!m.embeds.empty()) {
            json embeds = json::array();
            for (auto& e : m.embeds)
                embeds.push_back({{"name", e.name}, {"files", strvec(e.files)}, {"entries", strvec(e.entries)}});
            mods.back()["embeds"] = embeds;
        }
        if (m.cmake_configure)
            mods.back()["cmake_configure"] = cmake_to_json(*m.cmake_configure);
    }
    j["modules"] = mods;
    auto cooks = json::array();
    for (auto& c : decls.cooks) {
        json params = json::object();
        for (auto& [k, v] : c.params)
            params[k] = v;
        cooks.push_back({{"plugin", c.plugin},
                         {"name", c.name},
                         {"rule", c.rule},
                         {"inputs", strvec(c.inputs)},
                         {"exclude", strvec(c.exclude)},
                         {"params", params},
                         {"platforms", strvec(c.platforms)},
                         {"configs", strvec(c.configs)},
                         {"rule_version", c.rule_version},
                         {"actions", actions_json(c.actions)},
                         {"file", c.file},
                         {"line", c.line}});
        if (!c.rule_kind.empty())
            cooks.back()["rule_kind"] = c.rule_kind;
        if (c.prune_dead_outputs)
            cooks.back()["prune_dead_outputs"] = true;
    }
    j["cooks"] = cooks;
    auto clibs = json::array();
    for (auto& c : decls.c_libraries) {
        clibs.push_back({{"plugin", c.plugin},
                         {"name", c.name},
                         {"sources", strvec(c.sources)},
                         {"includes", strvec(c.includes)},
                         {"public_includes", strvec(c.public_includes)},
                         {"defines", strvec(c.defines)},
                         {"platforms", strvec(c.platforms)},
                         {"configs", strvec(c.configs)},
                         {"c_std", c.c_std},
                         {"cpp_std", c.cpp_std},
                         {"syslibs", strvec(c.syslibs)},
                         {"public_syslibs", strvec(c.public_syslibs)},
                         {"public_link_flags", strvec(c.public_link_flags)},
                         {"link_inputs", strvec(c.link_inputs)},
                         {"flags", strvec(c.flags)},
                         {"proto_sources", strvec(c.proto_sources)},
                         {"proto_tool", c.proto_tool},
                         {"fbs_sources", strvec(c.fbs_sources)},
                         {"fbs_tool", c.fbs_tool},
                         {"file", c.file},
                         {"line", c.line}});
        if (c.cmake_configure)
            clibs.back()["cmake_configure"] = cmake_to_json(*c.cmake_configure);
    }
    j["c_libraries"] = clibs;
    if (decls.target) {
        auto& t = *decls.target;
        json features = json::object();
        for (auto& [k, v] : t.features)
            features[k] = v;
        j["target"] = {{"name", t.name},
                       {"platforms", strvec(t.platforms)},
                       {"default_config", t.default_config},
                       {"enable_plugins", strvec(t.enable_plugins)},
                       {"disable_plugins", strvec(t.disable_plugins)},
                       {"features", features},
                       {"link", strvec(t.link)},
                       {"syslibs", strvec(t.syslibs)},
                       {"link_flags", strvec(t.link_flags)},
                       {"companions", strvec(t.companions)},
                       {"file", t.file},
                       {"line", t.line}};
        if (!t.pack_tags.empty())
            j["target"]["pack_tags"] = strvec(t.pack_tags);
    }
    if (decls.workspace) {
        auto& w = *decls.workspace;
        json pools = json::object();
        for (auto& [k, v] : w.pools)
            pools[k] = v;
        json tools = json::object();
        for (auto& [k, v] : w.tools)
            tools[k] = v;
        json toolchains = json::object();
        for (auto& [plat, tc] : w.platform_toolchains) {
            json ptools = json::object();
            for (auto& [k, v] : tc.tools)
                ptools[k] = v;
            toolchains[plat] = {{"tools", ptools}, {"exe_suffix", tc.exe_suffix}};
        }
        json roots = json::array();
        for (auto& pr : w.plugin_roots)
            roots.push_back({{"path", pr.path}, {"layer", pr.layer}});
        json includes = json::array();
        for (auto& inc : w.workspaces)
            includes.push_back({{"path", inc.path}, {"layer", inc.layer}, {"dependency", inc.dependency}});
        j["workspace"] = {{"name", w.name},
                          {"pools", pools},
                          {"jobs", w.jobs},
                          {"tools", tools},
                          {"platform_toolchains", toolchains},
                          {"rules", strvec(w.rules)},
                          {"link_record", strvec(w.link_record)},
                          {"test_target", w.test_target},
                          {"smoke_suite", w.smoke_suite},
                          {"smoke_hamr", w.smoke_hamr},
                          {"strict_globs", w.strict_globs},
                          {"cpp_std", w.cpp_std},
                          {"c_std", w.c_std},
                          {"env_allow", strvec(w.env_allow)},
                          {"default_config", w.default_config},
                          {"system_libs", strvec(w.system_libs)},
                          {"plugin_roots_declared", w.plugin_roots_declared},
                          {"plugin_roots", roots},
                          {"share_store", w.share_store},
                          {"workspaces", includes}};
    }
    if (!decls.dependencies.empty()) {
        json deps = json::array();
        for (auto& d : decls.dependencies)
            deps.push_back({{"name", d.name},       {"git", d.git},       {"commit", d.commit},
                            {"archive", d.archive}, {"sha256", d.sha256}, {"format", d.format},
                            {"strip", d.strip},     {"file", d.file}});
        j["dependencies"] = deps;
    }
    if (!decls.extends.empty()) {
        json exts = json::array();
        for (auto& e : decls.extends)
            exts.push_back({{"target", e.target},
                            {"public_includes", strvec(e.public_includes)},
                            {"private_includes", strvec(e.private_includes)},
                            {"public_defines", strvec(e.public_defines)},
                            {"private_defines", strvec(e.private_defines)},
                            {"deps_public", strvec(e.deps_public)},
                            {"deps_private", strvec(e.deps_private)},
                            {"syslibs", strvec(e.syslibs)},
                            {"public_syslibs", strvec(e.public_syslibs)},
                            {"public_link_flags", strvec(e.public_link_flags)},
                            {"flags", strvec(e.flags)},
                            {"file", e.file}});
        j["extends"] = exts;
    }
    if (!decls.commands.empty()) {
        json cmds = json::array();
        for (auto& c : decls.commands)
            cmds.push_back({{"name", c.name},
                            {"help", c.help},
                            {"build", strvec(c.build)},
                            {"run", strvec(c.run)},
                            {"config", c.config},
                            {"file", c.file},
                            {"line", c.line}});
        j["commands"] = cmds;
    }
    j["required_files"] = strvec(decls.required_files);
    auto globs = json::array();
    for (auto& g : decls.globs)
        globs.push_back({{"pattern", g.pattern}, {"files", strvec(g.files)}});
    j["globs"] = globs;
    return j.dump(2);
}



bool decl_set_from_json(const std::string& s, DeclSet& out) {
    try {
        json j = json::parse(s);
        if (j.contains("plugin")) {
            PluginDecl p;
            auto& v = j["plugin"];
            p.name = v.at("name").get<std::string>();
            p.enabled_by_default = v.value("enabled_by_default", true);
            p.supported_platforms = to_strvec(v.value("supported_platforms", json::array()));
            p.supported_configs = to_strvec(v.value("supported_configs", json::array()));
            p.public_deps = to_strvec(v.value("public_deps", json::array()));
            p.private_deps = to_strvec(v.value("private_deps", json::array()));
            p.optional_deps = to_strvec(v.value("optional_deps", json::array()));
            p.version = v.value("version", "");
            p.file = v.value("file", "");
            p.line = v.value("line", 0);
            out.plugin = std::move(p);
        }
        for (auto& v : j.value("modules", json::array())) {
            ModuleDecl m;
            m.plugin = v.at("plugin").get<std::string>();
            m.name = v.at("name").get<std::string>();
            m.sources = to_strvec(v.at("sources"));
            m.exclude = to_strvec(v.value("exclude", json::array()));
            m.public_includes = to_strvec(v.value("public_includes", json::array()));
            m.private_includes = to_strvec(v.value("private_includes", json::array()));
            m.public_defines = to_strvec(v.value("public_defines", json::array()));
            m.private_defines = to_strvec(v.value("private_defines", json::array()));
            m.deps_public = to_strvec(v.value("deps_public", json::array()));
            m.deps_private = to_strvec(v.value("deps_private", json::array()));
            m.platforms = to_strvec(v.value("platforms", json::array()));
            m.configs = to_strvec(v.value("configs", json::array()));
            m.cpp_std = v.value("cpp_std", "");
            m.c_std = v.value("c_std", "");
            m.pch = v.value("pch", "");
            m.syslibs = to_strvec(v.value("syslibs", json::array()));
            m.public_syslibs = to_strvec(v.value("public_syslibs", json::array()));
            m.public_link_flags = to_strvec(v.value("public_link_flags", json::array()));
            m.link_inputs = to_strvec(v.value("link_inputs", json::array()));
            m.flags = to_strvec(v.value("flags", json::array()));
            for (auto& ev : v.value("embeds", json::array())) {
                EmbedDecl e;
                e.name = ev.value("name", "");
                e.files = to_strvec(ev.value("files", json::array()));
                e.entries = to_strvec(ev.value("entries", json::array()));
                m.embeds.push_back(std::move(e));
            }
            cmake_from_json(v, m.cmake_configure);
            m.file = v.value("file", "");
            m.line = v.value("line", 0);
            out.modules.push_back(std::move(m));
        }
        for (auto& v : j.value("cooks", json::array())) {
            CookDecl c;
            c.plugin = v.at("plugin").get<std::string>();
            c.name = v.at("name").get<std::string>();
            c.rule = v.at("rule").get<std::string>();
            c.inputs = to_strvec(v.at("inputs"));
            c.exclude = to_strvec(v.value("exclude", json::array()));
            const json& params = v.value("params", json::object());
            for (auto pit = params.begin(); pit != params.end(); ++pit)
                c.params[pit.key()] = pit.value().get<std::string>();
            c.platforms = to_strvec(v.value("platforms", json::array()));
            c.configs = to_strvec(v.value("configs", json::array()));
            c.rule_version = v.value("rule_version", 0u);
            c.rule_kind = v.value("rule_kind", "");
            c.prune_dead_outputs = v.value("prune_dead_outputs", false);
            c.actions = actions_from_json(v.value("actions", json::array()));
            c.file = v.value("file", "");
            c.line = v.value("line", 0);
            out.cooks.push_back(std::move(c));
        }
        for (auto& v : j.value("c_libraries", json::array())) {
            CLibraryDecl c;
            c.plugin = v.at("plugin").get<std::string>();
            c.name = v.at("name").get<std::string>();
            c.sources = to_strvec(v.at("sources"));
            c.includes = to_strvec(v.value("includes", json::array()));
            c.public_includes = to_strvec(v.value("public_includes", json::array()));
            c.defines = to_strvec(v.value("defines", json::array()));
            c.platforms = to_strvec(v.value("platforms", json::array()));
            c.configs = to_strvec(v.value("configs", json::array()));
            c.c_std = v.value("c_std", "");
            c.cpp_std = v.value("cpp_std", "");
            c.syslibs = to_strvec(v.value("syslibs", json::array()));
            c.public_syslibs = to_strvec(v.value("public_syslibs", json::array()));
            c.public_link_flags = to_strvec(v.value("public_link_flags", json::array()));
            c.link_inputs = to_strvec(v.value("link_inputs", json::array()));
            c.flags = to_strvec(v.value("flags", json::array()));
            c.proto_sources = to_strvec(v.value("proto_sources", json::array()));
            c.proto_tool = v.value("proto_tool", "");
            c.fbs_sources = to_strvec(v.value("fbs_sources", json::array()));
            c.fbs_tool = v.value("fbs_tool", "");
            cmake_from_json(v, c.cmake_configure);
            c.file = v.value("file", "");
            c.line = v.value("line", 0);
            out.c_libraries.push_back(std::move(c));
        }
        if (j.contains("target")) {
            TargetDecl t;
            auto& v = j["target"];
            t.name = v.at("name").get<std::string>();
            t.platforms = to_strvec(v.value("platforms", json::array()));
            t.default_config = v.value("default_config", "");
            t.enable_plugins = to_strvec(v.value("enable_plugins", json::array()));
            t.disable_plugins = to_strvec(v.value("disable_plugins", json::array()));
            const json& feats = v.value("features", json::object());
            for (auto fit = feats.begin(); fit != feats.end(); ++fit)
                t.features[fit.key()] = fit.value().get<std::string>();
            t.link = to_strvec(v.value("link", json::array()));
            t.syslibs = to_strvec(v.value("syslibs", json::array()));
            t.link_flags = to_strvec(v.value("link_flags", json::array()));
            t.companions = to_strvec(v.value("companions", json::array()));
            t.pack_tags = to_strvec(v.value("pack_tags", json::array()));
            t.file = v.value("file", "");
            t.line = v.value("line", 0);
            out.target = std::move(t);
        }
        if (j.contains("workspace")) {
            WorkspaceDecl w;
            auto& v = j["workspace"];
            w.name = v.value("name", "");
            const json& pools = v.value("pools", json::object());
            for (auto pit = pools.begin(); pit != pools.end(); ++pit)
                w.pools[pit.key()] = pit.value().get<int>();
            w.jobs = v.value("jobs", 0);
            const json& tools = v.value("tools", json::object());
            for (auto tit = tools.begin(); tit != tools.end(); ++tit)
                w.tools[tit.key()] = tit.value().get<std::string>();
            const json& toolchains = v.value("platform_toolchains", json::object());
            for (auto pit = toolchains.begin(); pit != toolchains.end(); ++pit) {
                PlatformToolchainDecl tc;
                const json& ptools = pit.value().value("tools", json::object());
                for (auto tit = ptools.begin(); tit != ptools.end(); ++tit)
                    tc.tools[tit.key()] = tit.value().get<std::string>();
                tc.exe_suffix = pit.value().value("exe_suffix", "");
                w.platform_toolchains[pit.key()] = std::move(tc);
            }
            w.rules = to_strvec(v.value("rules", json::array()));
            w.link_record = to_strvec(v.value("link_record", json::array()));
            w.test_target = v.value("test_target", "");
            w.smoke_suite = v.value("smoke_suite", "");
            w.smoke_hamr = v.value("smoke_hamr", "");
            w.strict_globs = v.value("strict_globs", false);
            w.cpp_std = v.value("cpp_std", "c++20");
            w.c_std = v.value("c_std", "c11");
            w.env_allow = to_strvec(v.value("env_allow", json::array()));
            w.default_config = v.value("default_config", "dev");
            w.system_libs = to_strvec(v.value("system_libs", json::array()));
            w.plugin_roots_declared = v.value("plugin_roots_declared", false);
            for (auto& rv : v.value("plugin_roots", json::array())) {
                PluginRootDecl pr;
                pr.path = rv.value("path", "");
                pr.layer = rv.value("layer", "");
                w.plugin_roots.push_back(std::move(pr));
            }
            w.share_store = v.value("share_store", true);
            for (auto& iv : v.value("workspaces", json::array())) {
                PluginRootDecl inc;
                inc.path = iv.value("path", "");
                inc.layer = iv.value("layer", "");
                inc.dependency = iv.value("dependency", "");
                w.workspaces.push_back(std::move(inc));
            }
            out.workspace = std::move(w);
        }
        for (auto& v : j.value("extends", json::array())) {
            ExtendDecl e;
            e.target = v.value("target", "");
            e.public_includes = to_strvec(v.value("public_includes", json::array()));
            e.private_includes = to_strvec(v.value("private_includes", json::array()));
            e.public_defines = to_strvec(v.value("public_defines", json::array()));
            e.private_defines = to_strvec(v.value("private_defines", json::array()));
            e.deps_public = to_strvec(v.value("deps_public", json::array()));
            e.deps_private = to_strvec(v.value("deps_private", json::array()));
            e.syslibs = to_strvec(v.value("syslibs", json::array()));
            e.public_syslibs = to_strvec(v.value("public_syslibs", json::array()));
            e.public_link_flags = to_strvec(v.value("public_link_flags", json::array()));
            e.flags = to_strvec(v.value("flags", json::array()));
            e.file = v.value("file", "");
            out.extends.push_back(std::move(e));
        }
        for (auto& v : j.value("dependencies", json::array())) {
            DependencyDecl d;
            d.name = v.value("name", "");
            d.git = v.value("git", "");
            d.commit = v.value("commit", "");
            d.archive = v.value("archive", "");
            d.sha256 = v.value("sha256", "");
            d.format = v.value("format", "");
            d.strip = v.value("strip", 0);
            d.file = v.value("file", "");
            out.dependencies.push_back(std::move(d));
        }
        for (auto& v : j.value("commands", json::array())) {
            CommandDecl c;
            c.name = v.value("name", "");
            c.help = v.value("help", "");
            c.build = to_strvec(v.value("build", json::array()));
            c.run = to_strvec(v.value("run", json::array()));
            c.config = v.value("config", "");
            c.file = v.value("file", "");
            c.line = v.value("line", 0);
            out.commands.push_back(std::move(c));
        }
        out.required_files = to_strvec(j.value("required_files", json::array()));
        for (auto& v : j.value("globs", json::array())) {
            FileSet g;
            g.pattern = v.at("pattern").get<std::string>();
            g.files = to_strvec(v.at("files"));
            out.globs.push_back(std::move(g));
        }
        return true;
    } catch (const std::exception& e) {
        fprintf(stderr, "[decl] from_json error: %s\n", e.what());
        return false;
    } catch (...) {
        fprintf(stderr, "[decl] from_json error: unknown\n");
        return false;
    }
}

} // namespace kiln::luau
