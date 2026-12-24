#include "fb/manifest.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct read_t {
    std::optional<fb::manifest_t> manifest;
    /// "error: <text the span covers>: message", or "warning: ...", in order.
    std::vector<std::string> diagnostics;
};

/// Reads `text` as a project.toml.
read_t read(const std::string_view text) {
    const fb::source_file_t file(fb::file_id_t{}, "project.toml", std::string(text));
    fb::diagnostic_bag_t bag;
    read_t result{ .manifest = fb::read_manifest(file, bag) };
    for (const fb::diagnostic_t& diagnostic : bag.diagnostics()) {
        result.diagnostics.push_back(std::format(
            "{}: {}: {}", diagnostic.severity == fb::severity_t::ERROR ? "error" : "warning",
            file.slice(diagnostic.span), diagnostic.message));
    }

    return result;
}

using diagnostics_t = std::vector<std::string>;

} // namespace

TEST_CASE("a project.toml names the package, its version, and its dependencies", "[manifest]") {
    const read_t game = read("[project]\n"
                             "name = \"game\"\n"
                             "version = \"0.1.0\"\n"
                             "\n"
                             "[dependencies]\n"
                             "physics = { path = \"../physics\" }\n"
                             "ui = { path = \"libs/ui\" }\n");
    CHECK(game.diagnostics.empty());
    REQUIRE(game.manifest);
    const fb::manifest_t manifest = game.manifest.value_or(fb::manifest_t{});
    CHECK(manifest.name == "game");
    CHECK(manifest.version == "0.1.0");
    CHECK(manifest.main == "main.fb");
    REQUIRE(manifest.dependencies.size() == 2);
    CHECK(manifest.dependencies[0].name == "physics");
    CHECK(manifest.dependencies[0].path == "../physics");
    CHECK(manifest.dependencies[1].name == "ui");

    // main names another main file, and a key it doesn't know is only a warning.
    const read_t tool = read("[project]\n"
                             "name = \"tool\"\n"
                             "version = \"2.10.3\"\n"
                             "main = \"src/tool.fb\"\n"
                             "authors = [\"me\"]\n"
                             "\n"
                             "[badges]\n");
    REQUIRE(tool.manifest);
    CHECK(tool.manifest.value_or(fb::manifest_t{}).main == "src/tool.fb");
    CHECK(tool.diagnostics ==
          diagnostics_t{ "warning: authors: [project] doesn't use 'authors'",
                         "warning: badges: project.toml doesn't use 'badges'" });
}

TEST_CASE("a project.toml's type says whether it's an executable or a library", "[manifest]") {
    const std::string_view project = "[project]\nname = \"physics\"\nversion = \"0.1.0\"\n";
    CHECK_FALSE(read(project).manifest.value_or(fb::manifest_t{}).type);

    const read_t library = read(std::string(project) + "type = \"library\"\n");
    CHECK(library.diagnostics.empty());
    CHECK(library.manifest.value_or(fb::manifest_t{}).type == fb::package_type_t::LIBRARY);
    CHECK(read(std::string(project) + "type = \"executable\"\n")
              .manifest.value_or(fb::manifest_t{})
              .type == fb::package_type_t::EXECUTABLE);

    CHECK(read(std::string(project) + "type = \"plugin\"\n").diagnostics ==
          diagnostics_t{ "error: \"plugin\": a package's type is \"executable\" or \"library\", "
                         "not \"plugin\"" });
    CHECK(read(std::string(project) + "type = 1\n").diagnostics ==
          diagnostics_t{ "error: 1: 'type' is text, like \"library\"" });
    CHECK(read(std::string(project) + "type = \"library\"\nmain = \"main.fb\"\n").diagnostics ==
          diagnostics_t{ "error: \"main.fb\": a library has no main file; its files are its "
                         "modules" });
}

TEST_CASE("a project.toml's mistakes are reported at their lines", "[manifest]") {
    CHECK(read("[project\n").diagnostics.size() == 1);
    CHECK(read("[project\n").diagnostics.front().starts_with("error: "));
    CHECK(read("[project\n").diagnostics.front().contains("project.toml isn't valid TOML: "));
    CHECK_FALSE(read("[project\n").manifest);

    CHECK(read("").diagnostics ==
          diagnostics_t{ "error: : project.toml needs a [project] table, with the package's name "
                         "and version" });
    CHECK(read("[project]\nversion = \"1.0.0\"\n").diagnostics ==
          diagnostics_t{ "error: project: [project] needs the package's name, like name = "
                         "\"game\"" });
    CHECK(read("[project]\nname = \"game\"\n").diagnostics ==
          diagnostics_t{ "error: project: [project] needs a version, like version = \"0.1.0\"" });
    CHECK(read("[project]\nname = \"my game\"\nversion = \"1.0\"\nmain = \"../x.fb\"\n")
              .diagnostics ==
          diagnostics_t{
              "error: \"my game\": a package's name is an identifier, like game or my_physics, "
              "not \"my game\"",
              "error: \"1.0\": a package's version is three numbers, like \"0.1.0\", and maybe a "
              "pre-release, like \"1.0.0-beta.1\", not \"1.0\"",
              "error: \"../x.fb\": 'main' is a .fb file in the package's folder, like \"main.fb\" "
              "or \"src/game.fb\", not \"../x.fb\"",
          });
    CHECK(read("[project]\nname = \"std\"\nversion = \"1.0.0\"\n").diagnostics ==
          diagnostics_t{ "error: \"std\": std is the standard library's name" });
    CHECK(read("[project]\nname = 5\nversion = \"1.0.0\"\n").diagnostics ==
          diagnostics_t{ "error: 5: 'name' is text, like \"game\"" });
}

