#include "fb/codegen.hpp"
#include "fb/driver.hpp"
#include "fb/lower.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <ios>
#include <iterator>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

// What codegen makes of a program's MIR: the LLVM IR, its debug info, and what a release build's
// optimizer does to it.

namespace {

/// The LLVM IR of `text`, with the standard library, in a build of `mode` for `triple`.
std::string ir_of(const std::string_view text, const fb::build_mode_t mode,
                  const std::string_view triple) {
    const fb::compilation_t compilation =
        fb::compile("main.fb", std::string(text),
                    fb::standard_library().value_or(std::vector<fb::library_file_t>{}), mode);
    INFO(text);
    REQUIRE_FALSE(compilation.diagnostics.has_errors());
    const fb::mir_module_t module = fb::lower(compilation.ast, compilation.analysis);
    return fb::emit_ir(module, compilation.sources, compilation.file,
                       { .mode = mode, .target_triple = std::string(triple) })
        .value_or("");
}

/// How many calls to `callee` the IR's functions make whose names start with `function`.
std::size_t calls_in(const std::string_view ir, const std::string_view function,
                     const std::string_view callee) {
    const std::string defined = std::format("@\"{}", function);
    const std::string called = std::format("@{}(", callee);
    std::size_t count = 0;
    for (std::size_t at = ir.find("\ndefine "); at != std::string_view::npos;
         at = ir.find("\ndefine ", at + 1)) {
        const std::size_t body = ir.find('\n', at + 1);
        const std::size_t end = ir.find("\n}\n", at);
        if (body == std::string_view::npos || end == std::string_view::npos ||
            !ir.substr(at, body - at).contains(defined)) {
            continue;
        }

        const std::string_view code = ir.substr(body, end - body);
        for (std::size_t found = code.find(called); found != std::string_view::npos;
             found = code.find(called, found + 1)) {
            ++count;
        }
    }

    return count;
}

/// How many calls through a pointer, a Func's or an Interface's, the bodies of the functions whose
/// names start with `prefix` make: those whose callee is a register, `call i1 %7(`, not a name.
std::size_t indirect_calls_in(const std::string_view ir, const std::string_view prefix) {
    const std::string defined = std::format("@\"{}", prefix);
    std::size_t count = 0;
    for (std::size_t at = ir.find("\ndefine "); at != std::string_view::npos;
         at = ir.find("\ndefine ", at + 1)) {
        const std::size_t body = ir.find('\n', at + 1);
        const std::size_t end = ir.find("\n}\n", at);
        if (body == std::string_view::npos || end == std::string_view::npos ||
            !ir.substr(at, body - at).contains(defined)) {
            continue;
        }

        // An indirect call's callee is a value, "%5(", ahead of any "@": a return type like
        // %"fb.(Int32, Int32)" isn't one.
        const std::string_view code = ir.substr(body, end - body);
        for (std::size_t found = code.find("call "); found != std::string_view::npos;
             found = code.find("call ", found + 1)) {
            const std::string_view line = code.substr(found, code.find('\n', found) - found);
            const std::string_view callee = line.substr(0, line.find('@'));
            for (std::size_t value = callee.find('%'); value != std::string_view::npos;
                 value = callee.find('%', value + 1)) {
                std::size_t digits = value + 1;
                while (digits < callee.size() &&
                       std::isdigit(static_cast<unsigned char>(callee[digits])) != 0) {
                    ++digits;
                }

                if (digits > value + 1 && digits < callee.size() && callee[digits] == '(') {
                    ++count;
                    break;
                }
            }
        }
    }

    return count;
}

/// A little-endian number at `at` in `bytes`, or 0 past their end.
std::uint64_t number_at(const std::string& bytes, const std::uint64_t at, const std::size_t size) {
    if (at > bytes.size() || bytes.size() - at < size) {
        return 0;
    }

    std::uint64_t value = 0;
    for (std::size_t i = size; i-- > 0;) {
        value = (value << 8U) | static_cast<unsigned char>(bytes[at + i]);
    }

    return value;
}

/// A Mach-O relocation's type, and whether it names a symbol rather than a section.
struct relocation_t {
    std::uint32_t type = 0;
    bool external = false;
};

/// The relocations of a 64-bit Mach-O object's __fb_trace section.
std::vector<relocation_t> trace_relocations(const std::string& bytes) {
    std::vector<relocation_t> relocations;
    if (number_at(bytes, 0, 4) != 0xFEEDFACF) {
        return relocations;
    }

    // Each LC_SEGMENT_64 (0x19) has its sections after its 72 bytes, 80 bytes each, named in
    // their first 16 and with their relocations' place and count 56 bytes in.
    std::uint64_t command = 32;
    for (std::uint64_t i = 0; i < number_at(bytes, 16, 4); ++i) {
        const std::uint64_t size = number_at(bytes, command + 4, 4);
        if (size == 0) {
            break;
        }

        if (number_at(bytes, command, 4) == 0x19) {
            for (std::uint64_t j = 0; j < number_at(bytes, command + 64, 4); ++j) {
                const std::uint64_t section = command + 72 + (j * 80);
                if (bytes.compare(section, 10, "__fb_trace") != 0) {
                    continue;
                }

                // Each is 8 bytes: an address, then a symbol's or section's number in the low
                // 24 bits, the extern bit at 27, and the type in the top 4.
                const std::uint64_t first = number_at(bytes, section + 56, 4);
                for (std::uint64_t k = 0; k < number_at(bytes, section + 60, 4); ++k) {
                    const std::uint64_t info = number_at(bytes, first + (k * 8) + 4, 4);
                    relocations.push_back({
                        .type = static_cast<std::uint32_t>(info >> 28U),
                        .external = ((info >> 27U) & 1U) != 0,
                    });
                }
            }
        }

        command += size;
    }

    return relocations;
}

} // namespace

