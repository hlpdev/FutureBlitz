#pragma once

#include "fb/ast.hpp"
#include "fb/build_config.hpp"
#include "fb/codegen.hpp"
#include "fb/diagnostic.hpp"
#include "fb/disk.hpp"
#include "fb/library.hpp"
#include "fb/link.hpp"
#include "fb/lower.hpp"
#include "fb/mir.hpp"
#include "fb/process.hpp"
#include "fb/registry.hpp"
#include "fb/sema.hpp"
#include "fb/source.hpp"
#include "fb/token.hpp"

#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace fb {

#ifdef _WIN32
inline constexpr std::string_view executable_extension = ".exe";
#else
inline constexpr std::string_view executable_extension = "";
#endif

/// The package a program is, when a project.toml says: what `fb build` names its executable by
/// and writes it into, as <root>/build/<name>.
struct package_info_t {
    std::string name;
    std::string version;
    std::filesystem::path root;
    /// What its executable is named, without an extension: the package's name for its main file,
    /// or another main file's stem, as `fb run src/tool.fb` has.
    std::string program;
    /// It has no main file, so `fb check` checks its files, and it can't be built or run.
    bool library = false;
    /// A prebuilt library: its interface file, whose modules `fb check` checks, in place of
    /// source, which `fb build` needs. Empty for any other package.
    std::filesystem::path interface;
    /// The .ico file its executable has for its icon on Windows, or empty without one.
    std::filesystem::path icon;
};

/// A library the program has beside its executable, as its project.toml's `link = "beside"` says:
/// its package's name, folder, and interface file when it's prebuilt, and the native libraries its
/// file links: the program's system and dynamic ones, which it may call. Its static ones are in
/// the executable, which it takes them from, and its dynamic ones go beside it.
struct beside_library_t {
    std::string name;
    std::filesystem::path root;
    std::filesystem::path interface;
    native_libraries_t natives;
};

/// A module fb test makes of a doc comment's example, by its path in the program, and its test's
/// name, like "game.shapes.Circle.Area (example)".
struct doc_test_t {
    std::string path;
    std::string name;
};

/// Everything the front end makes from a program: its main file, and the files it imports, which
/// come after it in `sources`. Each file is a module, which the AST's module table names. The
/// tokens are the main file's, and the AST and analysis cover every file. They refer to the files
/// in `sources`, which stay put when the compilation moves. Moving it can allocate, which
/// clang-tidy reports as an exception escaping.
struct compilation_t { // NOLINT(bugprone-exception-escape)
    source_manager_t sources;
    /// The main file.
    file_id_t file{};
    /// Sorted by position.
    diagnostic_bag_t diagnostics;
    std::vector<token_t> tokens;
    ast_t ast;
    analysis_t analysis;
    /// The package, for a program a project.toml makes.
    std::optional<package_info_t> package;
    /// The [native] libraries of its packages, which it links.
    native_libraries_t natives;
    /// Where a project.toml names each of `natives`' system libraries, in their order.
    std::vector<span_t> system_spans;
    /// The interface files of the prebuilt libraries it compiles against, in place of their
    /// source, but for those beside it.
    std::vector<std::filesystem::path> interfaces;
    /// The libraries beside its executable, in the order its project.toml names them.
    std::vector<beside_library_t> beside;
    /// The builds of its packages, but its own, by name, which a library it builds records and a
    /// prebuilt one it uses has to have been built with.
    std::vector<package_build_t> builds;
    /// The files Embed, EmbedText, and EmbedFolder put in the program, each once, as messages
    /// name them: on disk, where they are. Each build reads them again, as it does `sources`,
    /// and a tool that rebuilds when the program's files change watches them too.
    std::vector<std::string> embedded;
    /// What Embed, EmbedText, and EmbedFolder named, on disk, found or not: a file, or a folder,
    /// whose files a change to changes what the program embeds, as a tool that checks it again
    /// knows, as the LSP does.
    std::vector<std::filesystem::path> embeds_named;
    /// Where each of `sources`' files is on disk, by its file_id_t, for a tool that names them
    /// by their paths there, as the LSP does. Empty for one that isn't a file of its own there:
    /// compile()'s, in memory, a prebuilt library's modules, in its interface file, and a
    /// library's empty main file.
    std::vector<std::filesystem::path> on_disk;
    /// For each of `sources`' files that's a prebuilt library's module, its interface file on
    /// disk, whose lines the module's are, where a tool can show its declarations, as the LSP's
    /// definitions do. Empty for the others.
    std::vector<std::filesystem::path> in_interface;
    /// For each of `sources`' files fb makes from another, a .proto's module, that file on disk,
    /// whose change changes the module, as a tool that checks again what imports it knows. Empty
    /// for the others.
    std::vector<std::filesystem::path> made_from;
    /// For fb test: the modules made of its package's doc comments' examples.
    std::vector<doc_test_t> doc_tests;

