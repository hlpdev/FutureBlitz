#pragma once

#include "fb/diagnostic.hpp"
#include "fb/lint.hpp"
#include "fb/semver.hpp"
#include "fb/source.hpp"

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace fb {

/// A dependency a project.toml names: a package from a registry, by a range of its versions, a
/// local package, by its folder, or both, a local package that's published too, which builds use
/// the folder of and a published package's project.toml names by its range.
struct dependency_t {
    /// The name its modules are imported by, like `physics` in `Import physics.shapes`.
    std::string name;
    span_t name_span;
    /// For a local package, its folder, from the project.toml's folder, as written. Empty for one
    /// only from a registry.
    std::string path;
    /// Where its path is written.
    span_t path_span;
    /// Where its path's key and value, `path = "../physics"`, are written, which `fb publish`
    /// takes out of a dependency with a range too.
    span_t path_entry_span;
    /// For a package from a registry, the versions it takes, like "1.2". A local package's folder
    /// has to have one of them too.
    std::optional<version_range_t> range;
    /// Where its range is written.
    span_t range_span;
    /// The registry it's from, as [registries] names it; nullopt for futureblitz.dev's.
    std::optional<std::string> registry;
    std::optional<span_t> registry_span;
    /// `link = "beside"`: a library built into a file of its own beside the executable, rather
    /// than into it, which only the program's own project.toml decides.
    bool beside = false;
    /// Where `link` is written, if it is.
    std::optional<span_t> link_span;
};

/// How a native library links.
enum class native_kind_t : std::uint8_t {
    /// An archive, linked into the program.
    STATIC,
    /// One the system's linker finds by its name, as -lname.
    SYSTEM,
    /// A dynamic library, which the program loads as it starts, from beside it.
    DYNAMIC,
};

/// A C library a project.toml's [native] names, which `Extern "C" Lib "name"` refers to.
struct native_t {
    /// The name Lib gives it, like "joltc".
    std::string name;
    span_t name_span;
    native_kind_t kind = native_kind_t::STATIC;
    /// For a static one, its archive from the project.toml's folder, as written, which may
    /// leave out its "lib" prefix and its extension: "libs/joltc" for libs/libjoltc.a. For a
    /// dynamic one, its file from there without them, "native/{target}/engine" for engine.dll
    /// or libengine.so. For a system one, the name the linker takes, like "m" for -lm. A
    /// static or dynamic one's "{target}" is the build's target.
    std::string path;
    span_t path_span;
};

/// A registry [registries] names, by its index: an http:// or https:// URL, a file:// one, or a
/// folder, from the project.toml's folder.
struct registry_entry_t {
    std::string name;
    std::string index;
    span_t index_span;
};

/// The name of futureblitz.dev's registry, which a dependency is from unless it says otherwise,
/// and which [registries] can name again, for a mirror.
inline constexpr std::string_view default_registry = "futureblitz";

/// A package's build step, its [build]: a program fb builds and runs before it compiles the
/// package, whose .fb files are the package's modules, and whose other files their Embeds take.
struct build_step_t {
    /// Its main file, from the folder of its package: this one's, or `package`'s.
    std::string program;
    span_t program_span;
    /// The dependency whose program it is, as [dependencies] names it, or nullopt for the
    /// package's own.
    std::optional<std::string> package;
    std::optional<span_t> package_span;
};

/// What a package builds, as project.toml's `type` says.
enum class package_type_t : std::uint8_t {
    /// A program, from its main file.
    EXECUTABLE,
    /// Modules that programs use, built into them or beside them.
    LIBRARY,
};

/// A package's project.toml, read.
struct manifest_t {
    /// An identifier, which messages show and the package's build is named by.
    std::string name;
    span_t name_span;
    /// Semver, like "0.1.0" or "1.0.0-beta.2".
    std::string version;
    /// What it builds, when `type` is written. Without it, a package with its main file is an
    /// executable, and one without is a library.
    std::optional<package_type_t> type;
    std::optional<span_t> type_span;
    /// The main file, from the project.toml's folder. A package without it is a library.
    std::string main = "main.fb";
    std::optional<span_t> main_span;
    /// `[project] icon`: the .ico file its executables have for their icon on Windows, from the
    /// project.toml's folder.
    std::optional<std::string> icon;
    span_t icon_span;
    std::vector<dependency_t> dependencies;
    /// Its [native] libraries, in the order the file has them.
    std::vector<native_t> natives;
    /// `[format] width`: the line width `fb fmt` formats its code to.
    std::optional<std::uint32_t> format_width;
    /// [lints]: each lint's level in its code, a warning unless it says otherwise.
    lints_t lints;
    /// [lints]'s dependencies: whether a program's build gives its path dependencies' warnings too.
    bool lint_dependencies = false;
    /// [build], its build step, if it has one.
    std::optional<build_step_t> build;
    /// What a registry shows of it, which `fb publish` needs some of: a line about it, its
    /// license as an SPDX expression, the files of its license and its readme, when they aren't
    /// LICENSE and README.md, its repository's, home page's, and documentation's URLs, and its
    /// keywords.
    std::optional<std::string> description;
    std::optional<std::string> license;
    std::optional<std::string> license_file;
    std::optional<std::string> readme;
    std::optional<std::string> repository;
    std::optional<std::string> homepage;
    std::optional<std::string> documentation;
    std::vector<std::string> keywords;
    /// `[project] fb`: the versions of fb it builds with, which a build and a registry's resolver
    /// check.
    std::optional<version_range_t> fb;
    span_t fb_span;
    /// [registries], in the order the file has them.
    std::vector<registry_entry_t> registries;
};

/// A table project.toml has, which the LSP completes and explains.
struct manifest_table_t {
    std::string_view name;
    /// What it's for, a sentence in Markdown.
    std::string_view description;
};

/// A key of one of project.toml's tables, which the LSP completes and explains: [project]'s,
/// [format]'s, and [build]'s, and the keys of a dependency's own table, `{ path = "../x" }`, a
/// native library's, and a registry's, whose `table` is "dependencies", "native", or
/// "registries".
struct manifest_key_t {
    std::string_view table;
    std::string_view key;
    /// What it is, a sentence in Markdown.
    std::string_view description;
    /// A value it can have, as TOML writes it, like `"0.1.0"`.
    std::string_view example;
    /// The strings it can be, when they're few, like "executable" and "library".
    std::span<const std::string_view> values;
};

/// project.toml's tables, in the order the spec has them.
[[nodiscard]] std::span<const manifest_table_t> manifest_tables();

/// The keys read_manifest() reads, in each table in the order the spec has them.
[[nodiscard]] std::span<const manifest_key_t> manifest_keys();

/// The project.toml `file`, which `manifest` is read from, as a published package has it: without
/// the path of each dependency with a range too, as its builds are from the registry. nullopt when
/// a path can't be taken out without changing anything else.
[[nodiscard]] std::optional<std::string> published_manifest(const source_file_t& file,
                                                            const manifest_t& manifest);

/// The project.toml `text`, as a published package has it, read as though it's on the registry
/// whose canonical index is `index`: each dependency that names no registry names that one, which
/// a [registries] name it didn't have gives. Comments and layout aren't kept. nullopt when it isn't
/// TOML, or its dependencies or [registries] aren't what read_manifest() takes.
[[nodiscard]] std::optional<std::string> with_own_registry(std::string_view text,
                                                           std::string_view index);

/// Why `text` isn't an SPDX license expression, like "MIT OR Apache-2.0", or nullopt when it is
/// one. Only its form is checked; the registry checks its licenses' names against SPDX's list.
[[nodiscard]] std::optional<std::string> license_error(std::string_view text);

/// Whether `index`, as [registries] writes it, is a folder or a file:// URL: a registry on disk.
[[nodiscard]] bool is_local_index(std::string_view index);

/// `index` with its URL's scheme in lowercase, as schemes are the same in any letter case, or
/// why it isn't one an index takes: http, https, or file. A folder is as it is.
[[nodiscard]] std::expected<std::string, std::string> with_index_scheme(std::string_view index);

/// Whether `url` is an http:// URL whose host is this machine's: localhost or a name in it,
/// 127.0.0.1, or [::1], the only ones a registry can be at without TLS.
[[nodiscard]] bool is_loopback_url(std::string_view url);

/// Whether text is a name a native library can have, or a system library's name for the
/// linker: ASCII letters, digits, '_', '-', '.', and '+', not starting with '-'.
[[nodiscard]] bool is_library_name(std::string_view text);

/// Why text can't be a package's name, which is an identifier, but not std, or nullopt when it
/// can be.
[[nodiscard]] std::optional<std::string> package_name_error(std::string_view text);

/// Whether this fb is one the package `manifest` is of builds with, by its `fb` range.
[[nodiscard]] bool takes_this_fb(const manifest_t& manifest);

/// Reads `file`, a project.toml: errors for what it can't use, at their lines, and warnings for
/// the keys it doesn't know. nullopt after an error.
[[nodiscard]] std::optional<manifest_t> read_manifest(const source_file_t& file,
                                                      diagnostic_bag_t& diagnostics);

} // namespace fb
