#include "workspace/deps.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>

#include "core/hash.h"
#include "core/sha256.h"
#include "core/util.h"
#include "nlohmann/json.hpp"

#if defined(__linux__)
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace kiln::deps {

using json = nlohmann::json;

namespace {

// The store's layout (spec §6.9):
//   git/<repo>.git           a bare mirror per repository URL
//   src/<repo>/<commit>/     a read-only tree per repository and commit
//   src/<repo>/<commit>.ok   written once the tree is complete (its URL inside)
//   archives/<sha256>.<ext>  a release archive, checked against its pin
//   src/sha256/<sha256>/     an archive's read-only tree (and its .ok stamp)
//   users/<ws>.json          which trees each workspace using the store links
//   releases/                seed.sh's cache of Kiln releases
std::string repo_key(const std::string& url) { return Hash256::of_string(url).hex().substr(0, 16); }

bool has_workspace_file(const fs::path& dir) {
    auto f = find_manifest(dir, "kiln.workspace", {});
    return f.ok() && !f->empty();
}

std::string git_tool(const Workspace& ws) {
    auto it = ws.config.tools.find("git");
    return it == ws.config.tools.end() ? "git" : it->second;
}

// Git runs on the store alone: every inherited GIT_* variable (GIT_DIR in a
// hook, GIT_OBJECT_DIRECTORY, ...) is cleared, it never prompts (no stdin,
// no terminal prompt, ssh in batch mode unless the user chose an ssh
// command), and it never runs the user's hooks. The user's git config still
// applies to fetching, for credentials and URL rewrites.
int git(const Workspace& ws, std::vector<std::string> args, std::string* out,
        std::map<std::string, std::string> env = {}) {
    args.insert(args.begin(), {git_tool(ws), "-c", "core.hooksPath=/dev/null"});
    env.emplace("GIT_TERMINAL_PROMPT", "0");
    const char* ssh = std::getenv("GIT_SSH_COMMAND");
    env.emplace("GIT_SSH_COMMAND", ssh && *ssh ? ssh : "ssh -o BatchMode=yes");
    std::string sink;
    return util::run_process(args, ws.root, out ? out : &sink, env, {"GIT_"}, true);
}

// A checkout reads no system or user config, so every machine puts the same
// bytes in a tree (no autocrlf, no smudge filters).
const std::map<std::string, std::string>& checkout_env() {
    static const std::map<std::string, std::string> env = {{"GIT_CONFIG_NOSYSTEM", "1"},
                                                           {"GIT_CONFIG_GLOBAL", "/dev/null"}};
    return env;
}

// A relative path in `git` is relative to the workspace, wherever Kiln runs
// from; a URL (scheme:// or host:path) is kept as written.
std::string resolve_git(const Workspace& ws, const std::string& git) {
    if (git.find("://") != std::string::npos || (!git.empty() && git[0] == '/'))
        return git;
    const auto colon = git.find(':');
    if (colon != std::string::npos && git.find('/') > colon)
        return git;
    return (fs::absolute(ws.root) / git).lexically_normal().generic_string();
}

// One record in users/: the workspace (relative to the store's owner) and
// the trees it uses. A record that isn't valid JSON of that shape is
// ignored rather than trusted.
struct Use {
    std::string name;
    std::string source; // a resolved git URL, or an archive's
    std::string pin;    // a commit, or an archive's SHA-256
    bool archive = false;
};
struct UserRecord {
    std::string workspace;
    std::vector<Use> uses;
};
std::optional<UserRecord> read_record(const fs::path& p) {
    auto t = util::read_file(p);
    if (!t.ok())
        return std::nullopt;
    json j = json::parse(*t, nullptr, false);
    if (!j.is_object() || !j.contains("workspace") || !j["workspace"].is_string())
        return std::nullopt;
    UserRecord r;
    r.workspace = j["workspace"].get<std::string>();
    auto str = [](const json& u, const char* k) {
        return u.contains(k) && u[k].is_string() ? u[k].get<std::string>() : std::string();
    };
    if (j.contains("uses") && j["uses"].is_array())
        for (auto& u : j["uses"]) {
            if (!u.is_object())
                continue;
            Use use;
            use.name = str(u, "name");
            if (!str(u, "archive").empty() && !str(u, "sha256").empty()) {
                use.source = str(u, "archive");
                use.pin = str(u, "sha256");
                use.archive = true;
            } else if (!str(u, "git").empty() && !str(u, "commit").empty()) {
                use.source = str(u, "git");
                use.pin = str(u, "commit");
            } else {
                continue;
            }
            r.uses.push_back(std::move(use));
        }
    return r;
}

// The folder under src/ a use's tree lives in.
std::string use_key(const Use& u) { return u.archive ? "sha256" : repo_key(u.source); }

std::string trimmed(const std::string& s) { return std::string(util::trim(s)); }

// A tree's files are read-only, so nothing can be edited by mistake through
// a workspace's link; its folders stay writable, so `rm -rf .kiln` or `git
// clean` can still delete it. `writable` undoes it before a delete, folders
// included (a store an earlier version made read-only throughout).
void set_writable(const fs::path& root, bool writable) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it->is_symlink(ec))
            continue;
        if (it->is_directory(ec))
            dirs.push_back(it->path());
        else
            fs::permissions(it->path(), fs::perms::owner_write,
                            writable ? fs::perm_options::add : fs::perm_options::remove, ec);
    }
    if (writable)
        for (auto& d : dirs)
            fs::permissions(d, fs::perms::owner_write, fs::perm_options::add, ec);
    if (writable)
        fs::permissions(root, fs::perms::owner_write, fs::perm_options::add, ec);
}