    [[nodiscard]] const source_file_t& source() const {
        return sources.get(file);
    }

    /// Where `id`'s file is on disk, or an empty path, as `on_disk` has it.
    [[nodiscard]] std::filesystem::path disk_path(file_id_t id) const;

    /// The interface file `id`'s file is a module of, or an empty path, as `in_interface` has it.
    [[nodiscard]] std::filesystem::path interface_path(file_id_t id) const;

    /// The file on disk `id`'s file is made from, or an empty path, as `made_from` has it.
    [[nodiscard]] std::filesystem::path made_from_path(file_id_t id) const;
};

/// A file a program can import besides its main file, by its path in the program: one of the
/// standard library's, like "std/core/error.fb", which is std.core.error, or one of the
/// program's own, by its path from the main file's folder, like "ui/hud.fb". It only declares
/// things.
struct library_file_t {
    std::string path;
    std::string text;
};

/// Where an Import looks for its module, by paths in the program, like library_file_t's.
struct import_paths_t {
    /// The file it names: "std/collections.fb" for std.collections, or "ui/hud.fb" for
    /// "./ui/hud" in main.fb.
    std::string file;
    /// For a dotted name, the folder whose files it names when the file isn't there:
    /// "std/collections". Its subfolders' files aren't among them.
    std::optional<std::string> folder;
};

/// What an Import can reach from a file: its package's own files, from its folder, the
/// modules of the packages its project.toml depends on, and the standard library's.
struct import_from_t {
    /// The importing file's path in the program.
    std::string_view importer;
    /// What the paths of the importer's package start with in the program: its name and a '/',
    /// like "game/" or "physics/", "std/" for the standard library, or "" without a
    /// project.toml.
    std::string_view package;
    /// How messages name the folder its paths can't leave: "the main file's folder", "the
    /// package's folder", or "the physics package's folder". std's is "std/".
    std::string_view folder;
    /// The importer's package's dependencies, by the names its project.toml gives them, which
    /// their files' paths in the program start with.
    std::span<const std::string> dependencies;
};

/// Where an Import in a file looks for `target`: a dotted name, like "std.collections", which is
/// std/collections.fb or the folder std/collections/, or "physics.shapes", in one of the
/// importer's package's dependencies, or its own, or when `quoted`, a path from the importer's
/// folder, with ".fb" added. Fails, saying why, for a dotted name that names neither, or a path
/// that's absolute, leaves its package's folder, or without a project.toml, goes into a folder
/// called std.
[[nodiscard]] std::expected<import_paths_t, std::string>
resolve_import(std::string_view target, bool quoted, const import_from_t& from);

/// resolve_import() for a program without a project.toml, whose own files are paths from its
/// main file's folder.
[[nodiscard]] std::expected<import_paths_t, std::string>
resolve_import(std::string_view target, bool quoted, std::string_view importer);

/// The symbols an #If finds defined in a build of `mode`: DEBUG or RELEASE, and the platform's,
/// like PLATFORM_WINDOWS.
[[nodiscard]] std::vector<std::string_view> defined_symbols(build_mode_t mode);

/// A main file through the front end, with the standard library, for a debug build: every
/// stage runs, even after errors. It loads std/core/, std.collections.map, and what their
/// imports and the main file's reach, each once.
[[nodiscard]] compilation_t compile(std::string path, std::string text);

/// Like compile(), but its imports find their files among `library`, in place of the standard
/// library and the disk, for a build of `mode`, which #If can test. The program's own files
/// have `lints`, or without them, a warning for each lint, but for the inspections, which don't
/// look.
[[nodiscard]] compilation_t compile(std::string path, std::string text,
                                    std::vector<library_file_t> library,
                                    build_mode_t mode = build_mode_t::DEBUG,
                                    const std::optional<lints_t>& lints = std::nullopt);