TEST_CASE("a dependency is a range of a registry's versions, or a local package's folder",
          "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t versioned =
        read(std::format("{}[dependencies]\nphysics = \"1.2\"\nshapes = {{ version = \"~0.3\", "
                         "link = \"beside\" }}\ntools = {{ version = \"2\", registry = \"company\" "
                         "}}\n\n[registries]\ncompany = {{ index = "
                         "\"https://packages.example.com/index\" }}\nlocal = {{ index = "
                         "\"..\\\\registry\\\\index\" }}\n",
                         project));
    CHECK(versioned.diagnostics.empty());
    const fb::manifest_t manifest = versioned.manifest.value_or(fb::manifest_t{});
    REQUIRE(manifest.dependencies.size() == 3);
    CHECK(manifest.dependencies[0].path.empty());
    const auto range_of = [](const fb::dependency_t& dependency) {
        return dependency.range ? dependency.range->text : std::string("none");
    };
    CHECK(range_of(manifest.dependencies[0]) == "1.2");
    CHECK_FALSE(manifest.dependencies[0].registry);
    CHECK(range_of(manifest.dependencies[1]) == "~0.3");
    CHECK(manifest.dependencies[1].beside);
    CHECK(manifest.dependencies[2].registry == "company");
    REQUIRE(manifest.registries.size() == 2);
    CHECK(manifest.registries[0].name == "company");
    CHECK(manifest.registries[0].index == "https://packages.example.com/index");
    CHECK(manifest.registries[1].index == "../registry/index");

    CHECK(read(std::format("{}[dependencies]\nphysics = \"1.2.x\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"1.2.x\": \"1.2.x\" isn't a version, which is up to three "
                         "numbers, like 1.2 or 1.2.3" });
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ link = \"beside\" }}\n", project))
              .diagnostics ==
          diagnostics_t{ "error: { link = \"beside\" }: a dependency needs a range of versions, "
                         "like physics = \"1.2\", or a local package's folder, like physics = { "
                         "path = \"../physics\" }" });
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ path = \"../p\", version = \"1.x\" }}\n",
                           project))
              .diagnostics ==
          diagnostics_t{ "error: \"1.x\": \"1.x\" isn't a version, which is up to three numbers, "
                         "like 1.2 or 1.2.3" });
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ path = \"../p\", registry = \"x\" }}\n",
                           project))
              .diagnostics ==
          diagnostics_t{ "error: \"x\": a local package, by its path, isn't from a registry, so "
                         "it takes no 'registry' without a 'version' too, which a published "
                         "package depends on" });
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ version = \"1\", registry = \"nope\" "
                           "}}\n",
                           project))
              .diagnostics ==
          diagnostics_t{ "error: \"nope\": there's no registry 'nope' in [registries], which "
                         "names each by its index, like nope = { index = "
                         "\"https://packages.example.com/index/\" }" });
    // futureblitz.dev's is there without [registries].
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ version = \"1\", registry = "
                           "\"futureblitz\" }}\n",
                           project))
              .diagnostics.empty());
    CHECK(read(std::format("{}[dependencies]\nphysics = 5\n", project)).diagnostics ==
          diagnostics_t{ "error: 5: a dependency is a range of a package's versions, like "
                         "physics = \"1.2\", or a local package's folder, like physics = { path = "
                         "\"../physics\" }" });
    CHECK(read(std::format("{}[dependencies]\n\"my-lib\" = {{ path = \"../x\" }}\nstd = {{ path "
                           "= \"../std\" }}\n",
                           project))
              .diagnostics ==
          diagnostics_t{
              "error: \"my-lib\": a dependency's name is an identifier, like physics, not "
              "\"my-lib\"",
              "error: std: std is the standard library's name",
          });

    // A path that isn't text is one mistake.
    CHECK(read(std::format("{}[dependencies]\nphysics = {{ path = 5 }}\n", project)).diagnostics ==
          diagnostics_t{ "error: 5: 'path' is text, like \"../physics\"" });
    CHECK(
        read(std::format("{}[dependencies]\nphysics = {{ version = 1 }}\n", project)).diagnostics ==
        diagnostics_t{ "error: 1: 'version' is text, like \"1.2\"" });
}