void remove_tree(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(fs::symlink_status(p, ec)))
        return;
    set_writable(p, true);
    fs::remove_all(p, ec);
}

// Removes what a killed checkout of `commit` left beside its tree (a partial
// folder and its index). Called with the store locked, so no live checkout
// owns them.
void remove_partials(const fs::path& repo_dir, const std::string& commit) {
    std::error_code ec;
    const std::string prefix = ".partial-" + commit + "-";
    std::vector<fs::path> stale;
    for (auto& e : fs::directory_iterator(repo_dir, ec))
        if (e.path().filename().string().rfind(prefix, 0) == 0)
            stale.push_back(e.path());
    for (auto& p : stale) {
        if (fs::is_directory(fs::symlink_status(p, ec)))
            remove_tree(p);
        else
            fs::remove(p, ec);
    }
}

uint64_t tree_bytes(const fs::path& root) {
    uint64_t total = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec))
        if (it->is_regular_file(ec) && !it->is_symlink(ec))
            total += it->file_size(ec);
    return total;
}

std::string megabytes(uint64_t bytes) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buf;
}

// Serialises everyone using one store (a daemon and a build, two nested
// workspaces building at once).
struct StoreLock {
    int fd = -1;
    explicit StoreLock(const fs::path& store) {
#if defined(__linux__)
        std::error_code ec;
        fs::create_directories(store, ec);
        fd = ::open((store / ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0)
            ::flock(fd, LOCK_EX);
#endif
    }
    ~StoreLock() {
#if defined(__linux__)
        if (fd >= 0)
            ::close(fd);
#endif
    }
    StoreLock(const StoreLock&) = delete;
    StoreLock& operator=(const StoreLock&) = delete;
};

// Makes sure the mirror holds `commit`: fetched by id first, then every
// branch and tag for a server that refuses fetching by id.
Result<void> ensure_commit(const Workspace& ws, const fs::path& mirror, const DependencyConfig& d,
                           const std::string& url) {
    std::error_code ec;
    std::string out;
    if (git(ws, {"--version"}, &out) != 0)
        return Result<void>::fail("dependency '" + d.name + "' needs git to fetch, and `" + git_tool(ws) +
                                  "` can't be run: install git, or name it in the workspace's tools table "
                                  "(tools = { git = \"/path/to/git\" })");
    if (!fs::exists(mirror / "HEAD", ec)) {
        fs::create_directories(mirror, ec);
        if (git(ws, {"init", "--bare", "-q", mirror.string()}, &out) != 0)
            return Result<void>::fail("dependency '" + d.name + "': git init failed: " + trimmed(out));
    }
    // The mirror never collects garbage on its own: every pinned commit is
    // kept, by the ref below, until `kiln cache --prune` drops the mirror.
    git(ws, {"--git-dir", mirror.string(), "config", "gc.auto", "0"}, nullptr);
    auto have = [&] {
        return git(ws, {"--git-dir", mirror.string(), "cat-file", "-e", d.commit + "^{commit}"}, nullptr) == 0;
    };
    // A fetch by id updates no ref; this one keeps the commit reachable, so
    // the next fetch only brings what is new and nothing prunes it.
    auto keep = [&] {
        git(ws, {"--git-dir", mirror.string(), "update-ref", "refs/kiln/" + d.commit, d.commit}, nullptr);
        return Result<void>::success();
    };
    if (have())
        return keep();
    git(ws, {"--git-dir", mirror.string(), "fetch", "-q", "--no-tags", url, d.commit}, &out);
    if (have())
        return keep();
    std::string out2;
    int rc = git(ws,
                 {"--git-dir", mirror.string(), "fetch", "-q", url, "+refs/heads/*:refs/heads/*",
                  "+refs/tags/*:refs/tags/*"},
                 &out2);
    if (have())
        return keep();
    if (rc != 0)
        return Result<void>::fail("dependency '" + d.name + "' (" + d.site + "): fetching " + url +
                                  " failed: " + trimmed(out2.empty() ? out : out2));
    return Result<void>::fail("dependency '" + d.name + "' (" + d.site + "): " + url + " has no commit " +
                              d.commit);
}

// Checks the commit out into a partial folder beside the tree, then renames
// it into place, so a tree that exists is complete.
Result<void> checkout_tree(const Workspace& ws, const fs::path& mirror, const fs::path& tree,
                           const DependencyConfig& d) {
    std::error_code ec;
    const fs::path partial = tree.parent_path() / (".partial-" + d.commit + "-" + std::to_string(::getpid()));
    fs::create_directories(tree.parent_path(), ec);
    remove_partials(tree.parent_path(), d.commit);
    fs::create_directories(partial, ec);
    const std::string index = partial.string() + ".index";
    std::map<std::string, std::string> env = checkout_env();
    env["GIT_INDEX_FILE"] = index;
    std::string out;
    if (git(ws, {"--git-dir", mirror.string(), "--work-tree", partial.string(), "read-tree", d.commit}, &out, env) !=
            0 ||
        git(ws, {"--git-dir", mirror.string(), "--work-tree", partial.string(), "checkout-index", "-a", "-f"}, &out,
            env) != 0) {
        fs::remove(index, ec);
        remove_tree(partial);
        return Result<void>::fail("dependency '" + d.name + "': checking out " + d.commit + " failed: " +
                                  trimmed(out));
    }
    fs::remove(index, ec);
    set_writable(partial, false);
    remove_tree(tree);
    fs::rename(partial, tree, ec);
    if (ec) {
        remove_tree(partial);
        return Result<void>::fail("dependency '" + d.name + "': can't move its tree into " + tree.string() + ": " +
                                  ec.message());
    }
    return Result<void>::success();
}

// ---- release archives -------------------------------------------------------

std::string tool_of(const Workspace& ws, const std::string& name) {
    auto it = ws.config.tools.find(name);
    return it == ws.config.tools.end() ? name : it->second;
}

// Each archive tool runs with its own option variables cleared (TAR_OPTIONS,
// UNZIP, ZIPINFO, a .curlrc through -q), so the user's settings can't change
// what lands in a tree.
int run_tool(const Workspace& ws, std::vector<std::string> args, std::string* out) {
    std::string sink;
    return util::run_process(args, ws.root, out ? out : &sink, {},
                             {"TAR_OPTIONS", "UNZIP", "UNZIPOPT", "ZIPINFO", "ZIPINFOOPT", "CURL_HOME"}, true);
}

Result<void> need_tool(const Workspace& ws, const DependencyConfig& d, const std::string& name,
                       const std::string& probe) {
    std::string out;
    if (run_tool(ws, {tool_of(ws, name), probe}, &out) == 0)
        return Result<void>::success();
    return Result<void>::fail("dependency '" + d.name + "' needs " + name + " to fetch, and `" + tool_of(ws, name) +
                              "` can't be run: install " + name + ", or name it in the workspace's tools table "
                              "(tools = { " + name + " = \"/path/to/" + name + "\" })");
}

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// The archive's format: its `format` field, else its name's extension.
std::string archive_format(const DependencyConfig& d) {
    if (!d.format.empty())
        return d.format == "tgz" ? "tar.gz" : d.format;
    std::string path = d.archive.substr(0, d.archive.find_first_of("?#"));
    for (auto& c : path)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ends_with(path, ".tar.gz") || ends_with(path, ".tgz"))
        return "tar.gz";
    if (ends_with(path, ".tar.xz") || ends_with(path, ".txz"))
        return "tar.xz";
    if (ends_with(path, ".tar.bz2") || ends_with(path, ".tbz2"))
        return "tar.bz2";
    if (ends_with(path, ".tar"))
        return "tar";
    if (ends_with(path, ".zip"))
        return "zip";
    return "";
}

