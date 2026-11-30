#pragma once

#include <map>
#include <string>
#include <vector>

#include "core/hash.h"

namespace kiln {

// The configuration tuple that participates in every task identity/digest.
struct ConfigTuple {
    std::string platform;                       // "linux" | "windows"
    std::string config;                         // "dev" | "release" | "editor" | "shipping"
    std::map<std::string, std::string> features; // free-form flags (target/CLI)
    std::vector<std::string> enabled_plugins;    // RESOLVED set, sorted
    std::map<std::string, std::string> env_allow; // allowlisted env vars (e.g. VULKAN_SDK)

    Hash256 hash() const;
    std::string name() const; // "linux-dev"
    std::string display() const;
};

// One configured plugin root (spec §0): discovery happens at <path>/*/.
struct PluginRoot {
    std::string path;  // workspace-relative, forward-slash, normalized
    std::string layer; // empty ⇒ layering disabled for this root
};

// Global workspace settings from kiln.workspace.cluau.
// A declared dependency (spec §6.9).
// A dependency is a git commit or a release archive (spec §6.9).
struct DependencyConfig {
    std::string name;
    std::string git;
    std::string commit;
    std::string archive; // a URL or a workspace-relative path
    std::string sha256;  // the archive's, 64 lowercase hex digits
    std::string format;  // "" = from the archive's name; tar, tar.gz, tar.xz, tar.bz2, zip
    int strip = 0;       // leading folders the link skips
    std::string site;    // "file:line" of the declaration

    bool is_archive() const { return !archive.empty(); }
    // What the dependency is fetched from, and what pins it there.
    const std::string& source() const { return is_archive() ? archive : git; }
    const std::string& pin() const { return is_archive() ? sha256 : commit; }
};

// The tools a platform's tasks use in place of the workspace's (`tools`), and
// the suffix of its linked executables.
struct PlatformToolchain {
    std::map<std::string, std::string> tools;
    std::string exe_suffix;
};

struct WorkspaceConfig {
    std::string name;
    std::map<std::string, int> pools;         // named concurrency caps ("link" = 2)
    int jobs = 0;                             // 0 = hardware_concurrency
    std::map<std::string, std::string> tools; // tool overrides ("glslc" = "/path/glslc")
    std::map<std::string, PlatformToolchain> platform_toolchains; // platform -> its tools
    std::map<std::string, std::string> tool_overrides; // `--tool`: wins over both, for every platform
    bool strict_globs = false;                // empty glob ⇒ error instead of warning
    std::string cpp_std = "c++20";            // default for modules
    std::string c_std = "c11";
    std::vector<std::string> env_allow;       // env var names allowed into ConfigTuple
    std::string default_config = "dev";
    std::vector<std::string> system_libs;     // linked into target binaries
    std::vector<PluginRoot> plugin_roots;     // default: {{ "plugins", "" }}
    std::vector<std::string> rules;           // rule libraries ("build/rules/x"); std/ is implicit
    std::vector<std::string> link_record;     // configs whose links write a link record (live code)
    std::string test_target;                  // `kiln test`'s default target
    std::string smoke_suite = "hamr.cluau";   // `kiln smoke`'s hamr suite
    std::string smoke_hamr;                   // script printing the hamr binary; empty = PATH
    std::vector<DependencyConfig> dependencies; // declaration order
    bool share_store = true;                  // nested: use the outermost workspace's store

    // The tool `name` for a task on `platform`: the `--tool` override, then
    // the platform's toolchain, then `tools`; nullptr when none names it.
    const std::string* tool(const std::string& name, const std::string& platform) const;
    // `tool`, or `fallback` when nothing names it.
    std::string tool_or(const std::string& name, const std::string& platform, const std::string& fallback) const;
    // A linked executable's suffix on `platform` ("" unless its toolchain sets one).
    std::string exe_suffix(const std::string& platform) const;
};

// The platform Kiln runs on: "linux", "macos" or "windows".
std::string host_platform();

} // namespace kiln