TEST_CASE("a local package that's published too has both its path and its version", "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t both = read(std::format(
        "{}[dependencies]\nengine = {{ path = \"..\\\\engine\", version = \"0.1\" }}\ntools = {{ "
        "version = \"2\", path = \"../tools\", registry = \"company\" }}\n\n[registries]\ncompany "
        "= {{ index = \"https://packages.example.com/index\" }}\n",
        project));
    CHECK(both.diagnostics.empty());
    const fb::manifest_t manifest = both.manifest.value_or(fb::manifest_t{});
    REQUIRE(manifest.dependencies.size() == 2);
    const fb::dependency_t& engine = manifest.dependencies[0];
    CHECK(engine.path == "../engine");
    CHECK(engine.range.value_or(fb::version_range_t{}).text == "0.1");
    CHECK(manifest.dependencies[1].path == "../tools");
    CHECK(manifest.dependencies[1].registry == "company");
}

TEST_CASE("a published package's project.toml has its dependencies' versions, not their paths",
          "[manifest]") {
    const auto published = [](const std::string_view text) {
        const fb::source_file_t file(fb::file_id_t{}, "project.toml", std::string(text));
        fb::diagnostic_bag_t bag;
        const std::optional<fb::manifest_t> manifest = fb::read_manifest(file, bag);
        REQUIRE(manifest);
        return fb::published_manifest(file, *manifest).value_or("(none)");
    };
    const std::string project = "[project]\nname = \"audio\"\nversion = \"0.1.0\"\n\n";

    // In an inline table, the path goes with the comma after it, or before it when it's last.
    CHECK(published(project + "[dependencies]\nengine = { path = \"../engine\", version = "
                              "\"0.1\", link = \"beside\" }\nshapes = \"1\"\n") ==
          project + "[dependencies]\nengine = { version = \"0.1\", link = \"beside\" }\nshapes = "
                    "\"1\"\n");
    CHECK(published(project + "[dependencies]\nengine = {version=\"0.1\" ,path=\"../engine\"}\n") ==
          project + "[dependencies]\nengine = {version=\"0.1\"}\n");

    // A dotted key in an inline table goes with its dotted names, bare or quoted.
    CHECK(published("dependencies = { engine.path = \"../engine\", engine.version = \"0.1\" }\n" +
                    project) == "dependencies = { engine.version = \"0.1\" }\n" + project);
    CHECK(
        published("dependencies = { engine.version = \"0.1\", \"engine\" . 'path' = \"../e\" }\n" +
                  project) == "dependencies = { engine.version = \"0.1\" }\n" + project);
    CHECK(published("dependencies.engine.path = \"../engine\"\ndependencies.engine.version = "
                    "\"0.1\"\n" +
                    project) == "dependencies.engine.version = \"0.1\"\n" + project);
    CHECK(published(project + "[dependencies]\nengine . path = \"../engine\"\nengine . version = "
                              "\"0.1\"\n") ==
          project + "[dependencies]\nengine . version = \"0.1\"\n");

    // A table's line goes, with its comment, and so does a dotted key's, in CRLF's lines too.
    CHECK(published(project + "[dependencies.engine]\nversion = \"0.1\"\n  path = \"../engine\" "
                              "# beside this one\nlink = \"beside\"\n") ==
          project + "[dependencies.engine]\nversion = \"0.1\"\nlink = \"beside\"\n");
    CHECK(published(project + "[dependencies]\r\nengine.path = '../engine'\r\nengine.version = "
                              "\"0.1\"\r\n") ==
          project + "[dependencies]\r\nengine.version = \"0.1\"\r\n");

    // A path alone is left for fb publish to refuse, and a file without paths is as it was.
    CHECK(published(project + "[dependencies]\nlocal = { path = \"../local\" }\n") ==
          project + "[dependencies]\nlocal = { path = \"../local\" }\n");
    CHECK(published(project + "# no dependencies\n") == project + "# no dependencies\n");
}