bool is_url(const std::string& s) { return s.find("://") != std::string::npos; }

// A relative path in `archive` is relative to the workspace.
fs::path archive_path(const Workspace& ws, const std::string& archive) {
    fs::path p(archive);
    return p.is_absolute() ? p : (fs::absolute(ws.root) / p).lexically_normal();
}

std::string resolved_archive(const Workspace& ws, const DependencyConfig& d) {
    return is_url(d.archive) ? d.archive : archive_path(ws, d.archive).generic_string();
}

// Puts the archive at `file` (downloaded, or copied from a local path) and
// checks its SHA-256 against the pin.
Result<void> get_archive(const Workspace& ws, const DependencyConfig& d, const fs::path& file) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    const fs::path partial = file.string() + ".partial-" + std::to_string(::getpid());
    fs::remove(partial, ec);
    if (is_url(d.archive)) {
        KILN_TRY(need_tool(ws, d, "curl", "--version"));
        std::string out;
        if (run_tool(ws,
                     {tool_of(ws, "curl"), "-q", "--fail", "--location", "--silent", "--show-error", "--proto",
                      "=https,http,file", "--retry", "3", "--connect-timeout", "30", "--output", partial.string(),
                      d.archive},
                     &out) != 0) {
            fs::remove(partial, ec);
            return Result<void>::fail("dependency '" + d.name + "' (" + d.site + "): downloading " + d.archive +
                                      " failed: " + trimmed(out));
        }
    } else {
        fs::copy_file(archive_path(ws, d.archive), partial, fs::copy_options::overwrite_existing, ec);
        if (ec)
            return Result<void>::fail("dependency '" + d.name + "' (" + d.site + "): can't read " +
                                      archive_path(ws, d.archive).string() + ": " + ec.message());
    }
    auto sum = sha256_file_hex(partial);
    if (!sum.ok()) {
        fs::remove(partial, ec);
        return Result<void>::fail("dependency '" + d.name + "': " + sum.error);
    }
    if (*sum != d.sha256) {
        fs::remove(partial, ec);
        return Result<void>::fail("dependency '" + d.name + "' (" + d.site + "): " + d.archive + " has SHA-256 " +
                                  *sum + ", not the pinned " + d.sha256);
    }
    fs::rename(partial, file, ec);
    if (ec) {
        fs::remove(partial, ec);
        return Result<void>::fail("dependency '" + d.name + "': can't move the archive into " + file.string() +
                                  ": " + ec.message());
    }
    return Result<void>::success();
}