TEST_CASE("a build leaves out the code only tests reach, which a test build has", "[codegen]") {
    const std::string_view text = "Import std.test\n"
                                  "Function OnlyTested(): Int => 41\n"
                                  "Function Used(): Int => 1\n"
                                  "Local n = Used()\n"
                                  "@Test Function Checks()\n"
                                  "    Expect(OnlyTested() + Used() == 42)\n"
                                  "End Function\n";
    for (const fb::build_mode_t mode : { fb::build_mode_t::DEBUG, fb::build_mode_t::RELEASE }) {
        const fb::compilation_t compilation =
            fb::compile("main.fb", std::string(text),
                        fb::standard_library().value_or(std::vector<fb::library_file_t>{}), mode);
        REQUIRE_FALSE(compilation.diagnostics.has_errors());
        const std::string built =
            fb::emit_ir(fb::lower(compilation.ast, compilation.analysis), compilation.sources,
                        compilation.file, { .mode = mode })
                .value_or("");
        REQUIRE_FALSE(built.empty());
        CHECK_FALSE(built.contains("OnlyTested"));
        CHECK_FALSE(built.contains("Checks"));
        CHECK_FALSE(built.contains("fb_test_"));

        // Debug builds keep what main calls, and release builds inline it.
        const std::string tested =
            fb::emit_ir(fb::lower_tests(compilation.ast, compilation.analysis,
                                        fb::package_tests(compilation)),
                        compilation.sources, compilation.file, { .mode = mode })
                .value_or("");
        REQUIRE_FALSE(tested.empty());
        CHECK(tested.contains("fb_test_run"));
        if (mode == fb::build_mode_t::DEBUG) {
            CHECK(tested.contains("OnlyTested"));
        }
    }
}