TEST_CASE("a published package's dependencies that name no registry are its registry's",
          "[manifest]") {
    // The manifest as read again, or an empty one.
    const auto read = [](const std::string_view text) {
        const std::optional<std::string> verified =
            fb::with_own_registry(text, "https://staging.example.com/index/");
        const fb::source_file_t file(fb::file_id_t{}, "project.toml", verified.value_or(""));
        fb::diagnostic_bag_t bag;
        return fb::read_manifest(file, bag).value_or(fb::manifest_t{});
    };
    const std::string project = "[project]\nname = \"audio\"\nversion = \"0.1.0\"\n\n";

    // A range alone, an inline table, and a table each name the new registry, and one that names
    // a registry keeps it.
    const fb::manifest_t forms =
        read(project + "[registries]\ncompany = { index = \"https://packages.example.com/index/\" "
                       "}\npublished_to = { index = \"https://other.example.com/index/\" }\n\n"
                       "[dependencies]\nengine = \"1.0\"\nmath = { version = \"2\", link = "
                       "\"beside\" }\ntools = { version = \"3\", registry = \"company\" }\n\n"
                       "[dependencies.shapes]\nversion = \"0.3\"\n");
    REQUIRE(forms.dependencies.size() == 4);
    for (const fb::dependency_t& dependency : forms.dependencies) {
        INFO(dependency.name);
        CHECK(dependency.registry == (dependency.name == "tools" ? "company" : "published_to_"));
    }

    const auto math = std::ranges::find(forms.dependencies, "math", &fb::dependency_t::name);
    REQUIRE(math != forms.dependencies.end());
    CHECK(math->beside);
    CHECK(math->range.value_or(fb::version_range_t{}).text == "2");
    const auto added =
        std::ranges::find(forms.registries, "published_to_", &fb::registry_entry_t::name);
    REQUIRE(added != forms.registries.end());
    CHECK(added->index == "https://staging.example.com/index/");
    CHECK(forms.registries.size() == 3);

    // Without [registries], it's made.
    const fb::manifest_t made = read(project + "[dependencies]\nengine = \"1\"\n");
    REQUIRE(made.registries.size() == 1);
    REQUIRE(made.dependencies.size() == 1);
    CHECK(made.registries.front().name == "published_to");
    CHECK(made.dependencies.front().registry == "published_to");

    // What has nothing to change stays as it was, and what isn't TOML, or isn't what a manifest
    // has, is nullopt.
    const std::string own =
        project + "# its own\n[dependencies]\ntools = { version = \"3\", registry = \"x\" }\n";
    CHECK(fb::with_own_registry(own, "https://x/") == own);
    CHECK(fb::with_own_registry(project, "https://x/") == project);
    CHECK_FALSE(fb::with_own_registry("[project\n", "https://x/"));
    CHECK_FALSE(fb::with_own_registry("registries = 1\n" + project + "[dependencies]\na = \"1\"\n",
                                      "https://x/"));
    CHECK_FALSE(fb::with_own_registry(project + "[dependencies]\na = 1\n", "https://x/"));
}