std::vector<std::string> lines_of(const std::string& text) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < text.size()) {
        size_t nl = text.find('\n', at);
        if (nl == std::string::npos)
            nl = text.size();
        std::string line = text.substr(at, nl - at);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            out.push_back(std::move(line));
        at = nl + 1;
    }
    return out;
}

// A name an archive may hold: relative, with no `..` component.
bool safe_name(const std::string& name) {
    if (name.empty() || name[0] == '/' || name[0] == '\\')
        return false;
    size_t at = 0;
    while (at <= name.size()) {
        size_t slash = name.find_first_of("/\\", at);
        if (slash == std::string::npos)
            slash = name.size();
        if (name.compare(at, slash - at, "..") == 0 && slash - at == 2)
            return false;
        at = slash + 1;
    }
    return true;
}

// Lists the archive before anything is extracted (a tar with -P, so the names
// are as stored, not with GNU tar's own `../` stripping). A tar may hold symbolic
// links (GNU tar creates one whose target leaves the folder as a placeholder
// until the end, so nothing is written through it; the tree check refuses
// it after), but no hard links; a zip holds no links at all, since unzip
// makes them as it goes.
Result<void> check_listing(const Workspace& ws, const DependencyConfig& d, const fs::path& file,
                           const std::string& format) {
    const bool zip = format == "zip";
    const std::string tool = zip ? tool_of(ws, "unzip") : tool_of(ws, "tar");
    std::string names, long_list;
    if (run_tool(ws, zip ? std::vector<std::string>{tool, "-Z1", file.string()}
                         : std::vector<std::string>{tool, "-tPf", file.string()},
                 &names) != 0 ||
        run_tool(ws, zip ? std::vector<std::string>{tool, "-Zl", file.string()}
                         : std::vector<std::string>{tool, "-tvPf", file.string()},
                 &long_list) != 0)
        return Result<void>::fail("dependency '" + d.name + "': can't list " + d.archive + ": " +
                                  trimmed(names.empty() ? long_list : names));
    for (auto& n : lines_of(names))
        if (!safe_name(n))
            return Result<void>::fail("dependency '" + d.name + "': " + d.archive + " holds '" + n +
                                      "', which leaves its folder");
    for (auto& l : lines_of(long_list)) {
        const char kind = l[0];
        if ((zip && kind == 'l') || (!zip && kind == 'h'))
            return Result<void>::fail("dependency '" + d.name + "': " + d.archive + " holds a " +
                                      (zip ? "symbolic" : "hard") + " link (" + l + "), which Kiln doesn't extract" +
                                      (zip ? " from a zip" : ""));
    }
    return Result<void>::success();
}