TEST_CASE("release builds turn a Vec4's and a Mat4's Operators into SIMD instructions",
          "[codegen]") {
    // Where the results go to memory, in a loop or not.
    const std::string_view looped = "Import std.core\n"
                                    "Import std.math\n"
                                    "Function AddAll(a: Vec4[], b: Vec4[], out: Vec4[])\n"
                                    "    For i = 0 Until a.Count\n"
                                    "        out[i] = a[i] + b[i]\n"
                                    "    End For\n"
                                    "End Function\n"
                                    "Function MultiplyAll(a: Mat4[], b: Mat4[], out: Mat4[])\n"
                                    "    For i = 0 Until a.Count\n"
                                    "        out[i] = a[i] * b[i]\n"
                                    "    End For\n"
                                    "End Function\n"
                                    "Local vectors = [Vec4(1, 2, 3, 4)]\n"
                                    "AddAll(vectors, vectors, vectors)\n"
                                    "Local matrices = [Mat4.Identity]\n"
                                    "MultiplyAll(matrices, matrices, matrices)\n";
    const std::string_view once = "Import std.core\n"
                                  "Import std.math\n"
                                  "Class Body\n"
                                  "    Field Position: Vec4\n"
                                  "    Field Velocity: Vec4\n"
                                  "    Field Spin: Mat4\n"
                                  "End Class\n"
                                  "Function Step(body: Body, time: Float)\n"
                                  "    body.Position = body.Position + body.Velocity * time\n"
                                  "    body.Spin = body.Spin * body.Spin\n"
                                  "End Function\n"
                                  "Local body = Body()\n"
                                  "body.Spin = Mat4.Identity\n"
                                  "Step(body, 0.5)\n";
    for (const std::string_view program : { looped, once }) {
        for (const std::string_view triple :
             { "x86_64-unknown-linux-gnu", "aarch64-apple-darwin" }) {
            INFO(triple);
            const std::string release = ir_of(program, fb::build_mode_t::RELEASE, triple);
            REQUIRE_FALSE(release.empty());
            CHECK(release.contains("fadd <4 x float>"));
            CHECK(release.contains("fmul <4 x float>"));
            // A debug build leaves its code as written.
            CHECK_FALSE(ir_of(program, fb::build_mode_t::DEBUG, triple).contains("<4 x float>"));
        }
    }
}

TEST_CASE("a release build calls the C library's inexact math, as a debug build does",
          "[codegen]") {
    // The optimizer would work Asin out itself, knowing its argument, or fold llvm.pow, and get
    // a last bit other than the C library's, which a debug build calls.
    const std::string_view program = "Import std.core\n"
                                     "Import std.math\n"
                                     "Local a: Float32 = -0.8566517\n"
                                     "Print(Asin(a), Sin(a) + Cos(a))\n"
                                     "Local g: Float32 = 1.1\n"
                                     "Print(g ** 2, g ** (2.5 As Float32))\n";
    for (const std::string_view triple :
         { "x86_64-w64-windows-gnu", "x86_64-unknown-linux-gnu", "aarch64-apple-darwin" }) {
        INFO(triple);
        const std::string release = ir_of(program, fb::build_mode_t::RELEASE, triple);
        REQUIRE_FALSE(release.empty());
        INFO(release);
        CHECK(release.contains("@asinf("));
        CHECK(release.contains("@sinf("));
        CHECK(release.contains("@cosf("));
        CHECK_FALSE(release.contains("sincos"));
        CHECK(release.contains("@powf("));
        CHECK_FALSE(release.contains("llvm.pow"));
        // x ** 2 is x * x in both builds, which is exact.
        CHECK_FALSE(ir_of(program, fb::build_mode_t::DEBUG, triple).contains("llvm.pow"));
    }
}

TEST_CASE("on Apple's targets a function keeps a frame pointer, as their ABI has", "[codegen]") {
    const std::string_view program = "Import std.core\n"
                                     "Function Twice(n: Int): Int => n * 2\n"
                                     "Print(\"{Twice(2)}\")\n";
    for (const fb::build_mode_t mode : { fb::build_mode_t::DEBUG, fb::build_mode_t::RELEASE }) {
        for (const auto& [triple, framed] : std::initializer_list<std::pair<std::string, bool>>{
                 { "arm64-apple-macosx13.0.0", true },
                 { "x86_64-apple-macosx13.0.0", true },
                 { "aarch64-unknown-linux-gnu", false },
                 { "x86_64-w64-windows-gnu", false },
             }) {
            INFO(triple);
            const std::string ir = ir_of(program, mode, triple);
            REQUIRE_FALSE(ir.empty());
            CHECK(ir.contains("\"frame-pointer\"=\"non-leaf\"") == framed);
        }
    }
}