/// Which of a compilation's packages' build steps run before it, each after the steps of the
/// packages it depends on.
enum class build_steps_t : std::uint8_t {
    /// Each that's out of date, as fb build, run, test, check, and doc have them.
    RUN,
    /// Only one of the workspace's own packages or their path dependencies that has never run,
    /// or whose last run failed and what it read or its program has changed since; the others'
    /// files are their last run's, and a failed run's error is given again, as the LSP has them
    /// while code is typed. A registry's package's step never runs, and its files are the ones a
    /// build of the workspace made, as nothing writes in the cache.
    MISSING,
    /// None: each one's files are its last run's, and a failed run's error is given again, as
    /// MISSING has them, and one that has never run is an error that says fb build runs it, as
    /// `fb mcp`'s tools have them, which never run a program of the package's.
    KEPT,
    /// None, and none's files are in the build, as for a build step's own program.
    SKIP,
};

/// Like compile(), with the files on disk: the standard library's in std/, and the program's
/// own. `path` is a .fb file, whose folder the program's own paths start from, unless a
/// project.toml in its folder or above makes it part of that package, or a package's folder,
/// whose project.toml names its main file. A package's dependencies' files come from their
/// folders. Fails when the main file or the standard library can't be read, or a folder has no
/// project.toml; a project.toml's mistakes are the compilation's diagnostics, as a build step's
/// are, which run first as `steps` says, `status` saying each it runs, and when it waits for
/// another fb's.
[[nodiscard]] std::expected<compilation_t, std::string>
compile_file(const std::filesystem::path& path, build_mode_t mode = build_mode_t::DEBUG,
             build_steps_t steps = build_steps_t::RUN, const status_t& status = {});

/// For fb test: the package that `path` is the folder of, or that a .fb file at `path` is in,
/// like compile_file(), with each of its .fb files a module, the main file's too, whose
/// top-level code a test build leaves out, and each .fb file of its tests/ folder a module of a
/// package of its own, "<name>.tests", which depends on it and on what it depends on, as another
/// package would. Each example in its files' doc comments is a module too, in a package of its
/// own, "<name>.doctests", which depends on it as "<name>.tests" does. A .fb file outside a
/// package is compiled as compile_file() compiles it. Fails as compile_file() does, and its
/// build steps run as compile_file()'s do.
[[nodiscard]] std::expected<compilation_t, std::string>
compile_tests(const std::filesystem::path& path, build_mode_t mode = build_mode_t::DEBUG,
              const status_t& status = {});

/// What the front end reads in place of a file on disk, as an editor's text that isn't saved:
/// the text of the file at a path, as the driver joins its folder and its path in the program,
/// or nullopt to read the disk.
using source_reader_t =
    std::function<std::optional<std::string>(const std::filesystem::path& file)>;

/// What checks can share, so one doesn't redo another's work: the names the standard library's
/// modules declare Public, which a check that doesn't load a module gives in an error that a
/// name isn't declared, by each file's path in the program, with the text and the build mode
/// they're from. One check's driver parses every std file it doesn't load for them, which takes
/// longer than checking a module. Threads can share it.
struct std_names_cache_t {
    struct file_t {
        std::string text;
        build_mode_t mode = build_mode_t::DEBUG;
        std::vector<std_name_t> names;
    };

    /// A file's tokens and doc comments, as a lexing without errors found them, in the file of
    /// the check that lexed it, which another check of the same text takes as its own.
    struct lexed_t {
        std::vector<token_t> tokens;
        std::vector<span_t> docs;
    };

    /// The files a check loaded besides its own, parsed, in the order it loaded them, which the
    /// next check of the same files takes as they are while each is the same, as an editor's
    /// checks of the file being typed in are: each one's path, its file as that check had it,
    /// whose text the AST's names are in, whether it's a prebuilt library's interface, and its
    /// items.
    struct parsed_t {
        struct file_t {
            std::string path;
            std::unique_ptr<const source_file_t> source;
            bool prebuilt = false;
            std::vector<stmt_id_t> items;
        };

        ast_t ast;
        std::vector<file_t> files;
    };