// After extracting: every entry is a file, a folder, or a symbolic link
// whose relative target stays inside the tree.
Result<void> check_tree(const DependencyConfig& d, const fs::path& root) {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        const auto st = it->symlink_status(ec);
        const std::string rel = it->path().lexically_relative(root).generic_string();
        if (fs::is_symlink(st)) {
            const fs::path target = fs::read_symlink(it->path(), ec);
            const fs::path to = (fs::path(rel).parent_path() / target).lexically_normal();
            const std::string t = to.generic_string();
            if (target.is_absolute() || t == ".." || t.rfind("../", 0) == 0)
                return Result<void>::fail("dependency '" + d.name + "': " + d.archive + " holds the link " + rel +
                                          " -> " + target.generic_string() + ", which leaves its folder");
            continue;
        }
        if (!fs::is_regular_file(st) && !fs::is_directory(st))
            return Result<void>::fail("dependency '" + d.name + "': " + d.archive + " holds " + rel +
                                      ", which is neither a file nor a folder");
    }
    if (ec)
        return Result<void>::fail("dependency '" + d.name + "': can't read its tree: " + ec.message());
    return Result<void>::success();
}

// Extracts the checked archive into a partial folder beside the tree, then
// renames it into place, so a tree that exists is complete. The archive's
// timestamps aren't restored: files are hashed by (path, mtime, size), and a
// new tree behind the same link must never look like the last one.
Result<void> extract_tree(const Workspace& ws, const DependencyConfig& d, const fs::path& file,
                          const std::string& format, const fs::path& tree) {
    std::error_code ec;
    const bool zip = format == "zip";
    KILN_TRY(zip ? need_tool(ws, d, "unzip", "-v") : need_tool(ws, d, "tar", "--version"));
    KILN_TRY(check_listing(ws, d, file, format));
    const fs::path partial = tree.parent_path() / (".partial-" + d.sha256 + "-" + std::to_string(::getpid()));
    fs::create_directories(tree.parent_path(), ec);
    remove_partials(tree.parent_path(), d.sha256);
    fs::create_directories(partial, ec);
    std::string out;
    std::vector<std::string> args;
    if (zip)
        args = {tool_of(ws, "unzip"), "-q", "-o", "-DD", file.string(), "-d", partial.string()};
    else
        args = {tool_of(ws, "tar"), "-x", "-m", "-f", file.string(), "-C", partial.string(), "--no-same-owner",
                "--no-same-permissions"};
    if (run_tool(ws, args, &out) != 0) {
        remove_tree(partial);
        return Result<void>::fail("dependency '" + d.name + "': extracting " + d.archive + " failed: " +
                                  trimmed(out) +
                                  (format == "tar.bz2" || format == "tar.xz"
                                       ? " (tar needs " + std::string(format == "tar.bz2" ? "bzip2" : "xz") + ")"
                                       : ""));
    }
    if (auto c = check_tree(d, partial); !c.ok()) {
        remove_tree(partial);
        return c;
    }
    set_writable(partial, false);
    remove_tree(tree);
    fs::rename(partial, tree, ec);
    if (ec) {
        remove_tree(partial);
        return Result<void>::fail("dependency '" + d.name + "': can't move its tree into " + tree.string() + ": " +
                                  ec.message());
    }
    return Result<void>::success();
}

// The folder `strip` levels down, each level holding that one folder only.
Result<fs::path> stripped(const DependencyConfig& d, const fs::path& tree) {
    fs::path at = tree;
    std::error_code ec;
    for (int level = 0; level < d.strip; ++level) {
        std::vector<fs::path> entries;
        for (auto& e : fs::directory_iterator(at, ec))
            entries.push_back(e.path());
        if (entries.size() != 1 || !fs::is_directory(fs::symlink_status(entries[0], ec)))
            return Result<fs::path>::fail("dependency '" + d.name + "' (" + d.site + "): strip = " +
                                          std::to_string(d.strip) + ", but " +
                                          (level == 0 ? std::string("the archive") : at.lexically_relative(tree).generic_string()) +
                                          " holds " + std::to_string(entries.size()) +
                                          " entries, not one folder");
        at = entries[0];
    }
    return Result<fs::path>::success(at);
}

// The users record of this workspace: its path from the store's owner.
std::string user_key(const fs::path& owner, const fs::path& root) {
    std::string rel = fs::relative(root, owner).generic_string();
    return rel.empty() ? "." : rel;
}