TEST_CASE("debug builds describe functions, lines, variables, and types, and release builds lines",
          "[codegen]") {
    const std::string_view program =
        "Import std.core\n"
        "Struct Point\n"
        "    Field X: Int32\n"
        "    Field Y: Int32\n"
        "End Struct\n"
        "Class Node\n"
        "    Field Value: String\n"
        "    Field Next: Node?\n"
        "End Class\n"
        "Enum Color\n"
        "    RED, GREEN\n"
        "End Enum\n"
        "Function Sum(values: Int32[], start: Point, ByRef total: Int): Int\n"
        "    Local color = Color.GREEN\n"
        "    Local maybe: Int32? = 3\n"
        "    total += values[0] + start.X\n"
        "    Return total\n"
        "End Function\n"
        "Local node = Node()\n"
        "node.Value = \"a\"\n"
        "Local total = 0\n"
        "Print(\"{Sum([1, 2], Point(), ByRef total)}\")\n";
    for (const std::string_view triple :
         { "x86_64-unknown-linux-gnu", "aarch64-apple-darwin", "x86_64-w64-windows-gnu" }) {
        INFO(triple);
        const std::string debug = ir_of(program, fb::build_mode_t::DEBUG, triple);
        REQUIRE_FALSE(debug.empty());
        CHECK(debug.contains("!\"Dwarf Version\", i32 4}"));
        CHECK(debug.contains("!\"CodeView\", i32 1}") ==
              std::string_view(triple).contains("windows"));
        // A compile unit for each file a function is in, std's too.
        CHECK(debug.contains("!DIFile(filename: \"main.fb\""));
        CHECK(debug.contains("!DIFile(filename: \"std/core/print.fb\""));
        CHECK(debug.contains("emissionKind: FullDebug"));
        // Functions by their names, at their lines, and their code's lines.
        CHECK(debug.contains("!DISubprogram(name: \"Sum\", scope: "));
        CHECK(debug.contains("line: 13, type: "));
        CHECK(debug.contains("!DISubprogram(name: \"top-level code\""));
        CHECK(debug.contains("!DILocation(line: 16, column: "));
        // Parameters and Locals, and their types.
        CHECK(debug.contains("!DILocalVariable(name: \"values\", arg: 1"));
        CHECK(debug.contains("!DILocalVariable(name: \"total\", arg: 3"));
        CHECK(debug.contains("!DILocalVariable(name: \"color\""));
        CHECK(debug.contains("!DILocalVariable(name: \"node\""));
        CHECK(debug.contains("DW_TAG_structure_type, name: \"Point\""));
        CHECK(debug.contains("DW_TAG_enumeration_type, name: \"Color\""));
        CHECK(debug.contains("!DIEnumerator(name: \"GREEN\", value: 1"));
        CHECK(debug.contains("DW_TAG_typedef, name: \"Node\""));
        CHECK(debug.contains("DW_TAG_structure_type, name: \"fb.main.Node\""));
        CHECK(debug.contains("DW_TAG_structure_type, name: \"Node?\""));
        CHECK(debug.contains("DW_TAG_typedef, name: \"Int32[]\""));
        CHECK(debug.contains("DW_TAG_typedef, name: \"String\""));
        CHECK(debug.contains("DW_TAG_structure_type, name: \"Int32?\""));
        CHECK(debug.contains("!DIDerivedType(tag: DW_TAG_member, name: \"HasValue\""));
        // A ByRef parameter's variable is where its slot says the caller's is.
        CHECK(debug.contains("!DIExpression(DW_OP_deref)"));

        const std::string release = ir_of(program, fb::build_mode_t::RELEASE, triple);
        REQUIRE_FALSE(release.empty());
        CHECK(release.contains("emissionKind: LineTablesOnly"));
        CHECK(release.contains("!DISubprogram(name: \"Sum\""));
        CHECK_FALSE(release.contains("!DILocalVariable("));
    }
}