TEST_CASE("[build] names the program a package's build step runs, its own or a dependency's",
          "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t own =
        read(std::format("{}[build]\nprogram = \"tools\\\\generate.fb\"\nnice = 1\n", project));
    CHECK(own.diagnostics == diagnostics_t{ "warning: nice: [build] doesn't use 'nice'" });
    const fb::manifest_t manifest = own.manifest.value_or(fb::manifest_t{});
    CHECK(manifest.build.has_value());
    CHECK(manifest.build.value_or(fb::build_step_t{}).program == "tools/generate.fb");
    CHECK_FALSE(manifest.build.value_or(fb::build_step_t{}).package);

    // A dependency's, which [dependencies] can name after it.
    const read_t theirs = read(std::format(
        "{}[build]\npackage = \"tools\"\nprogram = \"cook.fb\"\n\n[dependencies]\ntools = {{ path "
        "= \"../tools\" }}\n",
        project));
    CHECK(theirs.diagnostics.empty());
    const fb::manifest_t named = theirs.manifest.value_or(fb::manifest_t{});
    CHECK(named.build.value_or(fb::build_step_t{}).package == "tools");

    CHECK(read(std::format("build = \"tools/generate.fb\"\n{}", project)).diagnostics ==
          diagnostics_t{ "error: build: 'build' is a table, [build], with the program its build "
                         "step runs" });
    CHECK(read(std::format("{}build = \"tools/generate.fb\"\n", project)).diagnostics ==
          diagnostics_t{ "error: build: a build step is a table of its own, [build], with the "
                         "program it runs, like program = \"tools/generate.fb\"" });
    CHECK(read(std::format("{}[build]\nprogram = \"generate.txt\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"generate.txt\": [build]'s program is a .fb file in its "
                         "package's folder, like \"tools/generate.fb\", not \"generate.txt\"" });
    CHECK(read(std::format("{}[build]\nprogram = 5\n", project)).diagnostics ==
          diagnostics_t{ "error: 5: 'program' is text, like \"tools/generate.fb\"" });
    CHECK(read(std::format("{}[build]\nprogram = \"a.fb\"\npackage = \"tools\"\n", project))
              .diagnostics ==
          diagnostics_t{ "error: \"tools\": [build]'s package is one of [dependencies], whose "
                         "program the build step is, and there's no tools there" });
}

TEST_CASE("[registries] names registries by their indexes", "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t named =
        read(std::format("{}[registries]\nfutureblitz = {{ index = \"http://127.0.0.1:8080/\" }}\n"
                         "dev = {{ index = \"http://index.localhost:8787/\" }}\n"
                         "disk = {{ index = \"file:///C:/registry/index\" }}\n",
                         project));
    CHECK(named.diagnostics.empty());
    REQUIRE(named.manifest);
    CHECK(named.manifest.value_or(fb::manifest_t{}).registries.size() == 3);

    CHECK(read(std::format("{}[registries]\nnear = {{ index = \"http://example.com/index/\" }}\n",
                           project))
              .diagnostics.front()
              .contains("is https://, or http:// only on this machine"));
    CHECK(read(std::format("{}[registries]\nnear = {{ index = \"http://localhost.example.com/\" "
                           "}}\n",
                           project))
              .diagnostics.front()
              .contains("is https://"));
    CHECK(read(std::format("{}[registries]\nnear = {{ index = \"\" }}\n", project)).diagnostics ==
          diagnostics_t{ "error: \"\": a registry's index can't be empty" });
    CHECK(read(std::format("{}[registries]\nnear = {{ url = \"x\" }}\n", project)).diagnostics ==
          diagnostics_t{
              "warning: url: a registry doesn't use 'url'",
              "error: { url = \"x\" }: a registry needs its index, like company = { index = "
              "\"https://packages.example.com/index/\" }",
          });
    CHECK(read(std::format("{}[registries]\n\"my-co\" = {{ index = \"x\" }}\n", project))
              .diagnostics ==
          diagnostics_t{ "error: \"my-co\": a registry's name is an identifier, like company, not "
                         "\"my-co\"" });
    CHECK(read(std::format("{}registries = 3\n", project)).diagnostics.size() == 1);

    // resolve-6: a scheme is http, https, or file, in any letter case, which is kept lowercase.
    const read_t capitals = read(std::format(
        "{}[registries]\nnear = {{ index = \"HTTPS://Packages.example.com/index/\" }}\n", project));
    CHECK(capitals.diagnostics.empty());
    CHECK(capitals.manifest.value_or(fb::manifest_t{}).registries.front().index ==
          "https://Packages.example.com/index/");
    CHECK(read(std::format("{}[registries]\nnear = {{ index = \"ftp://example.com/index/\" }}\n",
                           project))
              .diagnostics ==
          diagnostics_t{ "error: \"ftp://example.com/index/\": a registry's index is an https:// "
                         "URL, an http:// one on this machine, or a folder, not a ftp:// URL" });
    CHECK(
        read(std::format("{}[registries]\nnear = {{ index = \"Http://example.com/\" }}\n", project))
            .diagnostics.front()
            .contains("is https://, or http:// only on this machine"));
}

TEST_CASE("[project] says what a registry shows of the package", "[manifest]") {
    const read_t shown =
        read("[project]\nname = \"physics\"\nversion = \"1.0.0-beta.2\"\n"
             "description = \"A 2D physics engine\"\n"
             "license = \"MIT OR (Apache-2.0 WITH LLVM-exception)\"\n"
             "license_file = \"legal\\\\LICENSE-MIT\"\nreadme = \"docs/README.md\"\n"
             "repository = \"https://github.com/me/physics\"\n"
             "homepage = \"https://physics.example.com\"\n"
             "documentation = \"https://docs.example.com\"\n"
             "keywords = [\"physics\", \"2d\", \"game-dev\"]\nfb = \">=0.1\"\n");
    CHECK(shown.diagnostics.empty());
    INFO((shown.diagnostics.empty() ? std::string() : shown.diagnostics.front()));
    const fb::manifest_t manifest = shown.manifest.value_or(fb::manifest_t{});
    CHECK(manifest.version == "1.0.0-beta.2");
    CHECK(manifest.description == "A 2D physics engine");
    CHECK(manifest.license == "MIT OR (Apache-2.0 WITH LLVM-exception)");
    CHECK(manifest.license_file == "legal/LICENSE-MIT");
    CHECK(manifest.readme == "docs/README.md");
    CHECK(manifest.repository == "https://github.com/me/physics");
    CHECK(manifest.homepage == "https://physics.example.com");
    CHECK(manifest.documentation == "https://docs.example.com");
    CHECK(manifest.keywords == std::vector<std::string>{ "physics", "2d", "game-dev" });
    CHECK(manifest.fb.value_or(fb::version_range_t{}).text == ">=0.1");

    const std::string_view project = "[project]\nname = \"physics\"\nversion = \"1.0.0\"\n";
    CHECK(read(std::format("{}license = \"MIT OR\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"MIT OR\": a license is an SPDX expression, like \"MIT\" or "
                         "\"MIT OR Apache-2.0\", not \"MIT OR\"" });
    CHECK(read(std::format("{}readme = \"../README.md\"\n", project)).diagnostics.size() == 1);
    CHECK(read(std::format("{}homepage = \"http://x.com\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"http://x.com\": 'homepage' is an https:// URL, not "
                         "\"http://x.com\"" });
    CHECK(read(std::format("{}keywords = [\"a\", \"b\", \"c\", \"d\", \"e\", \"f\"]\n", project))
              .diagnostics.front()
              .contains("at most 5 keywords"));
    CHECK(read(std::format("{}keywords = [\"Physics\"]\n", project))
              .diagnostics.front()
              .contains("a keyword is lowercase letters"));
    CHECK(read(std::format("{}fb = \"x\"\n", project))
              .diagnostics.front()
              .contains("isn't a version"));
}

TEST_CASE("[project] icon names the executable's icon, a file in the package's folder",
          "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t game = read(std::format("{}icon = 'art\\game.ico'\n", project));
    CHECK(game.diagnostics.empty());
    CHECK(game.manifest.value_or(fb::manifest_t{}).icon == "art/game.ico");
    CHECK_FALSE(read(project).manifest.value_or(fb::manifest_t{}).icon);

    CHECK(read(std::format("{}icon = \"../game.ico\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"../game.ico\": 'icon' is an .ico file in the package's folder, "
                         "like \"icon.ico\" or \"art/icon.ico\", not \"../game.ico\"" });
    CHECK(read(std::format("{}icon = true\n", project)).diagnostics.size() == 1);
    CHECK(read(std::format("{}type = \"library\"\nicon = \"game.ico\"\n", project)).diagnostics ==
          diagnostics_t{ "error: \"game.ico\": a library has no icon; the programs that use it "
                         "have theirs" });
}

TEST_CASE("a license is an SPDX expression", "[manifest]") {
    const std::vector<std::string_view> licenses{
        "MIT",
        "Apache-2.0",
        "MIT OR Apache-2.0",
        "GPL-2.0+",
        "(MIT AND BSD-2-Clause) OR Zlib",
        "Apache-2.0 WITH LLVM-exception",
        "LicenseRef-Mine",
        "DocumentRef-x:LicenseRef-y",
        "((MIT))",
    };
    for (const std::string_view license : licenses) {
        INFO(license);
        CHECK_FALSE(fb::license_error(license));
    }

    const std::vector<std::string_view> wrong{
        "",         "MIT OR",         "OR MIT", "MIT Apache-2.0", "(MIT", "MIT)",
        "MIT WITH", "MIT/Apache-2.0", "AND",    "MIT WITH (X)",   "()",
    };
    for (const std::string_view license : wrong) {
        INFO(license);
        CHECK(fb::license_error(license));
    }
}

TEST_CASE("a dependency's link says whether it's in the executable or beside it", "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t linked =
        read(std::format("{}[dependencies]\nphysics = {{ path = \"../physics\" }}\n"
                         "engine = {{ path = \"../engine\", link = \"beside\" }}\n"
                         "math = {{ path = \"../math\", link = \"embed\" }}\n",
                         project));
    CHECK(linked.diagnostics.empty());
    const fb::manifest_t manifest = linked.manifest.value_or(fb::manifest_t{});
    REQUIRE(manifest.dependencies.size() == 3);
    CHECK_FALSE(manifest.dependencies[0].beside);
    CHECK_FALSE(manifest.dependencies[0].link_span);
    CHECK(manifest.dependencies[1].beside);
    CHECK(manifest.dependencies[1].link_span);
    CHECK_FALSE(manifest.dependencies[2].beside);
    CHECK(manifest.dependencies[2].link_span);

    CHECK(read(std::format("{}[dependencies]\nengine = {{ path = \"../engine\", link = "
                           "\"dynamic\" }}\n",
                           project))
              .diagnostics ==
          diagnostics_t{ "error: \"dynamic\": a dependency's link is \"embed\", into the "
                         "executable, or \"beside\", a file of its own beside it, not "
                         "\"dynamic\"" });
    CHECK(read(std::format("{}[dependencies]\nengine = {{ path = \"../engine\", link = true }}\n",
                           project))
              .diagnostics == diagnostics_t{ "error: true: 'link' is text, like \"beside\"" });
}

TEST_CASE("[native] names static archives, system libraries, and dynamic libraries", "[manifest]") {
    const std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    const read_t game = read(std::format("{}[native]\n"
                                         "joltc = \"libs/joltc\"\n"
                                         "sdl = {{ static = \"vendor/SDL3\", notes = 1 }}\n"
                                         "m = {{ system = \"m\" }}\n"
                                         "engine = {{ dynamic = 'native\\{{target}}\\engine' }}\n"
                                         "per = \"libs/{{target}}/{{target}}x\"\n",
                                         project));
    CHECK(game.diagnostics ==
          diagnostics_t{ "warning: notes: a native library doesn't use 'notes'" });
    REQUIRE(game.manifest);
    const std::vector<fb::native_t> natives = game.manifest.value_or(fb::manifest_t{}).natives;
    REQUIRE(natives.size() == 5);
    // A dynamic library's path takes '\' as '/', and {target} stays for the build to fill.
    CHECK(natives[3].name == "engine");
    CHECK(natives[3].kind == fb::native_kind_t::DYNAMIC);
    CHECK(natives[3].path == "native/{target}/engine");
    CHECK(natives[4].path == "libs/{target}/{target}x");
    CHECK(natives[0].name == "joltc");
    CHECK(natives[0].kind == fb::native_kind_t::STATIC);
    CHECK(natives[0].path == "libs/joltc");
    CHECK(natives[1].name == "sdl");
    CHECK(natives[1].path == "vendor/SDL3");
    CHECK(natives[2].name == "m");
    CHECK(natives[2].kind == fb::native_kind_t::SYSTEM);
    CHECK(natives[2].path == "m");

    const auto errors = [&](const std::string_view natives_text) {
        return read(std::format("{}[native]\n{}", project, natives_text)).diagnostics;
    };
    CHECK(errors("x = { static = \"libs/x\", system = \"x\" }\n") ==
          diagnostics_t{ "error: system: a native library is static or system, not both" });
    CHECK(errors("x = { dynamic = \"x\", static = \"x\" }\n") ==
          diagnostics_t{ "error: static: a native library is dynamic or static, not both" });
    CHECK(errors("x = { dynamic = 5 }\n") ==
          diagnostics_t{ "error: 5: 'dynamic' is text, like \"native/{target}/x\"" });
    // {target} is the only {...} a path takes, in a static or dynamic library's.
    const std::string braces = "a native library's path takes {target} for the build's target, "
                               "as in \"native/{target}/x\", and no other {...}";
    CHECK(errors("x = { dynamic = \"native/{os}/x\" }\ny = \"libs/{target\"\n"
                 "z = \"libs/target}\"\n") ==
          diagnostics_t{
              "error: \"native/{os}/x\": " + braces,
              "error: \"libs/{target\": " + braces.substr(0, braces.find("\"native")) +
                  "\"native/{target}/y\", and no other {...}",
              "error: \"libs/target}\": " + braces.substr(0, braces.find("\"native")) +
                  "\"native/{target}/z\", and no other {...}",
          });
    const std::string like = R"(a native library is like x = "libs/x" for a static archive, )"
                             R"(x = { system = "x" }, or x = { dynamic = "native/{target}/x" })";
    CHECK(errors("x = 5\n") == diagnostics_t{ "error: 5: " + like });
    CHECK(errors("x = {}\n") == diagnostics_t{ "error: {}: " + like });
    CHECK(errors("\"my lib\" = \"libs/x\"\n") ==
          diagnostics_t{ "error: \"my lib\": a native library's name is letters, digits, and "
                         "'_', '-', '.', or '+', not starting with '-', like joltc, not \"my "
                         "lib\"" });
    CHECK(errors("x = { system = \"-static\" }\ny = { system = \"a b\" }\nz = \"\"\n") ==
          diagnostics_t{
              "error: \"-static\": a system library is the name the linker takes, like system = "
              "\"m\" for -lm, not \"-static\"",
              "error: \"a b\": a system library is the name the linker takes, like system = "
              "\"m\" for -lm, not \"a b\"",
              "error: \"\": a native library's path or name can't be empty",
          });
    CHECK(errors("x = { static = 5 }\n") ==
          diagnostics_t{ "error: 5: 'static' is text, like \"libs/x\"" });
    CHECK(read(std::format("native = 5\n{}", project)).diagnostics ==
          diagnostics_t{ "error: native: 'native' is a table, [native], of C libraries by name" });
}

TEST_CASE("a project.toml's paths take '\\' as '/', as an Import's path does", "[manifest]") {
    // So a project.toml written on Windows means the same on Linux and macOS.
    const read_t game = read("[project]\n"
                             "name = \"game\"\n"
                             "version = \"0.1.0\"\n"
                             "main = 'src\\main.fb'\n"
                             "\n"
                             "[dependencies]\n"
                             "physics = { path = '..\\physics' }\n"
                             "\n"
                             "[native]\n"
                             "joltc = 'libs\\joltc'\n"
                             "sdl = { static = 'vendor\\SDL3' }\n");
    CHECK(game.diagnostics.empty());
    REQUIRE(game.manifest);
    const fb::manifest_t manifest = game.manifest.value_or(fb::manifest_t{});
    CHECK(manifest.main == "src/main.fb");
    REQUIRE(manifest.dependencies.size() == 1);
    CHECK(manifest.dependencies[0].path == "../physics");
    REQUIRE(manifest.natives.size() == 2);
    CHECK(manifest.natives[0].path == "libs/joltc");
    CHECK(manifest.natives[1].path == "vendor/SDL3");
}

TEST_CASE("[format] gives fb fmt's line width", "[manifest]") {
    constexpr std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    CHECK_FALSE(read(project).manifest.value_or(fb::manifest_t{}).format_width);
    const read_t wide = read(std::format("{}[format]\nwidth = 120\n", project));
    CHECK(wide.diagnostics.empty());
    CHECK(wide.manifest.value_or(fb::manifest_t{}).format_width == 120U);

    for (const std::string_view width : { "39", "1001", "\"100\"", "100.5" }) {
        INFO(width);
        const read_t bad = read(std::format("{}[format]\nwidth = {}\n", project, width));
        CHECK_FALSE(bad.manifest);
        CHECK(bad.diagnostics ==
              diagnostics_t{ std::format("error: {}: [format]'s width is a whole number of "
                                         "columns from 40 to 1000, like 100",
                                         width) });
    }

    CHECK(read(std::format("{}[format]\nindent = 2\n", project)).diagnostics ==
          diagnostics_t{ "warning: indent: [format] doesn't use 'indent'" });
    CHECK(read(std::format("format = 5\n{}", project)).diagnostics ==
          diagnostics_t{ "error: format: 'format' is a table, [format], with the line width" });
}

TEST_CASE("[lints] gives each lint it names its level", "[manifest]") {
    constexpr std::string_view project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    CHECK(read(project).manifest.value_or(fb::manifest_t{}).lints == fb::lints_t{});
    const read_t set = read(std::format(
        "{}[lints]\nunused_local = \"off\"\nshadowed = \"error\"\ndeprecated = \"warning\"\n",
        project));
    CHECK(set.diagnostics.empty());
    const fb::lints_t lints = set.manifest.value_or(fb::manifest_t{}).lints;
    CHECK(lints.level(fb::lint_t::UNUSED_LOCAL) == fb::lint_level_t::OFF);
    CHECK(lints.level(fb::lint_t::SHADOWED) == fb::lint_level_t::ERROR);
    CHECK(lints.level(fb::lint_t::DEPRECATED) == fb::lint_level_t::WARNING);
    CHECK(lints.level(fb::lint_t::UNREACHABLE) == fb::lint_level_t::WARNING);
    CHECK(lints.inspect);

    const read_t bad = read(std::format("{}[lints]\nunused_local = \"deny\"\n", project));
    CHECK_FALSE(bad.manifest);
    CHECK(bad.diagnostics ==
          diagnostics_t{ "error: \"deny\": [lints]'s unused_local is \"off\", \"warning\", or "
                         "\"error\"" });
    CHECK(read(std::format("{}[lints]\nunused = \"off\"\n", project)).diagnostics ==
          diagnostics_t{ "warning: unused: there's no lint 'unused'" });
    CHECK(read(std::format("lints = 5\n{}", project)).diagnostics ==
          diagnostics_t{ "error: lints: 'lints' is a table, [lints], with a level for each lint it "
                         "names, like unused_local = \"off\"" });
}

TEST_CASE("text in a project.toml that isn't UTF-8 is reported at its first bad byte",
          "[manifest]") {
    CHECK(read("[project]\nname = \"ab\xff\xfe\"\n").diagnostics ==
          diagnostics_t{ "error: \xff: project.toml isn't valid TOML: Encountered invalid utf-8 "
                         "sequence" });
}

// The LSP completes and explains these, so each is one read_manifest() reads, as its example
// shows, and so is each value of those that have few.
TEST_CASE("project.toml's keys are those read_manifest reads", "[manifest]") {
    const std::string project = "[project]\nname = \"game\"\nversion = \"0.1.0\"\n";
    for (const fb::manifest_key_t& key : fb::manifest_keys()) {
        INFO(std::format("[{}] {}", key.table, key.key));
        CHECK_FALSE(key.description.empty());
        CHECK_FALSE(key.description.ends_with('.'));
        CHECK(std::ranges::contains(fb::manifest_tables(), key.table, &fb::manifest_table_t::name));
        std::vector<std::string> examples{ std::string(key.example) };
        for (const std::string_view value : key.values) {
            examples.push_back(std::format("\"{}\"", value));
        }

        for (const std::string& example : examples) {
            std::string text = project;
            const std::string line = std::format("{} = {}", key.key, example);
            if (key.table == "project") {
                text =
                    key.key == "name" || key.key == "version"
                        ? std::format("[project]\n{}\n{}\n", line,
                                      key.key == "name" ? "version = \"0.1.0\"" : "name = \"game\"")
                        : project + line + "\n";
            } else if (key.table == "build" && key.key == "package") {
                text += "\n[dependencies]\ntools = { path = \"tools\" }\n\n[build]\nprogram = "
                        "\"gen.fb\"\n" +
                        line + "\n";
            } else if (key.table == "dependencies") {
                text += std::format(
                    "\n[registries]\ncompany = {{ index = \"https://x.example/\" }}\n\n"
                    "[dependencies]\nphysics = {{ {}{} }}\n",
                    key.key == "version" || key.key == "path" ? "" : "version = \"1.2\", ", line);
            } else if (key.table == "native") {
                text += std::format("\n[native]\nx = {{ {} }}\n", line);
            } else if (key.table == "registries") {
                text += std::format("\n[registries]\ncompany = {{ {} }}\n", line);
            } else {
                text += std::format("\n[{}]\n{}\n", key.table, line);
            }

            INFO(text);
            const read_t read_back = read(text);
            CHECK(read_back.manifest);
            CHECK(read_back.diagnostics.empty());
        }
    }

    // Each table is one it reads, and doesn't warn of.
    for (const fb::manifest_table_t& table : fb::manifest_tables()) {
        INFO(table.name);
        CHECK_FALSE(table.description.empty());
        if (table.name != "project" && table.name != "build") {
            CHECK(read(project + std::format("\n[{}]\n", table.name)).diagnostics.empty());
        }
    }
}