// Makes .kiln/deps/<name> a link to `target` (relative when the target is
// inside the store owner, so moving the whole folder keeps it valid).
Result<void> link(const fs::path& deps_dir, const std::string& name, const fs::path& target) {
    std::error_code ec;
    fs::create_directories(deps_dir, ec);
    const fs::path at = deps_dir / name;
    fs::path want = fs::relative(target, deps_dir, ec);
    if (ec || want.empty())
        want = target;
    auto st = fs::symlink_status(at, ec);
    if (fs::exists(st)) {
        if (!fs::is_symlink(st))
            return Result<void>::fail(".kiln/deps/" + name + " is not a link Kiln made; remove it and build again");
        if (fs::read_symlink(at, ec) == want)
            return Result<void>::success();
        fs::remove(at, ec);
    }
    fs::create_directory_symlink(want, at, ec);
    if (ec)
        return Result<void>::fail("can't link .kiln/deps/" + name + ": " + ec.message());
    return Result<void>::success();
}

} // namespace

fs::path store_owner(const Workspace& ws) {
    fs::path root = fs::absolute(ws.root).lexically_normal();
    if (!ws.config.share_store)
        return root;
    fs::path owner = root;
    for (fs::path dir = root.parent_path(); !dir.empty(); dir = dir.parent_path()) {
        if (has_workspace_file(dir))
            owner = dir;
        if (dir == dir.root_path())
            break;
    }
    return owner;
}

fs::path store_dir(const Workspace& ws) { return store_owner(ws) / ".kiln" / "store"; }

Result<Workspace> load_synced(const fs::path& root, const SyncOptions& opts, SyncResult* result) {
    auto ws = load_workspace(root);
    if (!ws.ok())
        return ws;
    auto pins = [](const Workspace& w) {
        std::vector<std::string> out;
        for (auto& d : w.config.dependencies)
            out.push_back(d.name + " " + d.source() + " " + d.pin());
        std::sort(out.begin(), out.end());
        return out;
    };
    // Each round can only add workspaces the last one fetched, so a chain of
    // them settles within its length; the bound catches pins that flip.
    for (int round = 0;; ++round) {
        auto synced = sync(*ws, opts);
        if (!synced.ok())
            return Result<Workspace>::fail(synced.error);
        if (result)
            *result = std::move(*synced);
        if (!ws->dependency_workspaces)
            return ws;
        auto again = load_workspace(root);
        if (!again.ok())
            return again;
        if (pins(*again) == pins(*ws) && again->pending_workspaces.empty())
            return again;
        if (round == 32)
            return Result<Workspace>::fail("the workspaces included from dependencies keep changing what they "
                                           "declare");
        ws = std::move(again);
    }
}