TEST_CASE("each target's object files have the stack trace table's markers", "[codegen]") {
    // The markers are inline assembly, in each object format's section: what this machine can't
    // link and run, it still assembles.
    const std::string_view program = "Import std.core\n"
                                     "Function Check(n: Int)\n"
                                     "    Assert(n > 0)\n"
                                     "End Function\n"
                                     "Check(1)\n";
    const fb::compilation_t compilation =
        fb::compile("main.fb", std::string(program),
                    fb::standard_library().value_or(std::vector<fb::library_file_t>{}));
    REQUIRE_FALSE(compilation.diagnostics.has_errors());
    const fb::mir_module_t module = fb::lower(compilation.ast, compilation.analysis);
    const std::filesystem::path folder = std::filesystem::path(FB_TEST_OUTPUT) / "trace_objects";
    std::filesystem::create_directories(folder);
    // The table is added as the binary loads, by a function in the section the C runtime runs:
    // on ELF .init_array, as lld keeps a .ctors apart, and nothing runs it.
    for (const auto& [triple, section, runs] :
         std::initializer_list<std::tuple<std::string, std::string, std::string>>{
             { "x86_64-unknown-linux-gnu", "fb_trace", ".init_array" },
             { "aarch64-unknown-linux-gnu", "fb_trace", ".init_array" },
             { "arm64-apple-macosx13.0.0", "__fb_trace", "__mod_init_func" },
             { "x86_64-apple-macosx13.0.0", "__fb_trace", "__mod_init_func" },
             { "x86_64-w64-windows-gnu", ".fbtrace$m", ".ctors" },
         }) {
        for (const fb::build_mode_t mode : { fb::build_mode_t::DEBUG, fb::build_mode_t::RELEASE }) {
            INFO(triple);
            const std::filesystem::path object = folder / std::format("{}.o", triple);
            const std::expected<void, std::string> made =
                fb::emit_object(module, compilation.sources, compilation.file,
                                { .mode = mode, .target_triple = triple }, object);
            INFO((made ? std::string() : made.error()));
            REQUIRE(made);
            std::ifstream file(object, std::ios::binary);
            const std::string bytes{ std::istreambuf_iterator<char>(file),
                                     std::istreambuf_iterator<char>() };
            CHECK(bytes.contains(section));
            CHECK(bytes.contains(runs));
            if (runs == ".init_array") {
                CHECK_FALSE(bytes.contains(".ctors"));
            }

            // Apple's x86-64 linkers take a difference's subtrahend only by its symbol.
            if (triple.contains("apple")) {
                const std::vector<relocation_t> relocations = trace_relocations(bytes);
                const std::uint32_t subtractor = triple.starts_with("x86_64") ? 5 : 1;
                CHECK(std::ranges::count(relocations, subtractor, &relocation_t::type) > 0);
                for (const relocation_t& relocation : relocations) {
                    CHECK((relocation.type != subtractor || relocation.external));
                }
            }
        }
    }
}

TEST_CASE("an array's Resize and slices are one call to the runtime, not one for each element",
          "[codegen]") {
    const std::string_view program = "Import std.core\n"
                                     "Import std.collections\n"
                                     "Local bytes: UInt8[] = []\n"
                                     "bytes.Resize(1000000, 0)\n"
                                     "bytes.Resize(10, 1)\n"
                                     "Local words: String[] = []\n"
                                     "words.Resize(3, \"a\")\n"
                                     "Print(bytes[2..5], words[1..3])\n";
    for (const fb::build_mode_t mode : { fb::build_mode_t::DEBUG, fb::build_mode_t::RELEASE }) {
        const std::string ir = ir_of(program, mode, "x86_64-w64-windows-gnu");
        REQUIRE_FALSE(ir.empty());
        INFO(ir);
        CHECK(ir.contains("call i64 @fb_array_resize("));
        CHECK(ir.contains("call ptr @fb_array_slice("));
        CHECK_FALSE(ir.contains("call ptr @fb_array_push("));
        CHECK_FALSE(ir.contains("call void @fb_array_remove("));
    }
}

