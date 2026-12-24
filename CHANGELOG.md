# Changelog

Each release is an annotated tag (`v0.x.0`, or `v0.x.y` for a release of
fixes only) whose message is the entry below. Versions before 1.0 may change
the manifest API; every entry says whether existing manifests need to change.

## Unreleased

Packs are compressed. Existing manifests don't need to change; a program that
reads packs needs a KPAK3 reader.

- `pack_target` writes KPAK3: each asset in 256 KB blocks, each a zstd frame
  (level 3) with its checksum, the asset table sorted by id with each asset's
  content hash, raw size and first block. The index's `offset`/`size` are the
  stored span and `raw` is the decoded size (format 2). See
  `docs/kpak-format.md`.
- A pack build takes unchanged assets' blocks from the pack it replaces.
- zstd 1.5.7 is vendored (`plugins/zstd`).

## 0.10.1

Fixes. Existing manifests don't need to change.

- `kiln daemon` sends a connected program only the assets of the configs it
  built. It sent every config's, so a dev program also reloaded what a
  release build of the same files had left.
- Kiln pins cluau 0.37.0.

## 0.10.0

Kiln uses Luau 0.748. Existing manifests don't need to change.

- Kiln is built on Luau 0.748 (it was 0.688), the release cluau's runtime
  uses, so a workspace that builds cluau's runtime and pins Luau with Kiln
  has one Luau. `kiln check` keeps Luau's original type solver, as cluau's
  checker does, and reports what it reported before.
- The `luau` plugin follows Luau's libraries: `luau_common` and
  `luau_bytecode` are new, `luau_eqsat` is gone (Luau removed it).
- Kiln pins cluau 0.36.3 and hamr 0.3.0 (on Luau 0.748).

## 0.9.0

A link is keyed on the files its link flags make it read. Existing manifests
don't need to change.

- A module or `c_library` can list `link_inputs`: the files a link reads
  beyond its objects - a JS library and the files it includes, a linker
  script, an externs file. They propagate like `public_link_flags` (to every
  target linking the plugin, through public dependencies), and their content
  is part of the link's key, so editing one relinks. Before, a link named
  them only inside a flag's text and an edit relinked nothing. A module or
  library its `platforms` or `configs` filter leaves out adds none.

## 0.8.0

A workspace can build for another platform with that platform's own tools, and manifests
are read with cluau 0.36.1. Existing manifests don't need to change.

- A new workspace field, `platform_toolchains = { <platform> = { tools = {...},
  exe_suffix = "..." } }`, gives a platform its own compilers, archiver and linker, and
  the suffix of its linked programs. One run then builds a target for a platform that
  isn't the host's, such as Emscripten's `web`, with that platform's tools, while the tool
  targets its tasks run still build for the host with the host's tools.
- A tool is looked up in `--tool` first, then the target platform's
  `platform_toolchains` entry, then `tools`, then the built-in default or `PATH`. This
  covers compiles, archives, links, CMake's compilers and generator, and rule actions.
  `--tool` wins on every platform.
- A target for such a platform links `bin/<target><exe_suffix>`, and `{bin:<target>}`,
  `kiln test` and the tool targets' paths follow it.
- A malformed `platform_toolchains` entry is an error naming the file and line.
- Link records and the patchable-object flags apply to the host platform only.
- A disabled plugin that names a dependency nobody fetched no longer fails `kiln plugins`,
  `kiln build --print-config-hash` or `kiln test`. `kiln build` already tolerated it.
  `kiln test` in a fresh clone now fetches and builds the way `kiln build` does.
- `.cluau` manifests are translated by cluau 0.36.1, whose translator keeps no
  thread-local state. Translations are unchanged. The first build after the upgrade
  expands every plugin's manifests again.

## 0.7.0

Dependencies can be release archives, modules compile C, and a build fetches only what it
uses. Existing manifests don't need to change.

- A `dependency` can be a release archive: `{ archive, sha256, strip?, format? }`, a URL
  (downloaded with `curl`) or a workspace-relative path, checked against its SHA-256,
  extracted with `tar` or `unzip` into the store and linked at `.kiln/deps/<name>` like a
  git tree. `strip` points the link that many folders down. An archive naming a path
  outside its folder, a hard link in a tar, a link in a zip, or a symbolic link leaving
  the tree is refused. `kiln cache` reports the kept archives and `--prune` removes the
  unused ones.