    std::mutex mutex;
    std::map<std::string, file_t, std::less<>> files;
    /// The files' tokens, by the symbols defined and the text, which checks share too.
    std::unordered_map<std::string, std::shared_ptr<const lexed_t>> lexed;
    /// The parses of the files the last few checks' own files loaded, by the symbols defined
    /// and their own files' paths, and those of the check before, which only a second check of
    /// the same files in a row keeps, as the checks of the files that import an edited one
    /// don't need.
    std::map<std::string, std::shared_ptr<const parsed_t>, std::less<>> parsed;
    std::string last_checked;
};

/// What check_files() checks.
struct check_request_t {
    /// .fb files on disk: of one package, its tests/ folder's among them, or of the standard
    /// library. A file outside a package is checked on its own, as compile_file() checks it, and
    /// the rest are left out.
    std::vector<std::filesystem::path> files;
    /// One of a package's `files`, whose top-level code is checked, as the main file's. Without
    /// it, the others' top-level code is left out, as fb test's build leaves out another main
    /// file's.
    std::optional<std::filesystem::path> main;
    /// The texts of files that aren't saved.
    source_reader_t read;
    build_mode_t mode = build_mode_t::DEBUG;
    /// What the checks share, if they do.
    std_names_cache_t* cache = nullptr;
    /// What the checks know of the disk, if they share it, which its owner empties when the disk
    /// changes. Without it, a check asks the disk once for itself.
    disk_cache_t* disk = nullptr;
    /// Whether a package's files' doc comments' examples are checked too, as fb test compiles
    /// them, in a package of their own: for the LSP's references and renames, which find and
    /// change the names their code uses, in the doc comments.
    bool examples = false;
    /// Which build steps run first: while code is typed, only one that never ran, or whose
    /// failure's inputs changed.
    build_steps_t build_steps = build_steps_t::MISSING;
    /// The workspace's packages' folders, whose builds made the files of a registry's package's
    /// build step, which a check while code is typed takes, as it never runs one.
    std::vector<std::filesystem::path> workspace;
    /// Whether the inspections look: for the checks whose diagnostics are published, but not
    /// for references' and renames', which only need what's declared and used.
    bool inspect = true;
};

/// For the LSP, which checks only the files an edit touches: `request`'s files, each a module of
/// its own, as fb test's build has a package's, and what they import, but no other file of their
/// package. Fails as compile_file() does.
[[nodiscard]] std::expected<compilation_t, std::string> check_files(const check_request_t& request);

/// For the LSP, as a project.toml is typed: the package in `folder` and what it depends on, read
/// as a build reads them, with `read`'s texts of project.toml files that aren't saved, and its
/// build steps run as a check while code is typed runs them, but none of its code. The
/// compilation's diagnostics are the mistakes fb build would give in its project.toml files, and
/// its main file is the package's project.toml. Fails when that can't be read.
[[nodiscard]] std::expected<compilation_t, std::string>
check_manifest(const std::filesystem::path& folder, const source_reader_t& read,
               std::span<const std::filesystem::path> workspace = {});

/// For `fb test std`: the examples in the standard library's doc comments, each a module of a
/// program that uses std, with what they import. Fails when the standard library can't be read.
[[nodiscard]] std::expected<compilation_t, std::string>
compile_standard_tests(build_mode_t mode = build_mode_t::DEBUG);

/// For fb doc: the package that `path` is the folder of, or that a .fb file at `path` is in, with
/// each of its .fb files a module, as compile_tests() has them, without its tests or examples.
/// Fails as compile_file() does, and for a path in no package, and its build steps run as
/// `steps` says, as compile_file()'s do.
[[nodiscard]] std::expected<compilation_t, std::string>
compile_docs(const std::filesystem::path& path, build_mode_t mode = build_mode_t::DEBUG,
             const status_t& status = {}, build_steps_t steps = build_steps_t::RUN);

/// For `fb doc std`: every module of the standard library, with an empty main file. Its code
/// has `lints`, as a package's own does, when it's given them, for a check of std itself. Fails
/// when the standard library can't be read.
[[nodiscard]] std::expected<compilation_t, std::string>
compile_standard_docs(build_mode_t mode = build_mode_t::DEBUG,
                      const std::optional<lints_t>& lints = std::nullopt);

/// The tests fb test runs from a compilation: the @Test Functions of its main file's package and
/// that package's tests/ folder, in source order, each named by its module, like
/// "game.shapes.Area", and its examples' tests, named as its doc_tests are.
[[nodiscard]] std::vector<test_case_t> package_tests(const compilation_t& compilation);