TEST_CASE("an array's Join copies its parts into the String once, not in pairs", "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.collections\n"
                                 "Print([1, 2, 3].Join(\", \"))\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    CHECK(calls_in(ir, "fb.std.collections.array.Joined(", "fb_text_join") == 1);
    CHECK(calls_in(ir, "fb.std.collections.array.Joined(", "fb_string_concat") == 0);
    CHECK(calls_in(ir, "fb.std.collections.array.Int32[].Join(", "fb_string_concat") == 0);
}

TEST_CASE("what a Buffer gives an array is copied at once, not added a value at a time",
          "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.ffi\n"
                                 "Import std.io\n"
                                 "Import std.text\n"
                                 "Local ints = Buffer<Int32>(4).ToArray()\n"
                                 "Local text = StringBuilder()\n"
                                 "Try\n"
                                 "    text.WriteText(\"x\")\n"
                                 "    Local all = ReadAll(MemoryStream([1, 2] As UInt8[]))\n"
                                 "    Local reader = BinaryReader(MemoryStream([1] As UInt8[]))\n"
                                 "    Local one = reader.ReadBytes(1)\n"
                                 "Catch e As IOError\n"
                                 "End Try\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    for (const std::string_view function : {
             "fb.std.ffi.buffer.Buffer<Int32>.ToArray(",
             "fb.std.ffi.buffer.Buffer<Int32>.AddTo(",
             "fb.std.io.streams.Add(",
             "fb.std.io.binary.BinaryReader.BytesOf(",
         }) {
        CAPTURE(function);
        CHECK(calls_in(ir, function, "fb_array_push") == 0);
    }

    CHECK(calls_in(ir, "fb.std.ffi.buffer.Buffer<Int32>.AddTo(", "fb_array_resize") == 1);
    // Only the bytes of a character it waits for the rest of are added one at a time.
    CHECK(calls_in(ir, "fb.std.text.builder.StringBuilder.Write(", "fb_array_push") == 1);
}

TEST_CASE("Base64 and hex are written and read by one call to the runtime each", "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.text\n"
                                 "Local bytes = [1, 2, 3] As UInt8[]\n"
                                 "Print(Base64.Decode(Base64.Encode(bytes)) ?? [])\n"
                                 "Print(Hex.Decode(Hex.Encode(bytes)) ?? [])\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    for (const auto& [function, runtime] : {
             std::pair{ "fb.std.text.encoding.Base64.Encode(", "fb_text_base64_encode" },
             std::pair{ "fb.std.text.encoding.Base64.Decode(", "fb_text_base64_decode" },
             std::pair{ "fb.std.text.encoding.Hex.Encode(", "fb_text_hex_encode" },
             std::pair{ "fb.std.text.encoding.Hex.Decode(", "fb_text_hex_decode" },
         }) {
        CAPTURE(function);
        CHECK(calls_in(ir, function, runtime) == 1);
        CHECK(calls_in(ir, function, "fb_array_push") == 0);
    }
}