- A module compiles its `.c` sources as C, with `cc` and its new `c_std` field (else the
  workspace's); its precompiled header applies to its C++ sources only.
- A `cmake_configure` option written `dep:<name>/<path>` reaches CMake as that folder's
  absolute path. The configure reruns when a dependency it names (its source or a `dep:`
  option) moves to another pin.
- `kiln build`, `kiln test` and `kiln daemon` fetch a dependency only when a plugin the
  run enables names it (a workspace included from a dependency is still fetched first).
  `kiln fetch` still fetches every declared dependency.

## 0.6.1

Manifests are read with cluau 0.35.0. Existing manifests don't need to change, though
`kiln check` may report more in them.

- `.cluau` manifests are translated by cluau 0.35.0. Kiln 0.6.0 used cluau 0.5.0, so
  manifests can now use the language features and fixes from the releases in between.
  `kiln check` uses cluau 0.35.0's strict rules, which report some things it passed
  before, such as `any` in a function's return type. `kiln convert` uses the same
  release's converter.
- The first build after the upgrade expands every plugin's manifests again, because
  the translator's version is part of each expansion's key.
- Luau stays at 0.688.
- Kiln's suite uses hamr 0.2.2.

## 0.6.0

Libraries can include the libraries they build on. Existing manifests don't need to
change.

- An included workspace can include workspaces of its own, and a `workspaces` entry can
  name a dependency instead of a folder (`{ dependency = "hearth" }`): the workspace in
  that dependency's tree, which must be named like it. Each workspace is included once,
  by its name: the consumer's own entries come first, then their workspaces' entries,
  breadth first, and a later include of a name already included is skipped with its
  dependency not fetched. A different pin for it (a dependency's commit, or a folder's
  git checkout) is a warning naming both. A nested entry joins the layer of the entry
  that brought it in.
- `kiln build` and `kiln fetch` fetch a dependency's workspace and read it, and fetch
  what it declares in turn.
- `workspace "name"` now records its name; it was ignored before.

## 0.5.1

A project can include two libraries' workspaces when one depends on the other. Existing
manifests don't need to change.

- An included workspace's wrapper of one of its own dependencies (a plugin named like
  its `dependency`) gives way to another included workspace's plugin of that name, in
  either order, and isn't fetched; two included wrappers of one dependency use the first
  one's pin, the other pin a warning. Before, both were a duplicate plugin error, so a
  project couldn't include two libraries when one depended on the other.
- Kiln's suite uses hamr 0.2.1.

## 0.5.0

Composing workspaces, and a CMake configure as a task. Existing manifests don't need to
change, unless the workspace file or a target file reads `config`, which is now an error.

- `workspaces = { { path, layer } }` in `kiln.workspace.cluau` builds the workspaces
  inside it as part of it: their plugins and targets join, their manifests keep their
  own `build/` helpers, and their dependencies are fetched into the consumer's store. A
  consumer's plugin of the same name is used instead of an included one, so a shared
  library is built once; any other duplicate is an error.
- `extend "plugin/module" { ... }` in a plugin manifest appends defines, flags, includes,
  dependencies and link settings to another plugin's module or c_library. A dependency it
  adds must be in a plugin the extended one already depends on.
- `cmake_configure = { source, options, outputs }` on a module or c_library runs a CMake
  configure of a copy of `source` and puts the files it names on the library's public
  include path. CMake runs with downloads and package registries off, its home inside
  `.kiln/`, the workspace's compilers and none of the caller's CMake, compiler,
  pkg-config or git variables; it reruns when an option or a file it read changes. An
  output holding the checkout's absolute path is an error.
- A module depending on a plugin its own plugin doesn't list now says so, instead of an
  internal error.
- `.kiln/` holds a `.gitignore` of its own, so a repository needs no ignore line for it.
- `kiln check` finds the running Kiln's `types/build.d.luau` when the workspace has none,
  so another repository's CI can check its manifests with a released Kiln.
- Reading `config` in the workspace file or a target file is an error. Those files are
  read once for every config, so a config test there always saw an empty value and
  matched nothing; config-dependent settings belong on a module.
- Kiln's cluau submodule points at cluau's tagged v0.5.0 commit. The old pin was on no
  branch, so a recursive clone couldn't check it out. Kiln's suite uses hamr 0.2.0.

## 0.4.0

Dependencies, embedded files, and a CI action. Existing manifests don't need to change.

- `dependency "name" { git = "...", commit = "..." }` in `kiln.workspace.cluau` declares
  a repository the workspace builds from source. Kiln fetches it into the workspace's own
  store (`.kiln/store/`) and links it at `.kiln/deps/<name>`; manifests reach its files
  as `dep:<name>/...` in globs, sources, include folders and the other paths they write.
  Each repository and commit is fetched once, workspaces nested inside another share
  the outermost one's store (`share_store = false` opts out), and nothing is written
  outside the workspace. Git runs isolated from the caller's `GIT_*` variables, never
  prompts, and checks trees out without the user's config, so every machine gets the
  same bytes.
- `kiln fetch` fetches and links the declared dependencies; any build does too.
  `--dependency name=dir` (on `build`, `test`, `daemon` and `fetch`) links one to your
  own checkout for a run, and `kiln daemon` watches that checkout. `kiln cache` shows
  the store, and `kiln cache --prune` deletes what no workspace uses.