/// The folder of the package that `folder` is in: the nearest one from it up with a
/// project.toml. nullopt when there's none.
[[nodiscard]] std::optional<std::filesystem::path>
find_package(const std::filesystem::path& folder);

/// Whether `file` is a .fb file in its package's tests/ folder, one of fb test's modules, which
/// imports the package as another package does and the folder's other files as its own. A tests/
/// folder with a project.toml of its own is a package of its own, whose files aren't.
[[nodiscard]] bool in_package_tests(const std::filesystem::path& file);

/// The standard library's files, from std/ in the source tree, sorted by path: its modules, and
/// the .proto files of protobuf's well-known types. Each is named like "std/core/error.fb". Fails
/// when one can't be read.
[[nodiscard]] std::expected<std::vector<library_file_t>, std::string> standard_library();

/// The C libraries std is built on that a program links, for the runtime's functions it calls
/// that use them: each whose prefix one of their names starts with.
[[nodiscard]] std::vector<const build_config::bundled_library_t*>
bundled_libraries(const mir_module_t& module, std::span<const library_binary_t> binaries = {});

/// What `fb build` writes for a library: its interface file and its binary, a .fblib, which name
/// one build, by its ABI hash.
struct library_build_t {
    std::string interface;
    std::string binary;
};

/// A library's build, from a compilation that checked it without errors, for `mode`. Fails with
/// lowering's or codegen's error, or "" after errors in `diagnostics`, the interface file's.
/// `folder`, the one fb runs in, gives its debug info the folders its files are in here, for a
/// library built for one program's build alone; without it, as for a prebuilt library, the build
/// is the same wherever it's made.
[[nodiscard]] std::expected<library_build_t, std::string>
build_library(const compilation_t& compilation, build_mode_t mode, diagnostic_bag_t& diagnostics,
              const std::string& folder = {});

/// The binaries of the prebuilt libraries a compilation uses, each the .fblib beside its .fbi,
/// which has to be the same build. Fails with why one isn't.
[[nodiscard]] std::expected<std::vector<library_binary_t>, std::string>
prebuilt_binaries(const compilation_t& compilation);

/// What a program's build links and puts beside its executable, which `fb build` reports: the
/// bundled C libraries its code and its libraries' call, and its libraries' files beside it.
struct program_build_t {
    std::vector<const build_config::bundled_library_t*> bundled;
    std::vector<std::string> beside;
};

/// Writes an executable for a module from a compilation without errors, creating the output's
/// folder if needed, linking the bundled C libraries it uses, with each library beside it, and
/// says what it linked in `built`. The object files in between are temporary.
[[nodiscard]] std::expected<void, std::string> build_program(const mir_module_t& module,
                                                             const compilation_t& compilation,
                                                             const std::filesystem::path& output,
                                                             build_mode_t mode,
                                                             program_build_t* built = nullptr);

/// What a failed link's errors, `failure` as build_program() gave it, are about, at the
/// program's lines.
struct link_errors_t {
    /// A C symbol that no library defines, at the first Extern Function that declares it, and a
    /// system library that the linker can't find, at the project.toml line that names it.
    std::vector<diagnostic_t> errors;
    /// Whether those are all the linker's errors.
    bool complete = false;
};

[[nodiscard]] link_errors_t link_errors(const compilation_t& compilation, std::string_view failure);

/// A new path in the system's temporary folder, like "futureblitz/hello-1a2b3c4d.exe".
[[nodiscard]] std::filesystem::path temporary_path(const std::filesystem::path& stem,
                                                   std::string_view extension);

/// Removes `path`, a file or a folder and what's in it, that temporary_path() named, and gives
/// whether it's gone. A program that just ended can hold its files for a moment while Windows,
/// or a scanner that read the new executable, lets go of them, so a removal that fails is tried
/// again for up to two seconds.
bool remove_temporary(const std::filesystem::path& path);

/// Makes `folder`, that temporary_path() named, and holds it for this process, for as long as the
/// lock lives, so sweep_temporary() leaves it. Release the lock before removing the folder.
[[nodiscard]] std::optional<file_lock_t> hold_temporary(const std::filesystem::path& folder);

/// Removes the folders hold_temporary() made whose process has gone without removing them, as one
/// that's killed does, which nothing else can do for it.
void sweep_temporary();

} // namespace fb