TEST_CASE("a JsonWriter writes into one buffer of bytes, not a String for each part", "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.data\n"
                                 "Local writer = JsonWriter()\n"
                                 "writer.BeginObject()\n"
                                 "writer.Key(\"a\")\n"
                                 "writer.WriteInt(1)\n"
                                 "writer.Key(\"b\")\n"
                                 "writer.WriteString(\"x\")\n"
                                 "writer.EndObject()\n"
                                 "Print(writer.ToString())\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    CHECK(calls_in(ir, "fb.std.data.json.JsonWriter.WriteInt(", "fb_string_from_int") == 0);
    CHECK(calls_in(ir, "fb.std.data.json.JsonWriter.WriteInt(", "fb_json_append_int") == 1);
    CHECK(calls_in(ir, "fb.std.data.json.JsonWriter.WriteString(", "fb_json_append_quoted") == 1);
    CHECK(calls_in(ir, "fb.std.data.json.JsonWriter.Key(", "fb_json_append_quoted") == 1);
    CHECK(calls_in(ir, "fb.std.data.json.JsonWriter.ToString(", "fb_string_from_array") == 1);
}

TEST_CASE("MessagePack adds a number's bytes with one resize, and a str's and bin's at once",
          "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.data\n"
                                 "Local value = Value.Object()\n"
                                 "value[\"n\"] = Value(70000)\n"
                                 "value[\"b\"] = Value([1, 2] As UInt8[])\n"
                                 "Try\n"
                                 "    Print(MessagePack.Read(MessagePack.Write(value)))\n"
                                 "Catch e\n"
                                 "End Try\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    CHECK(calls_in(ir, "fb.std.data.msgpack.BigEndian(", "fb_array_push") == 0);
    CHECK(calls_in(ir, "fb.std.data.msgpack.BigEndian(", "fb_array_resize") == 1);
    CHECK(calls_in(ir, "fb.std.data.msgpack.Text(", "fb_text_append") == 1);
    // A bin's bytes are a slice of the data.
    CHECK(calls_in(ir, "fb.std.data.msgpack.Unpacking.Next(", "fb_array_push") == 0);
}

TEST_CASE("an array's Sort and SortUnstable compare by the type's own order, not through a Func",
          "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.collections\n"
                                 "Local numbers = [3, 1, 2]\n"
                                 "numbers.Sort()\n"
                                 "numbers.SortUnstable()\n"
                                 "Print(numbers)\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    CHECK(indirect_calls_in(ir, "fb.std.core.iterator.") == 0);
    CHECK(indirect_calls_in(ir, "fb.std.collections.array.") == 0);

    // A Func's order still calls it, for each two values.
    const std::string by_func = ir_of("Import std.core\n"
                                      "Import std.collections\n"
                                      "Local numbers = [3, 1, 2]\n"
                                      "numbers.SortUnstable(Function(a: Int, b: Int) => a > b)\n"
                                      "Print(numbers)\n",
                                      fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(by_func.empty());
    CHECK(indirect_calls_in(by_func, "fb.std.core.iterator.FuncOrder<Int32>.Before(") == 1);
}

TEST_CASE("a String's words are found by the runtime's scan, not a call for each character",
          "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.text\n"
                                 "Print(\" a b \".SplitWhitespace(), \" c \".Trim())\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    for (const std::string_view function :
         { "fb.std.text.string.String.Skipped(", "fb.std.text.string.String.Unskipped(" }) {
        CAPTURE(function);
        CHECK(calls_in(ir, function, "fb_text_skip_whitespace") == 1);
    }
}

TEST_CASE("a Private Method that nothing overrides is called as itself, not through the table",
          "[codegen]") {
    const std::string ir = ir_of("Import std.core\n"
                                 "Import std.collections\n"
                                 "Class Shape\n"
                                 "    Method Name(): String => \"shape\"\n"
                                 "    Method Sides(): Int => 0\n"
                                 "    Method Describe(): String => \"{Name()} {Sides()}\"\n"
                                 "End Class\n"
                                 "Class Square Extends Shape\n"
                                 "    Override Method Name(): String => \"square\"\n"
                                 "End Class\n"
                                 "Local map = Map<Int, Int>()\n"
                                 "map.Add(1, 2)\n"
                                 "Print(Square().Describe(), map[1], map.Contains(3))\n",
                                 fb::build_mode_t::DEBUG, "x86_64-w64-windows-gnu");
    REQUIRE_FALSE(ir.empty());
    // Name is overridden, so Describe calls it through the table; Sides isn't.
    CHECK(indirect_calls_in(ir, "fb.Shape.Describe(") == 1);
    for (const std::string_view method : { "IndexOf(", "Append(", "Grow(", "Add(" }) {
        CAPTURE(method);
        CHECK(indirect_calls_in(
                  ir, std::format("fb.std.collections.map.Map<Int32, Int32>.{}", method)) == 0);
    }

    // Its buckets grow with one resize, not an add for each.
    CHECK(calls_in(ir, "fb.std.collections.map.Map<Int32, Int32>.Grow(", "fb_array_push") == 0);
}