Result<SyncResult> sync(const Workspace& ws, const SyncOptions& opts) {
    SyncResult res;
    res.warnings = ws.warnings;
    std::error_code ec;
    const fs::path deps_dir = ws.root / ".kiln" / "deps";
    std::set<std::string> declared;
    for (auto& d : ws.config.dependencies)
        declared.insert(d.name);
    for (auto& [name, dir] : opts.overrides)
        if (!declared.count(name))
            return Result<SyncResult>::fail("--dependency " + name + ": kiln.workspace.cluau declares no dependency '" +
                                            name + "'");

    // Links for names no longer declared go; anything else in .kiln/deps is
    // left alone.
    if (fs::is_directory(deps_dir, ec))
        for (auto& e : fs::directory_iterator(deps_dir, ec))
            if (fs::is_symlink(e.symlink_status(ec)) && !declared.count(e.path().filename().string()))
                fs::remove(e.path(), ec);

    const fs::path owner = store_owner(ws);
    util::ensure_kiln_dir(ws.root);
    util::ensure_kiln_dir(owner);
    const fs::path store = owner / ".kiln" / "store";
    const fs::path users = store / "users";
    const std::string me = user_key(owner, fs::absolute(ws.root).lexically_normal());
    const fs::path my_record = users / (Hash256::of_string(me).hex().substr(0, 16) + ".json");
    if (ws.config.dependencies.empty()) {
        fs::remove(my_record, ec);
        return Result<SyncResult>::success(std::move(res));
    }

    StoreLock lock(store);
    json uses = json::array();
    for (auto& d : ws.config.dependencies) {
        const std::string url = d.is_archive() ? resolved_archive(ws, d) : resolve_git(ws, d.git);
        // Recorded even when overridden, so a prune keeps the tree.
        if (d.is_archive())
            uses.push_back({{"name", d.name}, {"archive", url}, {"sha256", d.sha256}});
        else
            uses.push_back({{"name", d.name}, {"git", url}, {"commit", d.commit}});
        auto ov = std::find_if(opts.overrides.begin(), opts.overrides.end(),
                               [&](auto& o) { return o.first == d.name; });
        if (ov != opts.overrides.end()) {
            fs::path dir = fs::absolute(ov->second).lexically_normal();
            if (!fs::is_directory(dir, ec))
                return Result<SyncResult>::fail("--dependency " + d.name + "=" + ov->second + ": no such folder");
            auto r = link(deps_dir, d.name, dir);
            if (!r.ok())
                return Result<SyncResult>::fail(std::move(r.error));
            res.linked.push_back({d.name, dir.string()});
            continue;
        }
        const std::string key = d.is_archive() ? "sha256" : repo_key(url);
        const fs::path tree = store / "src" / key / d.pin();
        const fs::path stamp = store / "src" / key / (d.pin() + ".ok");
        const bool have = fs::is_regular_file(stamp, ec) && fs::is_directory(tree, ec);
        const bool wanted = !opts.lazy || opts.fetch.count(d.name) ||
                            std::find(ws.pending_workspaces.begin(), ws.pending_workspaces.end(), d.name) !=
                                ws.pending_workspaces.end();
        if (!have && !wanted) {
            // Not needed yet: no link, so nothing reads a tree of another pin.
            const fs::path at = deps_dir / d.name;
            if (fs::is_symlink(fs::symlink_status(at, ec)))
                fs::remove(at, ec);
            continue;
        }
        if (!have) {
            if (d.is_archive()) {
                const std::string format = archive_format(d);
                if (format.empty())
                    return Result<SyncResult>::fail("dependency '" + d.name + "' (" + d.site + "): can't tell " +
                                                    d.archive + "'s format from its name; set `format` (tar, "
                                                    "tar.gz, tar.xz, tar.bz2 or zip)");
                const fs::path file = store / "archives" / (d.sha256 + "." + format);
                // A kept archive whose bytes no longer match is fetched again.
                auto kept = fs::is_regular_file(file, ec) ? sha256_file_hex(file) : Result<std::string>::fail("");
                if (!kept.ok() || *kept != d.sha256) {
                    fs::remove(file, ec);
                    if (opts.note)
                        opts.note("fetching dependency " + d.name + " (" + d.archive + ")");
                    auto g = get_archive(ws, d, file);
                    if (!g.ok())
                        return Result<SyncResult>::fail(std::move(g.error));
                }
                fs::remove(stamp, ec);
                auto t = extract_tree(ws, d, file, format, tree);
                if (!t.ok())
                    return Result<SyncResult>::fail(std::move(t.error));
            } else {
                const fs::path mirror = store / "git" / (key + ".git");
                if (opts.note)
                    opts.note("fetching dependency " + d.name + " (" + d.commit.substr(0, 12) + ")");
                auto c = ensure_commit(ws, mirror, d, url);
                if (!c.ok())
                    return Result<SyncResult>::fail(std::move(c.error));
                fs::remove(stamp, ec);
                auto t = checkout_tree(ws, mirror, tree, d);
                if (!t.ok())
                    return Result<SyncResult>::fail(std::move(t.error));
            }
            if (auto w = util::write_file(stamp, url + "\n"); !w.ok())
                return Result<SyncResult>::fail(std::move(w.error));
            ++res.fetched;
        }
        fs::path target = tree;
        if (d.is_archive()) {
            auto at = stripped(d, tree);
            if (!at.ok())
                return Result<SyncResult>::fail(std::move(at.error));
            target = *at;
        }
        auto r = link(deps_dir, d.name, target);
        if (!r.ok())
            return Result<SyncResult>::fail(std::move(r.error));
        res.linked.push_back({d.name, target.string()});
    }

    // This workspace's record, and a warning where another workspace using
    // the store pins one of the same repositories at another commit.
    json record = {{"workspace", me}, {"uses", uses}};
    fs::create_directories(users, ec);
    auto old = util::read_file(my_record);
    const std::string text = record.dump(2) + "\n";
    if (!old.ok() || *old != text)
        if (auto w = util::write_file(my_record, text); !w.ok())
            return Result<SyncResult>::fail(std::move(w.error));
    for (auto& e : fs::directory_iterator(users, ec)) {
        if (e.path() == my_record)
            continue;
        auto other = read_record(e.path());
        if (!other || !has_workspace_file(owner / other->workspace))
            continue;
        for (auto& u : other->uses)
            for (auto& d : ws.config.dependencies) {
                const std::string mine = d.is_archive() ? resolved_archive(ws, d) : resolve_git(ws, d.git);
                if (u.archive == d.is_archive() && u.source == mine && u.pin != d.pin())
                    res.warnings.push_back("dependency '" + d.name + "' is at " + d.pin().substr(0, 12) +
                                           " here, but " + other->workspace + " pins " + u.pin.substr(0, 12) +
                                           (d.is_archive() ? " of the same archive" : " of the same repository"));
            }
    }
    return Result<SyncResult>::success(std::move(res));
}

