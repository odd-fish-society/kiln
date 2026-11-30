#include "core/config.h"

#include <algorithm>

namespace kiln {

Hash256 ConfigTuple::hash() const {
    CanonicalHasher h;
    h.field("platform", platform);
    h.field("config", config);
    h.begin_list("features");
    for (auto& [k, v] : features) { // std::map ⇒ sorted ⇒ deterministic
        h.item(k);
        h.item(v);
    }
    h.end_list();
    h.begin_list("enabled_plugins");
    for (auto& p : enabled_plugins)
        h.item(p);
    h.end_list();
    h.begin_list("env_allow");
    for (auto& [k, v] : env_allow) {
        h.item(k);
        h.item(v);
    }
    h.end_list();
    return h.finish();
}

std::string ConfigTuple::name() const { return platform + "-" + config; }

std::string ConfigTuple::display() const {
    std::string out = platform + "-" + config;
    if (!features.empty()) {
        out += "+";
        bool first = true;
        for (auto& [k, v] : features) {
            if (!first)
                out += ",";
            first = false;
            out += k + "=" + v;
        }
    }
    return out;
}

const std::string* WorkspaceConfig::tool(const std::string& name, const std::string& platform) const {
    if (auto it = tool_overrides.find(name); it != tool_overrides.end())
        return &it->second;
    if (auto pt = platform_toolchains.find(platform); pt != platform_toolchains.end())
        if (auto it = pt->second.tools.find(name); it != pt->second.tools.end())
            return &it->second;
    if (auto it = tools.find(name); it != tools.end())
        return &it->second;
    return nullptr;
}

std::string WorkspaceConfig::tool_or(const std::string& name, const std::string& platform,
                                     const std::string& fallback) const {
    const std::string* t = tool(name, platform);
    return t ? *t : fallback;
}

std::string WorkspaceConfig::exe_suffix(const std::string& platform) const {
    auto pt = platform_toolchains.find(platform);
    return pt == platform_toolchains.end() ? std::string() : pt->second.exe_suffix;
}

std::string host_platform() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

} // namespace kiln