- A module's `embed = { name, files, base }` compiles files into it as a table,
  `<name>_files` and `<name>_count` in `<name>.embed.h`. Editing an embedded file
  rebuilds only the table. A name is used once per target.
- The `setup-kiln` action (`.github/actions/setup-kiln`) installs a release in a GitHub
  Actions job, checks its checksum and caches the dependency store.
- `seed.sh` keeps its download in the outermost workspace's store, so a Kiln checkout
  inside a project shares it.
- Fixed: a header a dependency task generates no longer costs one extra rebuild of the
  code that includes it after a fresh build.

## 0.3.0

Kiln builds itself from a released Kiln, and the CMake build is gone. Manifests don't
need to change.

- A checkout's first build starts from the seed, the release `build/seed.env` pins.
  `seed.sh [cache-dir]` downloads it once, checks it against the pinned SHA256 and
  prints its path. `./bootstrap.sh` has the seed build Kiln, then that Kiln builds
  itself and checks that rebuilding converges byte for byte. You need curl instead of
  CMake and Ninja.
- `--tool name=path` (on `build`, `test` and `daemon`) replaces one entry of the
  workspace's `tools` table for that run, for example `--tool cxx=clang++ --tool
  cc=clang`. A different compiler reruns the compiles.
- `kiln test` accepts a `target:config` spec, like `kiln build`.
- Kiln's suite is a Kiln target, `kiln_tests`. Kiln's own configs are `release`, `dev`
  and `dev-asan-ubsan`.
- Fixed: the trace store and the file-hash cache now close their SQLite connections,
  and the file lists of `glob` results are freed. Neither leak was seen before, because
  the old sanitizer build wasn't sanitizing.

## 0.2.1

Licensing and documentation only. Manifests and behaviour are unchanged.

- Kiln is now under the Odd Fish Society License, the licence it shares with its
  sibling libraries. A product that includes Kiln or is built with it credits it, and a
  product that uses several of the libraries can credit them all in one line.
- `CONTRIBUTING.md` explains how to report a problem, propose a change and build and
  test Kiln, and how contributions are licensed.
- The README's install command fetches the current release.
- CI runs with read-only permissions, as pull requests from forks now run it.

## 0.2.0

Manifests are cluau only. This changes the manifest API: every Luau manifest has to
be converted.

- Kiln reads the workspace file, targets, plugin manifests, `build/` helpers and rule
  libraries as cluau (`kiln.workspace.cluau`, `build/*.target.cluau`,
  `plugin.build.cluau`, `build/<name>.cluau`) and nothing else. A Luau manifest left
  in place stops the build with exit code 2 and names the file; Kiln never skips it.
  Other `.luau` files, such as a tool's data under `build/`, are left alone.
- `kiln convert <file.luau>... [--check]` converts Luau manifests with cluau's
  converter, checks that each result translates back to the same code, and only then
  replaces the file. Run it over a workspace's Luau manifests to move to 0.2:
  `kiln convert kiln.workspace.luau build/*.target.luau plugins/*/plugin.build.luau`.
- `kiln check` checks every manifest in strict mode with cluau's rules.
- The documentation is rewritten in plain prose, and the spec is now
  `docs/spec-outline.md`. Kiln's messages no longer use em dashes.
- `.luaurc` and the luau-lsp advice are gone; `types/build.d.luau` stays, as the
  definitions `kiln check` uses.

## 0.1.0

The first release.

- Workspaces of plugins, modules, cooks and targets, declared in Luau or
  cluau manifests and type-checked against `types/build.d.luau`
  (`kiln check`); unknown fields are errors.
- Content-hashed, incremental builds: a task reruns only when its inputs,
  parameters or tools changed, and a task whose output did not change stops
  the ripple. `kiln why-dirty`, `kiln build --explain` and `kiln query` say
  why.
- Plugins with public and private dependencies, toggled per target,
  platform and config, in layered roots whose dependencies may only point
  down.
- The C and C++ chain built in: discovered header dependencies,
  precompiled headers, code variants (targets that compile alike share the
  work), thin archives, one graph per run, `compile_commands.json` per
  target.
- Cook rules as cluau libraries over one `exec` task: depfiles, dyndeps,
  optional inputs, named outputs (`provides`, `{use:}`), aggregate rules,
  generated module sources, asset identity, tags and types, dead-output
  pruning; the standard library cooks shaders, textures, fonts and copies.
- KPAK2 packs per target, filtered by asset tags.
- `kiln daemon`: rebuild on save and a hot-reload socket, link records for
  a live-code patcher.
- Workspace commands (`command "name" { ... }`, `kiln <name>`), the
  workspace's `test_target` and `smoke` settings, and `kiln_version`.
- Kiln builds itself: `bootstrap.sh` checks that the self-build and the
  proof-build are byte-identical.