Result<std::string> cache(const Workspace& ws, bool prune) {
    std::error_code ec;
    const fs::path owner = store_owner(ws);
    const fs::path store = owner / ".kiln" / "store";
    std::string out = "store: " + store.string() + "\n";
    if (!fs::is_directory(store, ec))
        return Result<std::string>::success(out + "  (empty)\n");
    StoreLock lock(store);

    // Who uses what: the records of workspaces that still exist.
    std::map<std::string, std::vector<std::string>> used_by; // "<repo>/<commit>" -> workspaces
    std::set<std::string> live_repos;
    std::set<std::string> live_archives;
    for (auto& e : fs::directory_iterator(store / "users", ec)) {
        auto rec = read_record(e.path());
        if (!rec || rec->workspace.empty() || !has_workspace_file(owner / rec->workspace)) {
            if (prune)
                fs::remove(e.path(), ec);
            continue;
        }
        for (auto& u : rec->uses) {
            const std::string key = use_key(u);
            used_by[key + "/" + u.pin].push_back(rec->workspace);
            if (u.archive)
                live_archives.insert(u.pin);
            else
                live_repos.insert(key);
        }
    }

    uint64_t total = 0;
    std::vector<fs::path> trees;
    std::vector<fs::path> partials;
    for (auto& repo : fs::directory_iterator(store / "src", ec))
        if (repo.is_directory(ec))
            for (auto& t : fs::directory_iterator(repo.path(), ec)) {
                if (t.path().filename().string().rfind(".partial-", 0) == 0)
                    partials.push_back(t.path());
                else if (t.is_directory(ec))
                    trees.push_back(t.path());
            }
    // Left by a killed checkout; the lock means no live one owns them.
    if (prune)
        for (auto& p : partials) {
            if (fs::is_directory(fs::symlink_status(p, ec)))
                remove_tree(p);
            else
                fs::remove(p, ec);
        }
    std::sort(trees.begin(), trees.end());
    out += "trees:\n";
    if (trees.empty())
        out += "  (none)\n";
    for (auto& t : trees) {
        const std::string key = t.parent_path().filename().string();
        const std::string commit = t.filename().string();
        auto url = util::read_file(t.parent_path() / (commit + ".ok"));
        const uint64_t bytes = tree_bytes(t);
        auto it = used_by.find(key + "/" + commit);
        std::string line = "  " + (url.ok() ? trimmed(*url) : key) + " " + commit.substr(0, 12) + "  " +
                           megabytes(bytes);
        if (it != used_by.end()) {
            std::sort(it->second.begin(), it->second.end());
            line += "  used by";
            for (auto& w : it->second)
                line += " " + w;
            total += bytes;
        } else if (prune) {
            // The stamp first: a prune interrupted partway leaves a tree
            // with no stamp, which the next fetch checks out again, never a
            // half-deleted tree that looks complete.
            fs::remove(t.parent_path() / (commit + ".ok"), ec);
            remove_tree(t);
            line += "  unused, removed";
        } else {
            line += "  unused";
            total += bytes;
        }
        out += line + "\n";
    }
    uint64_t mirrors = 0;
    for (auto& m : fs::directory_iterator(store / "git", ec)) {
        const std::string key = m.path().stem().string();
        if (prune && !live_repos.count(key)) {
            fs::remove_all(m.path(), ec);
            fs::remove_all(store / "src" / key, ec);
            continue;
        }
        mirrors += tree_bytes(m.path());
    }
    // An archive is kept while its tree is used, so a pruned or damaged tree
    // extracts again without the network.
    uint64_t archives = 0;
    for (auto& a : fs::directory_iterator(store / "archives", ec)) {
        const std::string file = a.path().filename().string();
        const std::string sha = file.substr(0, file.find('.'));
        const bool partial = file.find(".partial-") != std::string::npos;
        if (prune && (partial || !live_archives.count(sha))) {
            fs::remove(a.path(), ec);
            continue;
        }
        if (a.is_regular_file(ec))
            archives += a.file_size(ec);
    }
    const uint64_t releases = tree_bytes(store / "releases");
    out += "mirrors: " + megabytes(mirrors) + "\narchives: " + megabytes(archives) + "\nreleases: " +
           megabytes(releases) + "\n";
    out += "total: " + megabytes(total + mirrors + archives + releases) + "\n";
    return Result<std::string>::success(std::move(out));
}

} // namespace kiln::deps
