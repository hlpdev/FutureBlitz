#include "fb/codegen.hpp"

#include "fb/build_config.hpp"
#include "fb/c_abi.hpp"
#include "fb/toolchain.hpp"
#include "fb/trace.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <llvm-c/Analysis.h>
#include <llvm-c/BitReader.h>
#include <llvm-c/BitWriter.h>
#include <llvm-c/Core.h>
#include <llvm-c/DebugInfo.h>
#include <llvm-c/Linker.h>
#include <llvm-c/Target.h>
#include <llvm-c/TargetMachine.h>
#include <llvm-c/Transforms/PassBuilder.h>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace fb {
namespace {

/// An id's position in the vector it indexes, like `mir_module_t::functions`.
template <typename Id>
std::size_t index(const Id id) {
    return std::to_underlying(id);
}

// Deleters that let std::unique_ptr own LLVM's objects.
struct context_deleter_t {
    void operator()(LLVMContextRef context) const {
        LLVMContextDispose(context);
    }
};

struct module_deleter_t {
    void operator()(LLVMModuleRef module) const {
        LLVMDisposeModule(module);
    }
};

struct builder_deleter_t {
    void operator()(LLVMBuilderRef builder) const {
        LLVMDisposeBuilder(builder);
    }
};

struct debug_builder_deleter_t {
    void operator()(LLVMDIBuilderRef builder) const {
        LLVMDisposeDIBuilder(builder);
    }
};

struct machine_deleter_t {
    void operator()(LLVMTargetMachineRef machine) const {
        LLVMDisposeTargetMachine(machine);
    }
};

/// Takes a message LLVM allocated, like an error, as a std::string.
std::string take_message(char* message) {
    std::string text = message != nullptr ? message : "";
    LLVMDisposeMessage(message);
    return text;
}

/// Keeps an error LLVM reports in the std::string `context` points at, rather than letting it end
/// the compiler.
void keep_error(LLVMDiagnosticInfoRef info, void* context) {
    if (LLVMGetDiagInfoSeverity(info) == LLVMDSError) {
        *static_cast<std::string*>(context) = take_message(LLVMGetDiagInfoDescription(info));
    }
}

/// A library beside the executable's code, parsed into `context`, or why it isn't bitcode that
/// this fb reads, naming where it's from.
std::expected<LLVMModuleRef, std::string> parse_beside(LLVMContextRef context,
                                                       const beside_binary_t& binary) {
    std::string reported;
    LLVMContextSetDiagnosticHandler(context, keep_error, &reported);
    LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(
        binary.code.data(), binary.code.size(), binary.file.c_str());
    LLVMModuleRef parsed = nullptr;
    const bool failed = LLVMParseBitcodeInContext2(context, buffer, &parsed) != 0;
    LLVMDisposeMemoryBuffer(buffer);
    LLVMContextSetDiagnosticHandler(context, nullptr, nullptr);
    if (failed) {
        return std::unexpected(std::format("{}'s code isn't LLVM bitcode that this fb reads{}",
                                           binary.source,
                                           reported.empty() ? std::string() : ": " + reported));
    }

    return parsed;
}

/// The canonical form of a triple: GCC's "x86_64-w64-mingw32" is "x86_64-w64-windows-gnu".
std::string normalize(const std::string& triple) {
    return take_message(LLVMNormalizeTargetTriple(triple.c_str()));
}

/// A function and its type, which LLVM needs for every call.
struct function_ref_t {
    LLVMTypeRef type = nullptr;
    LLVMValueRef value = nullptr;
};

/// How an Extern Function's call passes a Struct, or gets one back, by the target's C ABI.
struct c_struct_abi_t {
    c_passing_t passing;
    /// Where the Struct's pieces start in it, one per piece, for DIRECT.
    std::vector<std::uint64_t> offsets;
};

/// An Extern Function's C ABI, where it takes or gives a Struct by value. Each parameter's
/// Struct, by its index, and what the declaration's parameters start with: the result's memory
/// when it's MEMORY.
struct c_signature_t {
    std::vector<std::optional<c_struct_abi_t>> parameters;
    std::optional<c_struct_abi_t> result;
};

/// A C function's result and parameters, each by value but for those ByRef: an Extern
/// Function's, or a Callback's, which C calls or fb does.
struct c_shape_t {
    type_id_t result = type_id_t::NONE;
    std::vector<type_id_t> parameters;
    std::vector<bool> by_ref;
};

/// An argument of a call by the C ABI: its value, or its address when it's ByRef.
struct c_argument_t {
    LLVMValueRef value = nullptr;
    type_id_t type = type_id_t::NONE;
    bool by_ref = false;
};

/// A call's arguments by the C ABI, and the memory its Struct result comes back in, when it's
/// MEMORY.
struct c_arguments_t {
    std::vector<LLVMValueRef> values;
    LLVMValueRef result_memory = nullptr;
};

/// LLVM's targets, registered once per process: both of FutureBlitz's, so either's code can be
/// made on either.
void initialize_targets() {
    static std::once_flag initialized;
    std::call_once(initialized, [] {
        LLVMInitializeX86TargetInfo();
        LLVMInitializeX86Target();
        LLVMInitializeX86TargetMC();
        LLVMInitializeX86AsmPrinter();
        LLVMInitializeX86AsmParser();
        LLVMInitializeAArch64TargetInfo();
        LLVMInitializeAArch64Target();
        LLVMInitializeAArch64TargetMC();
        LLVMInitializeAArch64AsmPrinter();
        LLVMInitializeAArch64AsmParser();
    });
}

/// The machine that makes code for `triple` in `mode`: for a "generic" CPU, so programs run on
/// any machine the triple covers, not just this one.
std::expected<LLVMTargetMachineRef, std::string> make_machine(const std::string& triple,
                                                              const build_mode_t mode) {
    initialize_targets();
    LLVMTargetRef target = nullptr;
    char* error = nullptr;
    if (LLVMGetTargetFromTriple(triple.c_str(), &target, &error) != 0) {
        const std::string message = error != nullptr ? error : "";
        LLVMDisposeMessage(error);
        return std::unexpected(message);
    }

    const LLVMCodeGenOptLevel level =
        mode == build_mode_t::RELEASE ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelNone;
    return LLVMCreateTargetMachine(target, triple.c_str(), "generic", "", level, LLVMRelocPIC,
                                   LLVMCodeModelDefault);
}

/// The passes a build of `mode` runs: a debug build only inlines what @Inline asks for. Async
/// Functions' coroutines are split into their pieces in every build. The call graph that
/// coro-split walks starts from what's visible outside the module, so code nothing calls, like an
/// Async Function the program never calls, goes first, or it would reach the backend unsplit.
const char* passes_for(const build_mode_t mode) {
    return mode == build_mode_t::RELEASE
               ? "default<O2>"
               : "always-inline,globaldce,coro-early,cgscc(coro-split),coro-cleanup";
}

/// Coroutine splitting gives each piece of an Async Function's code a subprogram with its LLVM
/// name as its linkage name, which debuggers would show instead of its FutureBlitz name: the
/// subprograms have none, as they had, but the line-0 ones of the code the compiler makes.
void drop_linkage_names(LLVMModuleRef module) {
    LLVMContextRef context = LLVMGetModuleContext(module);
    for (LLVMValueRef function = LLVMGetFirstFunction(module); function != nullptr;
         function = LLVMGetNextFunction(function)) {
        LLVMMetadataRef subprogram = LLVMGetSubprogram(function);
        if (subprogram != nullptr && LLVMDISubprogramGetLine(subprogram) != 0) {
            // Its fourth operand.
            LLVMReplaceMDNodeOperandWith(LLVMMetadataAsValue(context, subprogram), 3, nullptr);
        }
    }
}

/// The C library's math functions whose results it rounds its own way, not always to the
/// nearest value, as MinGW's asinf doesn't. The optimizer would work a call of one out at
/// compile time when it knows the arguments, in double and then rounded, or rewrite it as
/// another, so a release build's result could differ from a debug build's, which calls it, in
/// the last bit, and a game's simulation from there. The exact ones, like sqrt, floor, and fma,
/// stay the optimizer's.
constexpr std::array<std::string_view, 46> inexact_math{
    "acos",  "acosf",  "acosh", "acoshf", "asin",  "asinf",  "asinh", "asinhf", "atan", "atanf",
    "atan2", "atan2f", "atanh", "atanhf", "cbrt",  "cbrtf",  "cos",   "cosf",   "cosh", "coshf",
    "exp",   "expf",   "exp2",  "exp2f",  "expm1", "expm1f", "hypot", "hypotf", "log",  "logf",
    "log10", "log10f", "log1p", "log1pf", "log2",  "log2f",  "pow",   "powf",   "sin",  "sinf",
    "sinh",  "sinhf",  "tan",   "tanf",   "tanh",  "tanhf",
};

/// Has every call of an inexact C math function, whoever declared it, be a call in every build:
/// "nobuiltin", which keeps the optimizer from knowing what it computes.
void keep_inexact_math(LLVMModuleRef module) {
    constexpr std::string_view name = "nobuiltin";
    const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
    LLVMAttributeRef attribute = LLVMCreateEnumAttribute(LLVMGetModuleContext(module), kind, 0);
    const auto whole = static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex);
    for (LLVMValueRef function = LLVMGetFirstFunction(module); function != nullptr;
         function = LLVMGetNextFunction(function)) {
        for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block != nullptr;
             block = LLVMGetNextBasicBlock(block)) {
            for (LLVMValueRef instruction = LLVMGetFirstInstruction(block); instruction != nullptr;
                 instruction = LLVMGetNextInstruction(instruction)) {
                if (LLVMIsACallInst(instruction) == nullptr) {
                    continue;
                }

                LLVMValueRef called = LLVMGetCalledValue(instruction);
                std::size_t length = 0;
                const char* called_name =
                    LLVMIsAFunction(called) != nullptr ? LLVMGetValueName2(called, &length) : "";
                if (std::ranges::contains(inexact_math, std::string_view(called_name, length))) {
                    LLVMAddCallSiteAttribute(instruction, whole, attribute);
                }
            }
        }
    }
}

/// Runs `passes` over a module, with SIMD in a release build. Every function keeps its frame
/// for traces, as keep_frames() says, which the passes read, and the inexact math calls stay
/// calls, as keep_inexact_math() says.
std::expected<void, std::string> run_passes(LLVMModuleRef module, LLVMTargetMachineRef machine,
                                            const build_mode_t mode, const char* passes) {
    keep_frames(module);
    keep_inexact_math(module);
    LLVMPassBuilderOptionsRef options = LLVMCreatePassBuilderOptions();
    // A release build turns loops over arrays and straight-line code on several values, like a
    // Vec4's Operators, into SIMD instructions.
    if (mode == build_mode_t::RELEASE) {
        LLVMPassBuilderOptionsSetLoopVectorization(options, 1);
        LLVMPassBuilderOptionsSetSLPVectorization(options, 1);
    }

    LLVMErrorRef error = LLVMRunPasses(module, passes, machine, options);
    LLVMDisposePassBuilderOptions(options);
    drop_linkage_names(module);
    if (error != nullptr) {
        char* message = LLVMGetErrorMessage(error);
        const std::string text = message;
        LLVMDisposeErrorMessage(message);
        return std::unexpected(text);
    }

    return {};
}

/// Gives `declared` `function`'s calling convention and attributes, which say how it's called,
/// an sret result among them.
void declared_like(LLVMValueRef function, LLVMValueRef declared) {
    LLVMSetFunctionCallConv(declared, LLVMGetFunctionCallConv(function));
    const auto whole = static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex);
    std::vector<LLVMAttributeIndex> indexes{ whole };
    for (unsigned i = 0; i <= LLVMCountParams(function); ++i) {
        indexes.push_back(static_cast<LLVMAttributeIndex>(i));
    }

    for (const LLVMAttributeIndex at : indexes) {
        std::vector<LLVMAttributeRef> attributes(LLVMGetAttributeCountAtIndex(function, at));
        LLVMGetAttributesAtIndex(function, at, attributes.data());
        for (LLVMAttributeRef attribute : attributes) {
            LLVMAddAttributeAtIndex(declared, at, attribute);
        }
    }
}

/// Makes a function a declaration of itself, with its name and type, for code that another
/// binary has: a new one takes its place, since the C API can't drop a body.
LLVMValueRef declaration_of(LLVMModuleRef module, LLVMValueRef function) {
    const std::string name = LLVMGetValueName(function);
    LLVMTypeRef type = LLVMGlobalGetValueType(function);
    LLVMSetValueName2(function, "", 0);
    LLVMValueRef declared = LLVMAddFunction(module, name.c_str(), type);
    declared_like(function, declared);
    LLVMReplaceAllUsesWith(function, declared);
    LLVMDeleteFunction(function);
    return declared;
}

/// Whether `value` is `global`, or a constant expression made from it.
bool reaches(LLVMValueRef value, LLVMValueRef global) {
    if (value == global) {
        return true;
    }

    if (LLVMIsAConstantExpr(value) == nullptr) {
        return false;
    }

    for (int i = 0; i < LLVMGetNumOperands(value); ++i) {
        if (reaches(LLVMGetOperand(value, static_cast<unsigned>(i)), global)) {
            return true;
        }
    }

    return false;
}

/// `value` made again where `builder` is, with `global` as `reached`: a constant expression
/// made from it becomes instructions. Nothing for one fb doesn't make.
std::optional<LLVMValueRef> rebuilt(LLVMBuilderRef builder, LLVMValueRef value, LLVMValueRef global,
                                    LLVMValueRef reached) {
    if (value == global) {
        return reached;
    }

    if (!reaches(value, global)) {
        return value;
    }

    std::vector<LLVMValueRef> operands;
    for (int i = 0; i < LLVMGetNumOperands(value); ++i) {
        const std::optional<LLVMValueRef> operand =
            rebuilt(builder, LLVMGetOperand(value, static_cast<unsigned>(i)), global, reached);
        if (!operand) {
            return std::nullopt;
        }

        operands.push_back(*operand);
    }

    switch (LLVMGetConstOpcode(value)) {
    case LLVMGetElementPtr: {
        LLVMValueRef made = LLVMBuildGEP2(builder, LLVMGetGEPSourceElementType(value),
                                          operands.front(), std::next(operands.data()),
                                          static_cast<unsigned>(operands.size() - 1), "");
        LLVMSetIsInBounds(made, LLVMIsInBounds(value));
        return made;
    }
    case LLVMPtrToInt:
        return LLVMBuildPtrToInt(builder, operands.front(), LLVMTypeOf(value), "");
    default:
        return std::nullopt;
    }
}

/// Makes every use of `global` in code use the address `reach` gives where it's used, through
/// constant expressions made from it too. False where something else uses it, like another
/// Global's value.
bool reach_through(LLVMBuilderRef builder, LLVMValueRef global,
                   const std::function<LLVMValueRef()>& reach) {
    std::vector<LLVMValueRef> users;
    std::vector<LLVMValueRef> made{ global };
    while (!made.empty()) {
        LLVMValueRef value = made.back();
        made.pop_back();
        for (LLVMUseRef use = LLVMGetFirstUse(value); use != nullptr; use = LLVMGetNextUse(use)) {
            LLVMValueRef user = LLVMGetUser(use);
            if (LLVMIsAInstruction(user) != nullptr) {
                users.push_back(user);
            } else if (LLVMIsAConstantExpr(user) != nullptr) {
                made.push_back(user);
            } else {
                return false;
            }
        }
    }

    for (LLVMValueRef user : users) {
        for (int i = 0; i < LLVMGetNumOperands(user); ++i) {
            const auto at = static_cast<unsigned>(i);
            LLVMValueRef operand = LLVMGetOperand(user, at);
            if (!reaches(operand, global)) {
                continue;
            }

            // A phi's value is made at the end of the block it comes from.
            LLVMPositionBuilderBefore(
                builder, LLVMIsAPHINode(user) != nullptr
                             ? LLVMGetBasicBlockTerminator(LLVMGetIncomingBlock(user, at))
                             : user);
            const std::optional<LLVMValueRef> value = rebuilt(builder, operand, global, reach());
            if (!value) {
                return false;
            }

            LLVMSetOperand(user, at, *value);
        }
    }

    // What's left are constant expressions nothing uses.
    LLVMReplaceAllUsesWith(global, LLVMGetPoison(LLVMTypeOf(global)));
    return true;
}

/// Turns a MIR module into an LLVM module. Build it once, then print its IR or write an object
/// file.
class codegen_t {
public:
    codegen_t(const mir_module_t& module, const source_manager_t& sources,
              const source_file_t& main, const codegen_options_t& options)
        : m_mir(module), m_sources(sources), m_options(options),
          m_linking(module.library || !options.linked.empty() || !options.beside.empty() ||
                    !module.beside.empty()),
          m_triple(normalize(options.target_triple.empty()
                                 ? std::string(build_config::target_triple)
                                 : options.target_triple)),
          m_integers(c_integers_of(m_triple)), m_main_file(main.id()),
          m_context(LLVMContextCreate()),
          m_module(LLVMModuleCreateWithNameInContext(main.built_path().c_str(), m_context.get())),
          m_builder(LLVMCreateBuilderInContext(m_context.get())) {}

    /// Builds the module, verifies it, and optimizes it in release builds.
    std::expected<void, std::string> build() {
        // Lowering stopped where code needs a larger instance each time it runs.
        if (const std::optional<mir_error_t>& error = m_mir.error) {
            const source_file_t& file = m_sources.get(error->span.file);
            const location_t at = file.location_of(error->span.begin, column_unit_t::CODEPOINT);
            return std::unexpected(std::format("{}:{}:{}: {}", file.path(), at.line + 1,
                                               at.column + 1, error->message));
        }

        if (std::expected<void, std::string> machine = create_machine(); !machine) {
            return machine;
        }

        declare_types();
        begin_debug_info();
        declare_runtime();
        declare_globals();
        declare_functions();
        declare_thread_local_functions();
        declare_classes();
        for (std::size_t i = 0; i < m_mir.functions.size(); ++i) {
            if (!m_mir.functions[i].external &&
                m_mir.functions[i].linkage != mir_linkage_t::IMPORTED) {
                generate(i);
            }
        }

        for (std::size_t i = 0; i < m_mir.classes.size(); ++i) {
            generate_class_functions(i);
        }

        generate_array_functions();
        generate_channel_functions();
        generate_scheduler_functions();
        generate_thread_local_functions();
        if (m_mir.library) {
            generate_releasers();
            add_class_list();
        } else {
            generate_main();
        }

        if (!m_unsupported.empty()) {
            return std::unexpected(m_unsupported);
        }

        finish_debug_info();
        // A library's binary is linked, then optimized, with each program that uses it.
        if (m_mir.library) {
            return verify();
        }

        add_trace_table(m_module.get());

        if (std::expected<void, std::string> linked = link_libraries(); !linked) {
            return linked;
        }

        if (std::expected<void, std::string> verified = verify(); !verified) {
            return verified;
        }

        return run_passes(m_module.get(), m_machine.get(), m_options.mode,
                          passes_for(m_options.mode));
    }

    [[nodiscard]] std::string ir() const {
        return take_message(LLVMPrintModuleToString(m_module.get()));
    }

    [[nodiscard]] std::string bitcode() const {
        LLVMMemoryBufferRef buffer = LLVMWriteBitcodeToMemoryBuffer(m_module.get());
        std::string bytes(LLVMGetBufferStart(buffer), LLVMGetBufferSize(buffer));
        LLVMDisposeMemoryBuffer(buffer);
        return bytes;
    }

    /// Writes the object file, with the trace table filled in for the code it has.
    [[nodiscard]] std::expected<void, std::string> write_object(const std::filesystem::path& path) {
        fill_trace_table(m_module.get(), m_triple, m_trace_names);
        std::string name = path.string();
        char* error = nullptr;
        if (LLVMTargetMachineEmitToFile(m_machine.get(), m_module.get(), name.data(),
                                        LLVMObjectFile, &error) != 0) {
            return std::unexpected(take_message(error));
        }

        return {};
    }

private:
    const mir_module_t& m_mir;
    const source_manager_t& m_sources;
    const codegen_options_t& m_options;
    /// A library's build, or a program that links prebuilt libraries' binaries, whose code
    /// they share by name, as MIR's linkage says.
    bool m_linking = false;
    /// The options' target, or else the one this compiler was built for, normalized.
    std::string m_triple;
    /// What C's integers are on it, which CLong, CULong, and CWChar are.
    c_integers_t m_integers;
    /// The file the module is named after, whose compile unit has what no file of its own has.
    file_id_t m_main_file;
    /// Why the module can't be made for its target, found while making it.
    std::string m_unsupported;
    /// The C ABI of each Extern Function that takes or gives a Struct by value, by its index.
    std::unordered_map<std::size_t, c_signature_t> m_c_signatures;
    /// The function each Callback calls through, by the function it calls and whether that's a
    /// lambda's code.
    std::map<std::pair<std::uint32_t, bool>, LLVMValueRef> m_thunks;
    /// For each @PanicsAtCaller function an Interface's table holds, the function that calls it
    /// without a place.
    std::unordered_map<function_id_t, LLVMValueRef> m_placeless;
    std::unique_ptr<LLVMOpaqueContext, context_deleter_t> m_context;
    std::unique_ptr<LLVMOpaqueModule, module_deleter_t> m_module;
    std::unique_ptr<LLVMOpaqueBuilder, builder_deleter_t> m_builder;
    std::unique_ptr<LLVMOpaqueTargetMachine, machine_deleter_t> m_machine;

    LLVMTypeRef m_void = nullptr;
    LLVMTypeRef m_bool = nullptr;
    LLVMTypeRef m_i32 = nullptr;
    LLVMTypeRef m_i64 = nullptr;
    LLVMTypeRef m_ptr = nullptr;
    /// fb_object_t, an object's header.
    LLVMTypeRef m_object_header = nullptr;
    /// fb_class_t, followed by a Method table of unknown length.
    LLVMTypeRef m_class_header = nullptr;
    /// fb_array_t: the header, the count, the capacity, and the buffer.
    LLVMTypeRef m_array_type = nullptr;

    // The runtime's functions
    function_ref_t m_start;
    function_ref_t m_pool_finish;
    function_ref_t m_finish;
    function_ref_t m_retain;
    function_ref_t m_release;
    function_ref_t m_concat;
    function_ref_t m_join;
    function_ref_t m_equal;
    function_ref_t m_compare;
    function_ref_t m_hash_string;
    function_ref_t m_hash_integer;
    function_ref_t m_hash_float;
    function_ref_t m_hash_object;
    function_ref_t m_hash_combine;
    function_ref_t m_string_chars;
    function_ref_t m_string_bytes;
    function_ref_t m_from_int;
    function_ref_t m_from_uint;
    function_ref_t m_from_float32;
    function_ref_t m_from_float64;
    function_ref_t m_from_bool;
    function_ref_t m_format_int;
    function_ref_t m_format_uint;
    function_ref_t m_format_float;
    function_ref_t m_format_text;
    function_ref_t m_string_debug;
    function_ref_t m_char_debug;
    function_ref_t m_debug_object;
    function_ref_t m_debug_indent;
    function_ref_t m_debug_begin;
    function_ref_t m_debug_end;
    function_ref_t m_from_char;
    function_ref_t m_power_int;
    function_ref_t m_power_uint;
    function_ref_t m_cstring_new;
    function_ref_t m_cstring_free;
    function_ref_t m_string_from_cstring;
    function_ref_t m_track_objects;
    function_ref_t m_retain_weak;
    function_ref_t m_release_weak;
    function_ref_t m_load_weak;
    function_ref_t m_discard;
    function_ref_t m_panic;
    function_ref_t m_panic_string;
    function_ref_t m_error_uncaught;
    function_ref_t m_error_thrown;
    function_ref_t m_error_released;
    function_ref_t m_object_new;
    function_ref_t m_object_retain;
    function_ref_t m_object_release;
    function_ref_t m_object_is;
    function_ref_t m_object_expect;
    function_ref_t m_interface_methods;
    function_ref_t m_object_implements;
    function_ref_t m_object_expect_implements;
    function_ref_t m_mutex_lock;
    function_ref_t m_mutex_unlock;
    function_ref_t m_task_start;
    function_ref_t m_task_start_thread;
    function_ref_t m_task_wait;
    function_ref_t m_task_done;
    function_ref_t m_task_release;
    function_ref_t m_parallel_for;
    function_ref_t m_channel_new;
    function_ref_t m_channel_send;
    function_ref_t m_channel_try_send;
    function_ref_t m_channel_receive;
    function_ref_t m_channel_try_receive;
    function_ref_t m_channel_close;
    function_ref_t m_channel_closed;
    function_ref_t m_channel_take_left;
    function_ref_t m_channel_element;
    function_ref_t m_channel_free;
    function_ref_t m_task_begin;
    function_ref_t m_task_finish;
    function_ref_t m_await;
    function_ref_t m_wait_tick;
    function_ref_t m_wait_time;
    function_ref_t m_scheduler_new;
    function_ref_t m_scheduler_run;
    function_ref_t m_scheduler_tick;
    function_ref_t m_scheduler_step;
    function_ref_t m_scheduler_idle;
    function_ref_t m_scheduler_main;
    function_ref_t m_scheduler_current;
    function_ref_t m_scheduler_time;
    function_ref_t m_scheduler_free;
    function_ref_t m_coroutine_alloc;
    function_ref_t m_coroutine_free;
    function_ref_t m_scheduler_finish;
    function_ref_t m_thread_local_added;
    function_ref_t m_thread_local_making;
    function_ref_t m_thread_local_made;
    function_ref_t m_thread_locals_release;
    /// In an Async Function's code: its coroutine's id and handle, and its last two blocks.
    LLVMValueRef m_coroutine_id = nullptr;
    LLVMValueRef m_coroutine = nullptr;
    LLVMBasicBlockRef m_coroutine_cleanup = nullptr;
    LLVMBasicBlockRef m_coroutine_end = nullptr;
    /// Each Interface's fb_interface_t, by its type, made when it's first needed.
    std::unordered_map<type_id_t, LLVMValueRef> m_interfaces;
    function_ref_t m_array_new;
    function_ref_t m_array_push;
    function_ref_t m_array_insert;
    function_ref_t m_array_remove;
    function_ref_t m_array_clear;
    function_ref_t m_array_clone;
    function_ref_t m_array_reserve;
    function_ref_t m_array_trim;
    function_ref_t m_array_slice;
    function_ref_t m_array_resize;
    function_ref_t m_array_free;
    function_ref_t m_index_out_of_range;
    function_ref_t m_unsigned_index_out_of_range;

    /// Each MIR global's LLVM global, by global_id_t.
    std::vector<LLVMValueRef> m_globals;
    /// For each Global main sets, in debug builds, and in release builds for one whose zero
    /// holds a null object: an Int32 that's 0 until its initializer has run, `ready` then, and
    /// `released` once the program has let go of it at its end. Null for the rest.
    std::vector<LLVMValueRef> m_ready;
    static constexpr unsigned ready = 1;
    static constexpr unsigned released = 2;
    /// For each ThreadLocal Global, its thread's state, an Int32 of its own on each thread: 0
    /// until the thread first uses it, `making` while its initializer runs, `ready` once it has,
    /// and `released` once the thread has let go of it. Null for the rest.
    std::vector<LLVMValueRef> m_thread_states;
    static constexpr unsigned making = 3;
    /// For each ThreadLocal Global, what makes the thread's own, and, for one that holds
    /// references, what releases it.
    std::vector<std::optional<function_ref_t>> m_thread_makers;
    std::vector<std::optional<function_ref_t>> m_thread_releasers;
    /// The libraries beside the executable's own functions and Globals, which their files have.
    std::unordered_set<std::string> m_beside_functions;
    std::unordered_set<std::string> m_beside_globals;
    /// Each MIR function's declaration, by function_id_t.
    std::vector<function_ref_t> m_functions;
    std::unordered_map<std::string, LLVMValueRef> m_strings;   // static Strings, by text
    std::unordered_map<std::string, LLVMValueRef> m_c_strings; // C strings for panics
    /// Each Struct's LLVM type, made the first time it's needed.
    std::unordered_map<type_id_t, LLVMTypeRef> m_struct_types;
    /// A @CLayout Struct's layout where C's isn't LLVM's own: a packed one's, a union's, or one's
    /// that holds either. Its type is { [0 x iN], <{ ... }> }, the iN for C's alignment and the
    /// packed body with each Field at C's offset and bytes between, or a union's bytes alone.
    struct c_struct_layout_t {
        LLVMTypeRef body = nullptr;
        /// Each Field's element of the body. A union's Fields have none: each is at its start.
        std::vector<unsigned> elements;
        c_layout_t layout;
    };
    std::unordered_map<type_id_t, c_struct_layout_t> m_c_structs;
    /// Each Class's object type: the header, then the fields.
    std::unordered_map<type_id_t, LLVMTypeRef> m_object_types;
    /// Each Class's fb_class_t, by its type.
    std::unordered_map<type_id_t, LLVMValueRef> m_classes;
    /// What the runtime calls on a Class's objects; see fb_class_t. Its destroy is nullopt when
    /// neither it nor a Class it extends has a Destroy().
    struct class_functions_t {
        std::optional<function_ref_t> destroy;
        function_ref_t release;
        function_ref_t visit;
    };

    /// Each Class's functions, by its index in `mir_module_t::classes`.
    std::vector<class_functions_t> m_class_functions;
    /// Each Class's index in `mir_module_t::classes`, by its type.
    std::unordered_map<type_id_t, std::size_t> m_class_index;
    /// A T[] whose fb_class_t has been made, with its functions, which generate_array_functions()
    /// fills in. A T[] has no Destroy().
    struct array_class_t {
        type_id_t type;
        function_ref_t release;
        function_ref_t visit;
    };

    std::vector<array_class_t> m_array_classes;
    /// Each Channel type's Class, made when the program makes one: its release releases the
    /// elements left and frees the ring.
    std::vector<array_class_t> m_channel_classes;
    /// fb_channel_t.
    LLVMTypeRef m_channel_type = nullptr;
    /// The Scheduler's Class, once the program makes one: its release frees what the runtime
    /// keeps for it.
    std::optional<array_class_t> m_scheduler_class;
    /// What a Class's visit calls with each object it refers to: (context, object, field name).
    LLVMTypeRef m_visitor = nullptr;

    // The function being generated
    const mir_function_t* m_function = nullptr;
    LLVMValueRef m_llvm_function = nullptr;
    LLVMBasicBlockRef m_entry = nullptr; // holds the allocas, then jumps to the first block
    std::vector<LLVMValueRef> m_slots;   // where each local lives
    /// The LLVM block for each MIR block, by block_id_t.
    std::vector<LLVMBasicBlockRef> m_blocks;
    /// The LLVM block of the MIR block after the one being generated, which the blocks its code
    /// adds go before, or null.
    LLVMBasicBlockRef m_next_block = nullptr;

    [[nodiscard]] LLVMContextRef context() const {
        return m_context.get();
    }

    [[nodiscard]] LLVMBuilderRef builder() const {
        return m_builder.get();
    }

    /// Debug builds panic on overflow and out-of-range shifts; release builds wrap and mask.
    [[nodiscard]] bool checked() const {
        return m_options.mode == build_mode_t::DEBUG;
    }

    // Setup

    /// Sets up the target machine, and gives the module its triple and data layout.
    std::expected<void, std::string> create_machine() {
        const std::expected<LLVMTargetMachineRef, std::string> machine =
            make_machine(m_triple, m_options.mode);
        if (!machine) {
            return std::unexpected(machine.error());
        }

        m_machine.reset(*machine);
        LLVMSetTarget(m_module.get(), m_triple.c_str());
        LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(m_machine.get());
        LLVMSetModuleDataLayout(m_module.get(), layout);
        LLVMDisposeTargetData(layout);
        return {};
    }

    std::expected<void, std::string> verify() {
        char* error = nullptr;
        if (LLVMVerifyModule(m_module.get(), LLVMReturnStatusAction, &error) != 0) {
            return std::unexpected("invalid LLVM IR: " + take_message(error));
        }

        take_message(error);
        return {};
    }

    /// Links each prebuilt library's binary into the module: what they share by name is one,
    /// and the rest the program's own once they're linked, but for main, so what nothing uses
    /// goes. Each binary's Classes join the module's list of them, each once.
    std::expected<void, std::string> link_libraries() {
        if (!m_linking) {
            return {};
        }

        // What LLVM reports goes in a message, rather than ending the compiler.
        std::string reported;
        LLVMContextSetDiagnosticHandler(
            context(),
            [](LLVMDiagnosticInfoRef info, void* context) {
                if (LLVMGetDiagInfoSeverity(info) == LLVMDSError) {
                    *static_cast<std::string*>(context) =
                        take_message(LLVMGetDiagInfoDescription(info));
                }
            },
            &reported);
        for (const auto& [path, code] : m_options.linked) {
            LLVMMemoryBufferRef buffer =
                LLVMCreateMemoryBufferWithMemoryRangeCopy(code.data(), code.size(), path.c_str());
            LLVMModuleRef library = nullptr;
            const bool failed = LLVMParseBitcodeInContext2(context(), buffer, &library) != 0;
            LLVMDisposeMemoryBuffer(buffer);
            if (failed) {
                return std::unexpected(
                    std::format("{}'s code isn't LLVM bitcode that this fb reads{}", path,
                                reported.empty() ? std::string() : ": " + reported));
            }

            if (LLVMLinkModules2(m_module.get(), library) != 0) {
                return std::unexpected(
                    std::format("{} doesn't link with the program{}", path,
                                reported.empty() ? std::string() : ": " + reported));
            }
        }

        for (const beside_binary_t& beside : m_options.beside) {
            m_beside_functions.insert(beside.functions.begin(), beside.functions.end());
            m_beside_globals.insert(beside.globals.begin(), beside.globals.end());
        }

        for (const beside_binary_t& beside : m_options.beside) {
            if (std::expected<void, std::string> linked = link_beside(beside, reported); !linked) {
                return linked;
            }
        }

        if (!m_options.beside.empty()) {
            const std::expected<std::vector<beside_slots_t>, std::string> loads = reach_beside();
            if (!loads) {
                return std::unexpected(loads.error());
            }

            generate_beside_loads(*loads);
            generate_thread_local_addresses();
        }

        finish_class_list();
        // What the libraries beside the executable take from it stays visible.
        const std::unordered_set<std::string_view> kept(m_options.exports.begin(),
                                                        m_options.exports.end());
        for (LLVMValueRef function = LLVMGetFirstFunction(m_module.get()); function != nullptr;
             function = LLVMGetNextFunction(function)) {
            const std::string_view name = LLVMGetValueName(function);
            if (LLVMIsDeclaration(function) == 0 && name != "main" && !kept.contains(name)) {
                LLVMSetLinkage(function, LLVMInternalLinkage);
            } else if (LLVMIsDeclaration(function) == 0 && kept.contains(name)) {
                LLVMSetLinkage(function, LLVMExternalLinkage);
            }
        }

        for (LLVMValueRef global = LLVMGetFirstGlobal(m_module.get()); global != nullptr;
             global = LLVMGetNextGlobal(global)) {
            const std::string_view name = LLVMGetValueName(global);
            if (LLVMIsDeclaration(global) != 0 || LLVMGetLinkage(global) == LLVMAppendingLinkage) {
                continue;
            }

            LLVMSetLinkage(global, kept.contains(name) ? LLVMExternalLinkage : LLVMInternalLinkage);
        }

        return {};
    }

    /// A library beside the executable, as its loads: its file, its build, and the names of the
    /// functions in it that the executable calls, with the slot main puts each one's address in.
    struct beside_slots_t {
        const beside_binary_t* library = nullptr;
        std::vector<std::string> names;
        std::vector<LLVMValueRef> slots;
    };

    /// Links a library beside the executable's binary into the module for the code it shares,
    /// which the executable has for it. What any library beside it has as its own stays in its
    /// file: this one's, and the copies of another's that this one's build shares.
    std::expected<void, std::string> link_beside(const beside_binary_t& beside,
                                                 const std::string& reported) {
        LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(
            beside.code.data(), beside.code.size(), beside.file.c_str());
        LLVMModuleRef library = nullptr;
        const bool failed = LLVMParseBitcodeInContext2(context(), buffer, &library) != 0;
        LLVMDisposeMemoryBuffer(buffer);
        if (failed) {
            return std::unexpected(std::format("{}'s code isn't LLVM bitcode that this fb reads{}",
                                               beside.source,
                                               reported.empty() ? std::string() : ": " + reported));
        }

        std::vector<LLVMValueRef> own;
        for (LLVMValueRef function = LLVMGetFirstFunction(library); function != nullptr;
             function = LLVMGetNextFunction(function)) {
            if (LLVMIsDeclaration(function) == 0 &&
                m_beside_functions.contains(LLVMGetValueName(function))) {
                own.push_back(function);
            }
        }

        for (LLVMValueRef function : own) {
            (void)declaration_of(library, function);
        }

        for (LLVMValueRef global = LLVMGetFirstGlobal(library); global != nullptr;
             global = LLVMGetNextGlobal(global)) {
            if (LLVMIsDeclaration(global) == 0 &&
                m_beside_globals.contains(LLVMGetValueName(global))) {
                LLVMSetInitializer(global, nullptr);
                LLVMSetLinkage(global, LLVMExternalLinkage);
            }
        }

        // What it shares, the executable has for it, though nothing of its own uses it: LLVM's
        // linker brings in shared code only where it's used, so what the executable doesn't
        // have already is kept. What it has is its own, with its Extends' Interfaces.
        for (LLVMValueRef function = LLVMGetFirstFunction(library); function != nullptr;
             function = LLVMGetNextFunction(function)) {
            LLVMValueRef found = LLVMGetNamedFunction(m_module.get(), LLVMGetValueName(function));
            if (LLVMIsDeclaration(function) == 0 &&
                LLVMGetLinkage(function) == LLVMLinkOnceODRLinkage &&
                (found == nullptr || LLVMIsDeclaration(found) != 0)) {
                LLVMSetLinkage(function, LLVMWeakODRLinkage);
            }
        }

        for (LLVMValueRef global = LLVMGetFirstGlobal(library); global != nullptr;
             global = LLVMGetNextGlobal(global)) {
            LLVMValueRef found = LLVMGetNamedGlobal(m_module.get(), LLVMGetValueName(global));
            if (LLVMIsDeclaration(global) == 0 &&
                LLVMGetLinkage(global) == LLVMLinkOnceODRLinkage &&
                (found == nullptr || LLVMIsDeclaration(found) != 0)) {
                LLVMSetLinkage(global, LLVMWeakODRLinkage);
            }
        }

        if (LLVMLinkModules2(m_module.get(), library) != 0) {
            return std::unexpected(std::format("{} doesn't link with the program{}", beside.file,
                                               reported.empty() ? std::string() : ": " + reported));
        }

        return {};
    }

    /// Once every library beside the executable is linked in, each of their own functions that
    /// the executable's code calls is a thunk through a slot, which main fills as it loads the
    /// file, and each of their Globals it uses is reached through the function in its file that
    /// gives its address, since it's in the file, and may be each thread's own. Another library's
    /// file takes them from that one's file.
    std::expected<std::vector<beside_slots_t>, std::string> reach_beside() {
        std::vector<beside_slots_t> loads;
        for (const beside_binary_t& beside : m_options.beside) {
            beside_slots_t& slots = loads.emplace_back(beside_slots_t{ .library = &beside });
            for (const std::string& name : beside.functions) {
                if (LLVMValueRef function = LLVMGetNamedFunction(m_module.get(), name.c_str())) {
                    thunk(function, name, slots);
                }
            }

            for (const std::string& name : beside.globals) {
                LLVMValueRef global = LLVMGetNamedGlobal(m_module.get(), name.c_str());
                if (global == nullptr) {
                    continue;
                }

                const std::string accessor = std::format("fb.(address).{}", name);
                const function_ref_t address = declare(accessor.c_str(), m_ptr, {});
                thunk(address.value, accessor, slots);
                if (!reach_through(builder(), global, [&] { return call(address, {}); })) {
                    return std::unexpected(std::format(
                        "{}'s Global {} is used where only its address can go", beside.file, name));
                }

                LLVMDeleteGlobal(global);
            }
        }

        return loads;
    }

    /// Makes `function`, one in a library beside the executable, a thunk through a slot of its
    /// own, which main fills with its address as it loads the file.
    void thunk(LLVMValueRef function, const std::string& name, beside_slots_t& loads) {
        // It isn't a coroutine itself: the one in the file is.
        constexpr std::string_view coroutine = "presplitcoroutine";
        LLVMRemoveEnumAttributeAtIndex(
            function, static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex),
            LLVMGetEnumAttributeKindForName(coroutine.data(), coroutine.size()));
        LLVMValueRef slot =
            LLVMAddGlobal(m_module.get(), m_ptr, std::format("fb.(slot).{}", name).c_str());
        LLVMSetInitializer(slot, LLVMConstNull(m_ptr));
        LLVMSetLinkage(slot, LLVMInternalLinkage);
        LLVMTypeRef type = LLVMGlobalGetValueType(function);
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), function, "entry"));
        LLVMValueRef target = LLVMBuildLoad2(builder(), m_ptr, slot, "");
        std::vector<LLVMValueRef> arguments;
        arguments.reserve(LLVMCountParams(function));
        for (unsigned i = 0; i < LLVMCountParams(function); ++i) {
            arguments.push_back(LLVMGetParam(function, i));
        }

        // The call passes what it's given as the function takes it, an sret result among them,
        // and is a tail call where the backend can make it one, which a large result in a debug
        // build isn't.
        LLVMValueRef result = LLVMBuildCall2(builder(), type, target, arguments.data(),
                                             static_cast<unsigned>(arguments.size()), "");
        LLVMSetInstructionCallConv(result, LLVMGetFunctionCallConv(function));
        for (unsigned i = 0; i <= arguments.size(); ++i) {
            const auto at = static_cast<LLVMAttributeIndex>(i);
            std::vector<LLVMAttributeRef> attributes(LLVMGetAttributeCountAtIndex(function, at));
            LLVMGetAttributesAtIndex(function, at, attributes.data());
            for (LLVMAttributeRef attribute : attributes) {
                LLVMAddCallSiteAttribute(result, at, attribute);
            }
        }

        LLVMSetTailCallKind(result, LLVMTailCallKindTail);
        if (LLVMGetTypeKind(LLVMGetReturnType(type)) == LLVMVoidTypeKind) {
            LLVMBuildRetVoid(builder());
        } else {
            LLVMBuildRet(builder(), result);
        }

        loads.names.push_back(name);
        loads.slots.push_back(slot);
    }

    /// What main calls as it starts: each library beside the executable loaded, checked, and its
    /// functions' slots filled.
    void generate_beside_loads(const std::vector<beside_slots_t>& loads) {
        LLVMValueRef function = LLVMGetNamedFunction(m_module.get(), "fb.(load beside)");
        const function_ref_t load =
            declare("fb_load_beside", m_void, { m_ptr, m_ptr, m_ptr, m_ptr, m_ptr, m_i64 });
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), function, "entry"));
        for (const beside_slots_t& each : loads) {
            std::vector<LLVMValueRef> names;
            names.reserve(each.names.size());
            for (const std::string& name : each.names) {
                names.push_back(c_string(name));
            }

            const auto table = [&](std::vector<LLVMValueRef> values, const char* label) {
                LLVMValueRef array = LLVMConstArray2(m_ptr, values.data(), values.size());
                LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(array), label);
                LLVMSetInitializer(global, array);
                LLVMSetLinkage(global, LLVMPrivateLinkage);
                return global;
            };
            LLVMValueRef slots = LLVMAddGlobal(
                m_module.get(), LLVMArrayType2(m_ptr, each.slots.size()), "fb.(beside slots)");
            LLVMSetInitializer(slots, LLVMConstNull(LLVMArrayType2(m_ptr, each.slots.size())));
            LLVMSetLinkage(slots, LLVMPrivateLinkage);
            call(load, {
                           c_string(m_options.executable),
                           c_string(each.library->file),
                           c_string(each.library->build),
                           table(names, "fb.(beside names)"),
                           slots,
                           LLVMConstInt(m_i64, each.names.size(), 0),
                       });
            // Each slot takes its address from the list the runtime filled.
            for (std::size_t i = 0; i < each.slots.size(); ++i) {
                std::array<LLVMValueRef, 2> at{
                    LLVMConstInt(m_i64, 0, 0),
                    LLVMConstInt(m_i64, i, 0),
                };
                LLVMValueRef element = LLVMBuildInBoundsGEP2(
                    builder(), LLVMArrayType2(m_ptr, each.slots.size()), slots, at.data(), 2, "");
                LLVMBuildStore(builder(), LLVMBuildLoad2(builder(), m_ptr, element, ""),
                               each.slots[i]);
            }
        }

        LLVMBuildRetVoid(builder());
    }

    /// What gives a library beside the executable a ThreadLocal of the executable's, the
    /// calling thread's own, for each one it uses. One of another library's is a thunk already.
    void generate_thread_local_addresses() {
        constexpr std::string_view prefix = "fb.(address).";
        for (const std::string& name : m_options.exports) {
            if (!name.starts_with(prefix) ||
                LLVMGetNamedFunction(m_module.get(), name.c_str()) != nullptr) {
                continue;
            }

            LLVMValueRef global =
                LLVMGetNamedGlobal(m_module.get(), name.substr(prefix.size()).c_str());
            if (global == nullptr) {
                continue;
            }

            LLVMValueRef function = LLVMAddFunction(m_module.get(), name.c_str(),
                                                    LLVMFunctionType(m_ptr, nullptr, 0, 0));
            LLVMPositionBuilderAtEnd(builder(),
                                     LLVMAppendBasicBlockInContext(context(), function, "entry"));
            LLVMBuildRet(builder(), global);
        }
    }

    /// How MIR's linkage links a definition or declaration, in a build that links: otherwise
    /// every one is the module's own.
    void set_linkage(LLVMValueRef value, const mir_linkage_t linkage) const {
        if (!m_linking) {
            LLVMSetLinkage(value, LLVMInternalLinkage);
            return;
        }

        switch (linkage) {
        case mir_linkage_t::INTERNAL:
            LLVMSetLinkage(value, LLVMInternalLinkage);
            break;
        case mir_linkage_t::SHARED:
            LLVMSetLinkage(value, LLVMLinkOnceODRLinkage);
            break;
        case mir_linkage_t::EXPORTED:
        case mir_linkage_t::IMPORTED:
            LLVMSetLinkage(value, LLVMExternalLinkage);
            break;
        }
    }

    /// Whether every build that has a type names it alike, so what's made for it is shared: one
    /// without a closure's or cell's Class in it, which only this build has.
    [[nodiscard]] bool shared_type(const type_id_t id) const {
        if (id == type_id_t::INVALID || id < type_id_t::BOOL) {
            return true;
        }

        const type_t& type = m_mir.types->get(id);
        const auto shared = [this](const type_id_t each) { return shared_type(each); };
        return !type.made && shared_type(type.inner) &&
               std::ranges::all_of(type.arguments, shared) &&
               std::ranges::all_of(type.parameters, shared) &&
               (type.kind != type_kind_t::TUPLE ||
                std::ranges::all_of(type.fields,
                                    [&](const field_t& field) { return shared_type(field.type); }));
    }

    void declare_types() {
        m_void = LLVMVoidTypeInContext(context());
        m_bool = LLVMInt1TypeInContext(context());
        m_i32 = LLVMInt32TypeInContext(context());
        m_i64 = LLVMInt64TypeInContext(context());
        m_ptr = LLVMPointerTypeInContext(context(), 0);
        std::array<LLVMTypeRef, 2> header{ m_i64, m_ptr };
        m_object_header = LLVMStructTypeInContext(context(), header.data(),
                                                  static_cast<unsigned>(header.size()), 0);
        LLVMTypeRef methods = LLVMArrayType2(m_ptr, 0);
        m_class_header = class_type(methods);
        std::array<LLVMTypeRef, 3> visitor{ m_ptr, m_ptr, m_ptr };
        m_visitor =
            LLVMFunctionType(m_void, visitor.data(), static_cast<unsigned>(visitor.size()), 0);
        std::array<LLVMTypeRef, 5> array{ m_i64, m_ptr, m_i64, m_i64, m_ptr };
        m_array_type = LLVMStructTypeInContext(context(), array.data(),
                                               static_cast<unsigned>(array.size()), 0);
        // The header, the element size, capacity, head, count, and closed, the ring, and the lock.
        std::array channel{ m_i64, m_ptr, m_i64, m_i64, m_i64, m_i64, m_i64, m_ptr, m_ptr };
        m_channel_type = LLVMStructTypeInContext(context(), channel.data(),
                                                 static_cast<unsigned>(channel.size()), 0);
    }

    /// A String is a pointer to its header, a Struct is an LLVM struct of its fields, and no type
    /// (a function that returns nothing) is void. A String? or Class? is a pointer that's null
    /// for Null, and any other T? is a flag for whether it holds a value, then the T.
    [[nodiscard]] LLVMTypeRef llvm_type(const type_id_t type) {
        switch (type) {
        case type_id_t::BOOL:
            return m_bool;
        case type_id_t::INT8:
        case type_id_t::UINT8:
        case type_id_t::INT16:
        case type_id_t::UINT16:
        case type_id_t::INT32:
        case type_id_t::UINT32:
        case type_id_t::INT64:
        case type_id_t::UINT64:
            return LLVMIntTypeInContext(context(), bit_width(type));
        case type_id_t::CLONG:
        case type_id_t::CULONG:
        case type_id_t::CWCHAR:
            return llvm_type(on_target(type, m_integers));
        case type_id_t::CHAR:
            return m_i32;
        case type_id_t::FLOAT32:
            return LLVMFloatTypeInContext(context());
        case type_id_t::FLOAT64:
            return LLVMDoubleTypeInContext(context());
        case type_id_t::STRING:
        case type_id_t::CSTRING:
            return m_ptr;
        default:
            if (m_mir.types->get(type).kind == type_kind_t::STRUCT ||
                m_mir.types->get(type).kind == type_kind_t::TUPLE) {
                return struct_type(type);
            }

            // A Class, T[], Weak<T>, or function value is a pointer to its object.
            if (is_object(type) || is_array(type) || is_nullable_reference(type) || is_weak(type)) {
                return m_ptr;
            }

            // An Enum is its integer type.
            if (is_enum(type)) {
                return llvm_type(inner_of(type));
            }

            // A fixed array's elements are in one run, whatever its dimensions.
            if (is_fixed_array(type)) {
                return LLVMArrayType2(llvm_type(inner_of(type)), m_mir.types->element_count(type));
            }

            if (is_nullable(type)) {
                std::array<LLVMTypeRef, 2> fields{ m_bool, llvm_type(inner_of(type)) };
                return LLVMStructTypeInContext(context(), fields.data(),
                                               static_cast<unsigned>(fields.size()), 0);
            }

            // An Atomic is its integer. An Atomic<Bool> is a byte, since atomic operations
            // need one at least.
            if (m_mir.types->get(type).kind == type_kind_t::ATOMIC) {
                return inner_of(type) == type_id_t::BOOL ? LLVMInt8TypeInContext(context())
                                                         : llvm_type(inner_of(type));
            }

            // A Mutex is its lock, then its value.
            if (m_mir.types->get(type).kind == type_kind_t::MUTEX) {
                return struct_type(type);
            }

            if (is_pointer(type) || is_callback(type)) {
                return m_ptr;
            }

            return m_void;
        }
    }

    [[nodiscard]] bool is_class(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::CLASS;
    }

    [[nodiscard]] bool is_nullable(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::NULLABLE;
    }

    /// The T of a T?.
    [[nodiscard]] type_id_t inner_of(const type_id_t type) const {
        return m_mir.types->get(type).inner;
    }

    /// How many T?s a type is inside: 2 for an Int32??.
    [[nodiscard]] std::size_t nullable_depth(type_id_t type) const {
        std::size_t depth = 0;
        while (is_nullable(type)) {
            type = inner_of(type);
            ++depth;
        }

        return depth;
    }

    /// A String? or Class?: the reference itself, which is null for Null.
    [[nodiscard]] bool is_nullable_reference(const type_id_t type) const {
        return is_nullable(type) && (inner_of(type) == type_id_t::STRING ||
                                     is_object(inner_of(type)) || is_array(inner_of(type)));
    }

    /// A Class, an Interface, or a function value, which refers to a closure: each one is a
    /// reference to an object.
    [[nodiscard]] bool is_object(const type_id_t type) const {
        const type_kind_t kind = m_mir.types->get(type).kind;
        return is_class(type) || is_interface(type) || is_task(type) ||
               kind == type_kind_t::FUNCTION || kind == type_kind_t::CHANNEL ||
               kind == type_kind_t::SCHEDULER;
    }

    /// A Task or Thread, which refers to an object of a Class the compiler makes for it.
    [[nodiscard]] bool is_task(const type_id_t type) const {
        const type_kind_t kind = m_mir.types->get(type).kind;
        return kind == type_kind_t::TASK || kind == type_kind_t::THREAD;
    }

    [[nodiscard]] bool is_interface(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::INTERFACE;
    }

    [[nodiscard]] bool is_array(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::ARRAY;
    }

    [[nodiscard]] bool is_weak(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::WEAK;
    }

    [[nodiscard]] bool is_pointer(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::PTR;
    }

    [[nodiscard]] bool is_callback(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::CALLBACK;
    }

    [[nodiscard]] bool is_fixed_array(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::FIXED_ARRAY;
    }

    [[nodiscard]] bool is_struct(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::STRUCT;
    }

    [[nodiscard]] bool is_enum(const type_id_t type) const {
        return m_mir.types->get(type).kind == type_kind_t::ENUM;
    }

    /// Whether a type's zero is all zero bytes: everything's but a String's, an Enum's whose first
    /// value isn't 0, and what holds one.
    [[nodiscard]] bool zero_is_null(const type_id_t type) const {
        if (type == type_id_t::STRING) {
            return false;
        }

        // A Class's, Interface's, T[]'s, Weak<T>'s, or function value's zero is a null
        // reference, and a Ptr's is a null address.
        const type_t& info = m_mir.types->get(type);
        if (info.kind == type_kind_t::PTR || info.kind == type_kind_t::CALLBACK) {
            return true;
        }

        if (info.kind == type_kind_t::CLASS || info.kind == type_kind_t::INTERFACE ||
            info.kind == type_kind_t::ARRAY || info.kind == type_kind_t::WEAK ||
            info.kind == type_kind_t::FUNCTION || info.kind == type_kind_t::CHANNEL ||
            info.kind == type_kind_t::SCHEDULER || is_task(type)) {
            return true;
        }

        if (info.kind == type_kind_t::NULLABLE) {
            return is_nullable_reference(type) || zero_is_null(info.inner);
        }

        if (info.kind == type_kind_t::FIXED_ARRAY) {
            return zero_is_null(info.inner);
        }

        if (info.kind == type_kind_t::ENUM) {
            return m_mir.types->enum_zero(type) == 0;
        }

        if (info.c_union) {
            return true;
        }

        return std::ranges::all_of(
            info.fields, [this](const field_t& field) { return zero_is_null(field.type); });
    }

    [[nodiscard]] static bool is_null(const operand_t& operand) {
        const auto* value = std::get_if<const_value_t>(&operand);
        return value != nullptr && std::holds_alternative<std::nullptr_t>(value->data);
    }

    /// A Class's object in the IR, like fb_object_t's header followed by the fields. A field that
    /// refers to a Class is a pointer, so making the fields' types never comes back to it.
    LLVMTypeRef object_type(const type_id_t type) {
        if (const auto found = m_object_types.find(type); found != m_object_types.end()) {
            return found->second;
        }

        std::vector<LLVMTypeRef> fields{ m_i64, m_ptr };
        for (const field_t& field : m_mir.types->get(type).fields) {
            fields.push_back(llvm_type(field.type));
        }

        const std::string name = std::format("fb.{}", m_mir.types->qualified_name(type));
        LLVMTypeRef result = LLVMStructCreateNamed(context(), name.c_str());
        LLVMStructSetBody(result, fields.data(), static_cast<unsigned>(fields.size()), 0);
        m_object_types.emplace(type, result);
        return result;
    }

    /// Whether a type is a @CLayout Struct that C lays out other than as LLVM would: a packed
    /// one, a union, or one with either in a Field, maybe in a fixed array.
    [[nodiscard]] bool laid_out_by_c(const type_id_t type) const {
        const type_t& info = m_mir.types->get(type);
        if (info.kind == type_kind_t::FIXED_ARRAY) {
            return laid_out_by_c(info.inner);
        }

        if (info.kind != type_kind_t::STRUCT || !info.c_layout) {
            return false;
        }

        return info.c_pack != 0 || info.c_union ||
               std::ranges::any_of(
                   info.fields, [this](const field_t& field) { return laid_out_by_c(field.type); });
    }

    /// The layout of a Struct laid_out_by_c(), once its type is made.
    [[nodiscard]] const c_struct_layout_t* c_struct_of(const type_id_t type) {
        if (!is_struct(type) || !laid_out_by_c(type)) {
            return nullptr;
        }

        (void)struct_type(type);
        return &m_c_structs.at(type);
    }

    /// A Struct laid_out_by_c()'s type, named as any Struct's is.
    LLVMTypeRef c_struct_type(const type_id_t type, const std::string& name) {
        const type_t& info = m_mir.types->get(type);
        c_struct_layout_t made{ .layout = c_layout(*m_mir.types, type, m_integers) };
        LLVMTypeRef byte = LLVMInt8TypeInContext(context());
        std::vector<LLVMTypeRef> body;
        if (info.c_union) {
            body.push_back(LLVMArrayType2(byte, made.layout.size));
        } else {
            std::uint64_t at = 0;
            for (std::size_t i = 0; i < info.fields.size(); ++i) {
                const std::uint64_t offset = made.layout.offsets[i];
                if (offset > at) {
                    body.push_back(LLVMArrayType2(byte, offset - at));
                }

                made.elements.push_back(static_cast<unsigned>(body.size()));
                body.push_back(llvm_type(info.fields[i].type));
                at = offset + c_layout(*m_mir.types, info.fields[i].type, m_integers).size;
            }

            if (made.layout.size > at) {
                body.push_back(LLVMArrayType2(byte, made.layout.size - at));
            }
        }

        made.body =
            LLVMStructTypeInContext(context(), body.data(), static_cast<unsigned>(body.size()), 1);
        const auto bits = static_cast<unsigned>(made.layout.align * 8);
        std::array<LLVMTypeRef, 2> outer{
            LLVMArrayType2(LLVMIntTypeInContext(context(), bits), 0),
            made.body,
        };
        LLVMTypeRef result = LLVMStructCreateNamed(context(), name.c_str());
        LLVMStructSetBody(result, outer.data(), static_cast<unsigned>(outer.size()), 0);
        m_struct_types.emplace(type, result);
        m_c_structs.emplace(type, std::move(made));
        return result;
    }

    /// Where a Struct's Field is, from where the Struct is: at C's offset in one laid_out_by_c().
    LLVMValueRef field_address(const type_id_t type, LLVMValueRef address, const unsigned field) {
        const c_struct_layout_t* laid = c_struct_of(type);
        if (laid == nullptr) {
            return LLVMBuildStructGEP2(builder(), llvm_type(type), address, field, "");
        }

        if (laid->elements.empty()) {
            return address;
        }

        LLVMValueRef body = LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, "");
        return LLVMBuildStructGEP2(builder(), laid->body, body, laid->elements[field], "");
    }

    /// Where a Field of a value of `type` starts, in bytes.
    [[nodiscard]] std::uint64_t field_offset(const type_id_t type, const unsigned field) {
        if (const c_struct_layout_t* laid = c_struct_of(type)) {
            return laid->layout.offsets[field];
        }

        return LLVMOffsetOfElement(LLVMGetModuleDataLayout(m_module.get()), llvm_type(type), field);
    }

    /// The alignment what's at `offset` from an address aligned to `align` has.
    [[nodiscard]] static std::uint64_t aligned_at(const std::uint64_t align,
                                                  const std::uint64_t offset) {
        return offset == 0 ? align : std::min(align, offset & (~offset + 1));
    }

    /// The alignment a value of `type` has in memory: LLVM's, which is C's for C data.
    [[nodiscard]] std::uint64_t abi_align(const type_id_t type) {
        return LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(m_module.get()), llvm_type(type));
    }

    /// Sets a load's or store's alignment to `align` where that's less than its type's own, as
    /// a packed Struct's Field's can be.
    LLVMValueRef with_align(LLVMValueRef access, const type_id_t type, const std::uint64_t align) {
        if (align < abi_align(type)) {
            LLVMSetAlignment(access, static_cast<unsigned>(align));
        }

        return access;
    }

    /// "fb.Point" in the IR, or "fb.(Int32, String)" for a tuple. A Struct never contains itself,
    /// so making its fields' types can't come back to it.
    LLVMTypeRef struct_type(const type_id_t type) {
        if (const auto found = m_struct_types.find(type); found != m_struct_types.end()) {
            return found->second;
        }

        if (is_struct(type) && laid_out_by_c(type)) {
            return c_struct_type(type, std::format("fb.{}", m_mir.types->qualified_name(type)));
        }

        std::vector<LLVMTypeRef> fields;
        for (const field_t& field : m_mir.types->get(type).fields) {
            fields.push_back(llvm_type(field.type));
        }

        const std::string name = std::format("fb.{}", m_mir.types->qualified_name(type));
        LLVMTypeRef result = LLVMStructCreateNamed(context(), name.c_str());
        LLVMStructSetBody(result, fields.data(), static_cast<unsigned>(fields.size()), 0);
        m_struct_types.emplace(type, result);
        return result;
    }

    function_ref_t declare(const char* name, LLVMTypeRef result,
                           std::vector<LLVMTypeRef> parameters) {
        LLVMTypeRef type = LLVMFunctionType(result, parameters.data(),
                                            static_cast<unsigned>(parameters.size()), 0);
        return { .type = type, .value = LLVMAddFunction(m_module.get(), name, type) };
    }

    /// The runtime library's functions; see runtime/include/fb/runtime.hpp.
    void declare_runtime() {
        LLVMTypeRef f32 = LLVMFloatTypeInContext(context());
        LLVMTypeRef f64 = LLVMDoubleTypeInContext(context());
        m_start = declare("fb_start", m_void, {});
        m_track_objects = declare("fb_track_objects", m_void, {});
        m_pool_finish = declare("fb_pool_finish", m_void, {});
        m_finish = declare("fb_finish", m_void, { m_ptr, m_i64 });
        m_retain = declare("fb_string_retain", m_void, { m_ptr });
        m_release = declare("fb_string_release", m_void, { m_ptr });
        m_concat = declare("fb_string_concat", m_ptr, { m_ptr, m_ptr, m_ptr });
        m_join = declare("fb_string_join", m_ptr, { m_ptr, m_i64, m_ptr });
        m_equal = declare("fb_string_equal", m_i32, { m_ptr, m_ptr });
        m_compare = declare("fb_string_compare", m_i32, { m_ptr, m_ptr });
        m_hash_string = declare("fb_string_hash", m_i64, { m_ptr });
        m_hash_integer = declare("fb_hash_integer", m_i64, { m_i64 });
        m_hash_float = declare("fb_hash_float", m_i64, { f64 });
        m_hash_object = declare("fb_hash_object", m_i64, { m_ptr });
        m_hash_combine = declare("fb_hash_combine", m_i64, { m_i64, m_i64 });
        m_string_chars = declare("fb_string_chars", m_void, { m_ptr, m_ptr });
        m_string_bytes = declare("fb_string_bytes", m_void, { m_ptr, m_ptr });
        m_from_int = declare("fb_string_from_int", m_ptr, { m_i64 });
        m_from_uint = declare("fb_string_from_uint", m_ptr, { m_i64 });
        m_from_float32 = declare("fb_string_from_float32", m_ptr, { f32 });
        m_from_float64 = declare("fb_string_from_float64", m_ptr, { f64 });
        m_from_bool = declare("fb_string_from_bool", m_ptr, { m_i32 });
        m_format_int = declare("fb_format_int", m_ptr, { m_i64, m_ptr });
        m_format_uint = declare("fb_format_uint", m_ptr, { m_i64, m_ptr });
        m_format_float = declare("fb_format_float", m_ptr, { f64, m_i32, m_ptr });
        m_format_text = declare("fb_format_text", m_ptr, { m_ptr, m_ptr, m_i32 });
        m_string_debug = declare("fb_string_debug", m_ptr, { m_ptr });
        m_char_debug = declare("fb_char_debug", m_ptr, { m_i32 });
        m_debug_object = declare("fb_debug_object", m_ptr, { m_ptr, m_i32 });
        m_debug_indent = declare("fb_debug_indent", m_ptr, { m_i32 });
        m_debug_begin = declare("fb_debug_begin", m_i32, {});
        m_debug_end = declare("fb_debug_end", m_i32, {});
        m_from_char = declare("fb_string_from_char", m_ptr, { m_i32 });
        m_power_int = declare("fb_power_int", m_i64, { m_i64, m_i64, m_i32, m_i32, m_ptr });
        m_power_uint = declare("fb_power_uint", m_i64, { m_i64, m_i64, m_i32, m_i32, m_ptr });
        m_cstring_new = declare("fb_cstring_new", m_ptr, { m_ptr });
        m_cstring_free = declare("fb_cstring_free", m_void, { m_ptr });
        m_string_from_cstring = declare("fb_string_from_cstring", m_ptr, { m_ptr });
        m_panic = declare("fb_panic", m_void, { m_ptr, m_ptr });
        m_panic_string = declare("fb_panic_string", m_void, { m_ptr, m_ptr });
        m_error_uncaught = declare("fb_error_uncaught", m_void, { m_ptr, m_ptr });
        m_error_thrown = declare("fb_error_thrown", m_void, { m_ptr, m_ptr });
        m_error_released = declare("fb_error_released", m_void, { m_ptr });
        m_object_new = declare("fb_object_new", m_ptr, { m_ptr });
        m_object_retain = declare("fb_object_retain", m_void, { m_ptr });
        m_object_release = declare("fb_object_release", m_void, { m_ptr });
        m_retain_weak = declare("fb_object_retain_weak", m_void, { m_ptr });
        m_release_weak = declare("fb_object_release_weak", m_void, { m_ptr });
        m_load_weak = declare("fb_object_load_weak", m_ptr, { m_ptr });
        m_discard = declare("fb_object_discard", m_void, { m_ptr });
        m_object_is = declare("fb_object_is", m_i32, { m_ptr, m_ptr });
        m_object_expect = declare("fb_object_expect", m_void, { m_ptr, m_ptr, m_ptr });
        m_interface_methods = declare("fb_interface_methods", m_ptr, { m_ptr, m_ptr });
        m_object_implements = declare("fb_object_implements", m_i32, { m_ptr, m_ptr });
        m_object_expect_implements =
            declare("fb_object_expect_implements", m_void, { m_ptr, m_ptr, m_ptr });
        m_mutex_lock = declare("fb_mutex_lock", m_void, { m_ptr, m_ptr });
        m_mutex_unlock = declare("fb_mutex_unlock", m_void, { m_ptr });
        m_task_start = declare("fb_task_start", m_void, { m_ptr });
        m_task_start_thread = declare("fb_task_start_thread", m_void, { m_ptr });
        m_task_wait = declare("fb_task_wait", m_void, { m_ptr });
        m_task_done = declare("fb_task_done", m_i32, { m_ptr });
        m_task_release = declare("fb_task_release", m_void, { m_ptr });
        m_parallel_for = declare("fb_parallel_closure", m_void, { m_i64, m_i64, m_ptr });
        m_channel_new = declare("fb_channel_new", m_ptr, { m_ptr, m_i64, m_i64, m_ptr });
        m_channel_send = declare("fb_channel_send", m_void, { m_ptr, m_ptr, m_ptr });
        m_channel_try_send = declare("fb_channel_try_send", m_i32, { m_ptr, m_ptr });
        m_channel_receive = declare("fb_channel_receive", m_i32, { m_ptr, m_ptr });
        m_channel_try_receive = declare("fb_channel_try_receive", m_i32, { m_ptr, m_ptr });
        m_channel_close = declare("fb_channel_close", m_void, { m_ptr });
        m_channel_closed = declare("fb_channel_closed", m_i32, { m_ptr });
        m_channel_take_left = declare("fb_channel_take_left", m_ptr, { m_ptr });
        m_channel_element = declare("fb_channel_element", m_ptr, { m_ptr, m_i64 });
        m_channel_free = declare("fb_channel_free", m_void, { m_ptr });
        m_task_begin = declare("fb_task_begin", m_void, { m_ptr });
        m_task_finish = declare("fb_task_finish", m_void, { m_ptr });
        m_await = declare("fb_await", m_void, { m_ptr, m_ptr, m_ptr });
        m_wait_tick = declare("fb_wait_tick", m_void, { m_ptr });
        m_wait_time = declare("fb_wait_time", m_void, { m_ptr, m_i64, m_i32 });
        m_scheduler_new = declare("fb_scheduler_new", m_ptr, { m_ptr });
        m_scheduler_run = declare("fb_scheduler_run", m_void, { m_ptr, m_ptr });
        m_scheduler_tick = declare("fb_scheduler_tick", m_void, { m_ptr, f64, m_ptr });
        m_scheduler_step = declare("fb_scheduler_step", m_void, { m_ptr });
        m_scheduler_idle = declare("fb_scheduler_idle", m_i32, { m_ptr });
        m_scheduler_main = declare("fb_scheduler_main", m_ptr, { m_ptr });
        m_scheduler_current = declare("fb_scheduler_current", m_ptr, { m_ptr });
        m_scheduler_time = declare("fb_scheduler_time", m_i64, { m_ptr });
        m_scheduler_free = declare("fb_scheduler_free", m_void, { m_ptr });
        m_coroutine_alloc = declare("fb_coroutine_alloc", m_ptr, { m_i64 });
        m_coroutine_free = declare("fb_coroutine_free", m_void, { m_ptr });
        m_scheduler_finish = declare("fb_scheduler_finish", m_void, {});
        m_thread_local_added = declare("fb_thread_local_added", m_void, { m_ptr });
        m_thread_local_making = declare("fb_thread_local_making", m_void, {});
        m_thread_local_made = declare("fb_thread_local_made", m_void, {});
        m_thread_locals_release = declare("fb_thread_locals_release", m_void, {});
        m_array_new = declare("fb_array_new", m_ptr, { m_ptr, m_i64, m_i64 });
        m_array_push = declare("fb_array_push", m_ptr, { m_ptr, m_i64, m_ptr });
        m_array_insert = declare("fb_array_insert", m_ptr, { m_ptr, m_i64, m_i64, m_ptr });
        m_array_remove = declare("fb_array_remove", m_void, { m_ptr, m_i64, m_i64 });
        m_array_clear = declare("fb_array_clear", m_void, { m_ptr });
        m_array_clone = declare("fb_array_clone", m_ptr, { m_ptr, m_i64 });
        m_array_reserve = declare("fb_array_reserve", m_void, { m_ptr, m_i64, m_i64, m_ptr });
        m_array_trim = declare("fb_array_trim", m_void, { m_ptr, m_i64 });
        m_array_slice = declare("fb_array_slice", m_ptr, { m_ptr, m_i64, m_i64, m_i64 });
        m_array_resize =
            declare("fb_array_resize", m_i64, { m_ptr, m_i64, m_i64, m_ptr, m_i32, m_ptr });
        m_array_free = declare("fb_array_free", m_void, { m_ptr });
        m_index_out_of_range = declare("fb_index_out_of_range", m_void, { m_i64, m_i64, m_ptr });
        m_unsigned_index_out_of_range =
            declare("fb_unsigned_index_out_of_range", m_void, { m_i64, m_i64, m_ptr });
    }

    /// An fb_class_t, with a Method table of type `table`: its name and full name, its objects'
    /// size, its destroy, release, and visit, its count of objects, its Interfaces and their
    /// count, and the Class it extends.
    LLVMTypeRef class_type(LLVMTypeRef table) {
        std::array<LLVMTypeRef, 13> fields{
            m_ptr, m_ptr, m_i64,        // name, full_name, size
            m_ptr, m_ptr, m_ptr, m_ptr, // destroy, release, visit, debug
            m_i64, m_ptr, m_i64,        // live, interfaces, interface_count
            m_i64, m_ptr, table,        // shared, base, methods
        };
        return LLVMStructTypeInContext(context(), fields.data(),
                                       static_cast<unsigned>(fields.size()), 0);
    }

    /// Where the Method table is in an fb_class_t.
    static constexpr unsigned methods_field = 12;

    /// How the runtime's messages show a type when another they show has the same name: with
    /// each module first, the main module's too.
    [[nodiscard]] std::string full_name(const type_id_t type) const {
        return m_mir.types->qualified_name(type, m_mir.main_module);
    }

    /// An Interface's fb_interface_t, made the first time it's needed.
    LLVMValueRef interface_info(const type_id_t interface) {
        if (const auto found = m_interfaces.find(interface); found != m_interfaces.end()) {
            return found->second;
        }

        std::array<LLVMValueRef, 2> names{
            c_string(std::string(m_mir.types->name(interface))),
            c_string(full_name(interface)),
        };
        LLVMValueRef value = LLVMConstStructInContext(context(), names.data(),
                                                      static_cast<unsigned>(names.size()), 0);
        // A declared Interface's name has no parentheses, so the built-in Object's is its own.
        const std::string name = interface == m_mir.object ? std::string("(Object)")
                                                           : m_mir.types->qualified_name(interface);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(value),
                                            std::format("fb.{}.interface", name).c_str());
        LLVMSetInitializer(global, value);
        LLVMSetGlobalConstant(global, 1);
        set_linkage(global,
                    shared_type(interface) ? mir_linkage_t::SHARED : mir_linkage_t::INTERNAL);
        return m_interfaces[interface] = global;
    }

    /// A function as an Interface's table holds it: itself, or for a @PanicsAtCaller one, which
    /// a call through the Interface gives no place, a function that calls it with none.
    LLVMValueRef without_place(const function_id_t id) {
        const mir_function_t& function = m_mir.functions[index(id)];
        const function_ref_t& declared = m_functions[index(id)];
        if (!function.panics_at_caller) {
            return declared.value;
        }

        if (const auto found = m_placeless.find(id); found != m_placeless.end()) {
            return found->second;
        }

        std::vector<LLVMTypeRef> parameters(LLVMCountParamTypes(declared.type));
        LLVMGetParamTypes(declared.type, parameters.data());
        parameters.pop_back();
        LLVMTypeRef type = LLVMFunctionType(LLVMGetReturnType(declared.type), parameters.data(),
                                            static_cast<unsigned>(parameters.size()), 0);
        const std::string name = std::format("fb.{} without its place", function.name);
        LLVMValueRef thunk = LLVMAddFunction(m_module.get(), name.c_str(), type);
        LLVMSetLinkage(thunk, LLVMInternalLinkage);
        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder());
        LLVMValueRef outer = std::exchange(m_llvm_function, thunk);
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), thunk, "entry"));
        std::vector<LLVMValueRef> arguments;
        arguments.reserve(parameters.size() + 1);
        for (unsigned i = 0; i < parameters.size(); ++i) {
            arguments.push_back(LLVMGetParam(thunk, i));
        }

        arguments.push_back(LLVMConstNull(m_ptr));
        LLVMValueRef result = call(declared, std::move(arguments));
        if (LLVMGetTypeKind(LLVMGetReturnType(type)) == LLVMVoidTypeKind) {
            LLVMBuildRetVoid(builder());
        } else {
            LLVMBuildRet(builder(), result);
        }

        m_llvm_function = outer;
        if (current != nullptr) {
            LLVMPositionBuilderAtEnd(builder(), current);
        }

        m_placeless.emplace(id, thunk);
        return thunk;
    }

    /// A Class's fb_implementation_t for each Interface its objects implement, each with a table
    /// of its own, and how many there are.
    std::pair<LLVMValueRef, LLVMValueRef> implementations(const mir_class_t& info) {
        if (info.interfaces.empty()) {
            return { LLVMConstNull(m_ptr), LLVMConstInt(m_i64, 0, 0) };
        }

        const std::string name = m_mir.types->qualified_name(info.type);
        std::vector<LLVMValueRef> entries;
        for (const mir_implementation_t& implementation : info.interfaces) {
            std::vector<LLVMValueRef> methods;
            methods.reserve(implementation.methods.size());
            for (const function_id_t method : implementation.methods) {
                methods.push_back(without_place(method));
            }

            LLVMValueRef table_value = LLVMConstArray2(m_ptr, methods.data(), methods.size());
            LLVMValueRef table =
                LLVMAddGlobal(m_module.get(), LLVMTypeOf(table_value),
                              std::format("fb.{}.{}.methods", name,
                                          m_mir.types->qualified_name(implementation.interface))
                                  .c_str());
            LLVMSetInitializer(table, table_value);
            LLVMSetGlobalConstant(table, 1);
            LLVMSetLinkage(table, LLVMInternalLinkage);
            std::array<LLVMValueRef, 2> entry{ interface_info(implementation.interface), table };
            entries.push_back(LLVMConstStructInContext(context(), entry.data(),
                                                       static_cast<unsigned>(entry.size()), 0));
        }

        std::array<LLVMTypeRef, 2> entry_fields{ m_ptr, m_ptr };
        LLVMTypeRef entry_type = LLVMStructTypeInContext(
            context(), entry_fields.data(), static_cast<unsigned>(entry_fields.size()), 0);
        LLVMValueRef list_value = LLVMConstArray2(entry_type, entries.data(), entries.size());
        LLVMValueRef list = LLVMAddGlobal(m_module.get(), LLVMTypeOf(list_value),
                                          std::format("fb.{}.interfaces", name).c_str());
        LLVMSetInitializer(list, list_value);
        LLVMSetGlobalConstant(list, 1);
        LLVMSetLinkage(list, LLVMInternalLinkage);
        return { list, LLVMConstInt(m_i64, entries.size(), 0) };
    }

    /// A function only this module calls.
    function_ref_t declare_internal(const std::string& name, LLVMTypeRef result,
                                    std::vector<LLVMTypeRef> parameters) {
        const function_ref_t declared = declare(name.c_str(), result, std::move(parameters));
        LLVMSetLinkage(declared.value, LLVMInternalLinkage);
        return declared;
    }

    /// Whether a Class, or a Class it extends, has a Destroy().
    [[nodiscard]] bool has_destroy(const type_id_t type) const {
        for (type_id_t current = type; current != type_id_t::INVALID;
             current = m_mir.types->get(current).base) {
            if (m_mir.classes[m_class_index.at(current)].destroy) {
                return true;
            }
        }

        return false;
    }

    /// Each Class's fb_class_t. Its functions are declared here, and generate_class_functions()
    /// fills them in. The runtime counts the Class's objects in it, and its Method table follows.
    /// Every Class's global is made before any is filled in, since they refer to each other.
    void declare_classes() {
        for (std::size_t i = 0; i < m_mir.classes.size(); ++i) {
            const mir_class_t& info = m_mir.classes[i];
            m_class_index.emplace(info.type, i);
            LLVMTypeRef type = class_type(LLVMArrayType2(m_ptr, info.methods.size()));
            const std::string name =
                std::format("fb.{}.class", m_mir.types->qualified_name(info.type));
            LLVMValueRef global = LLVMAddGlobal(m_module.get(), type, name.c_str());
            set_linkage(global,
                        shared_type(info.type) ? mir_linkage_t::SHARED : mir_linkage_t::INTERNAL);
            m_classes.emplace(info.type, global);
        }

        for (const mir_class_t& info : m_mir.classes) {
            const std::string name = m_mir.types->qualified_name(info.type);
            class_functions_t functions{
                .release = declare_internal(std::format("fb.{}.release", name), m_void, { m_ptr }),
                .visit = declare_internal(std::format("fb.{}.visit", name), m_void,
                                          { m_ptr, m_ptr, m_ptr }),
            };
            if (has_destroy(info.type)) {
                functions.destroy =
                    declare_internal(std::format("fb.{}.destroy", name), m_void, { m_ptr });
            }

            std::vector<LLVMValueRef> methods;
            methods.reserve(info.methods.size());
            for (const function_id_t method : info.methods) {
                methods.push_back(m_functions[index(method)].value);
            }

            const type_id_t base = m_mir.types->get(info.type).base;
            LLVMValueRef extended =
                base != type_id_t::INVALID ? m_classes.at(base) : LLVMConstNull(m_ptr);
            LLVMSetInitializer(
                m_classes.at(info.type),
                class_value(info.type, LLVMSizeOf(object_type(info.type)), functions.destroy,
                            functions.release, functions.visit, info.debug, implementations(info),
                            extended, std::move(methods),
                            m_mir.types->get(info.type).shared || is_task(info.type)));
            m_class_functions.push_back(functions);
        }
    }

    /// The fb_class_t's value of `type`, with no objects counted yet. `destroy` is nullopt for a
    /// Class without a Destroy() in its line, and `base` is null for one that extends nothing.
    /// `interfaces` is its list of fb_implementation_t and their count. A Shared Class's objects
    /// count their owners atomically.
    LLVMValueRef class_value(const type_id_t type, LLVMValueRef size,
                             const std::optional<function_ref_t>& destroy,
                             const function_ref_t& release, const function_ref_t& visit,
                             const std::optional<function_id_t> debug,
                             const std::pair<LLVMValueRef, LLVMValueRef>& interfaces,
                             LLVMValueRef base, std::vector<LLVMValueRef> methods,
                             const bool shared = false) {
        std::array<LLVMValueRef, 13> values{
            c_string(std::string(m_mir.types->name(type))),
            c_string(full_name(type)),
            size,
            destroy ? destroy->value : LLVMConstNull(m_ptr),
            release.value,
            visit.value,
            debug ? m_functions[index(*debug)].value : LLVMConstNull(m_ptr),
            LLVMConstInt(m_i64, 0, 0),
            interfaces.first,
            interfaces.second,
            LLVMConstInt(m_i64, shared ? 1 : 0, 0),
            base,
            LLVMConstArray2(m_ptr, methods.data(), methods.size()),
        };
        return LLVMConstStructInContext(context(), values.data(),
                                        static_cast<unsigned>(values.size()), 0);
    }

    /// Whether the zero of `type` holds a null where the type promises an object: a Class's,
    /// Interface's, T[]'s, function value's, Task's, Channel's, or Scheduler's, alone or in a
    /// Struct, tuple, fixed array, or Mutex. A T?'s zero is Null, and a Weak<T>'s is gone.
    [[nodiscard]] bool holds_null_object(const type_id_t type) const {
        if (is_object(type) || is_array(type)) {
            return true;
        }

        const type_t& info = m_mir.types->get(type);
        if (info.kind == type_kind_t::FIXED_ARRAY) {
            return holds_null_object(info.inner);
        }

        if (info.kind != type_kind_t::STRUCT && info.kind != type_kind_t::TUPLE &&
            info.kind != type_kind_t::MUTEX) {
            return false;
        }

        return std::ranges::any_of(
            info.fields, [&](const field_t& field) { return holds_null_object(field.type); });
    }

    /// Globals start out holding their `initial` value. Like functions, their names get an "fb."
    /// prefix.
    void declare_globals() {
        for (const global_t& global : m_mir.globals) {
            const std::string name = std::format("fb.{}", global.name);
            LLVMValueRef value =
                LLVMAddGlobal(m_module.get(), llvm_type(global.type), name.c_str());
            // A prebuilt library's binary has its own.
            if (global.linkage != mir_linkage_t::IMPORTED) {
                LLVMSetInitializer(value, global.initial ? constant(*global.initial)
                                                         : zero_constant(global.type));
            }

            set_linkage(value, global.linkage);
            m_globals.push_back(value);
            m_thread_states.push_back(global.is_thread_local ? declare_thread_local(global, value)
                                                             : nullptr);

            // Release builds check only a Global whose zero holds a null object, whose use would
            // crash; any other zero is a value of its type, which they read, as they let
            // overflow wrap.
            LLVMValueRef flag = nullptr;
            if ((checked() || holds_null_object(global.type)) && global.set_in_main) {
                const std::string flag_name = std::format("fb.ready.{}", global.name);
                flag = LLVMAddGlobal(m_module.get(), m_i32, flag_name.c_str());
                LLVMSetInitializer(flag, LLVMConstInt(m_i32, 0, 0));
                set_linkage(flag, global.linkage);
            }

            m_ready.push_back(flag);
        }
    }

    /// A ThreadLocal Global's LLVM global, which each thread has its own of, and its state, which
    /// it gives.
    LLVMValueRef declare_thread_local(const global_t& global, LLVMValueRef value) {
        LLVMSetThreadLocal(value, 1);
        const std::string state_name = std::format("fb.state.{}", global.name);
        LLVMValueRef state = LLVMAddGlobal(m_module.get(), m_i32, state_name.c_str());
        if (global.linkage != mir_linkage_t::IMPORTED) {
            LLVMSetInitializer(state, LLVMConstInt(m_i32, 0, 0));
        }

        set_linkage(state, global.linkage);
        LLVMSetThreadLocal(state, 1);
        return state;
    }

    /// Each ThreadLocal Global's functions, declared once the MIR functions are, which the
    /// one that makes the thread's own calls for its initializer.
    void declare_thread_local_functions() {
        for (const global_t& global : m_mir.globals) {
            std::optional<function_ref_t> maker;
            std::optional<function_ref_t> releaser;
            if (global.is_thread_local) {
                const std::string make = std::format("fb.make.{}", global.name);
                maker = declare(make.c_str(), m_void, {});
                set_linkage(maker->value, global.linkage);
                if (m_mir.types->has_references(global.type)) {
                    const std::string release = std::format("fb.release.{}", global.name);
                    releaser = declare(release.c_str(), m_void, {});
                    set_linkage(releaser->value, global.linkage);
                }
            }

            m_thread_makers.push_back(maker);
            m_thread_releasers.push_back(releaser);
        }
    }

    /// What makes a thread's own ThreadLocal Global: its initializer runs, while its state says
    /// so, and one that holds references is handed to the runtime, which runs what releases it
    /// as the thread ends, the last made first. What releases it says so first, so a Destroy
    /// that then uses it panics.
    void generate_thread_local_functions() {
        for (std::size_t i = 0; i < m_mir.globals.size(); ++i) {
            // Only a ThreadLocal Global has a maker, and a prebuilt library's binary has its own.
            const std::optional<function_ref_t>& maker = m_thread_makers[i];
            if (!maker || m_mir.globals[i].linkage == mir_linkage_t::IMPORTED) {
                continue;
            }

            const global_t& global = m_mir.globals[i];
            LLVMValueRef state = m_thread_states[i];
            LLVMPositionBuilderAtEnd(
                builder(), LLVMAppendBasicBlockInContext(context(), maker->value, "entry"));
            LLVMBuildStore(builder(), LLVMConstInt(m_i32, making, 0), state);
            // The runtime keeps a worker's waits from running its older jobs meanwhile.
            if (global.initializer) {
                call(m_thread_local_making, {});
                call(m_functions[index(*global.initializer)], {});
                call(m_thread_local_made, {});
            }

            LLVMBuildStore(builder(), LLVMConstInt(m_i32, ready, 0), state);
            if (const std::optional<function_ref_t>& releaser = m_thread_releasers[i]) {
                call(m_thread_local_added, { releaser->value });
            }

            LLVMBuildRetVoid(builder());
            if (const std::optional<function_ref_t>& releaser = m_thread_releasers[i]) {
                LLVMPositionBuilderAtEnd(
                    builder(), LLVMAppendBasicBlockInContext(context(), releaser->value, "entry"));
                LLVMBuildStore(builder(), LLVMConstInt(m_i32, released, 0), state);
                let_go(m_globals[i], global.type);
                LLVMBuildRetVoid(builder());
            }
        }
    }

    /// Names get an "fb." prefix, so they can't clash with C functions like the runtime's.
    void declare_functions() {
        for (const mir_function_t& function : m_mir.functions) {
            if (function.external) {
                m_functions.push_back(declare_extern(function, *function.external));
                continue;
            }

            std::vector<LLVMTypeRef> parameters;
            for (std::size_t i = 0; i < function.parameter_count; ++i) {
                const local_t& parameter = function.locals[i];
                parameters.push_back(parameter.by_ref ? m_ptr : llvm_type(parameter.type));
            }

            // A @PanicsAtCaller function takes its call's fb_location_t last.
            if (function.panics_at_caller) {
                parameters.push_back(m_ptr);
            }

            // An Async Function's code is a coroutine, which gives its handle.
            const std::string name = "fb." + function.name;
            const function_ref_t declared =
                declare(name.c_str(), function.is_async ? m_ptr : llvm_type(function.return_type),
                        std::move(parameters));
            set_linkage(declared.value, function.linkage);
            if (function.is_async) {
                constexpr std::string_view coroutine = "presplitcoroutine";
                const unsigned kind =
                    LLVMGetEnumAttributeKindForName(coroutine.data(), coroutine.size());
                LLVMAddAttributeAtIndex(declared.value,
                                        static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex),
                                        LLVMCreateEnumAttribute(context(), kind, 0));
            }
            if (function.is_inline) {
                constexpr std::string_view always = "alwaysinline";
                const unsigned kind = LLVMGetEnumAttributeKindForName(always.data(), always.size());
                LLVMAddAttributeAtIndex(declared.value,
                                        static_cast<LLVMAttributeIndex>(LLVMAttributeFunctionIndex),
                                        LLVMCreateEnumAttribute(context(), kind, 0));
            }

            m_functions.push_back(declared);
        }
    }

    /// An Extern Function's declaration under its symbol, which the runtime or C code defines,
    /// or the one the runtime's functions have already. Both conventions extend small integers
    /// and Bools as clang does, since the runtime is C code built for the target too.
    function_ref_t declare_extern(const mir_function_t& function, const mir_extern_t& external) {
        const bool structs =
            external.c_abi &&
            (is_struct(function.return_type) ||
             std::ranges::any_of(std::span(function.locals).first(function.parameter_count),
                                 [this](const local_t& parameter) {
                                     return !parameter.by_ref && is_struct(parameter.type);
                                 }));
        if (structs) {
            return declare_c_structs(function, external);
        }

        std::vector<LLVMTypeRef> parameters;
        for (std::size_t i = 0; i < function.parameter_count; ++i) {
            const local_t& parameter = function.locals[i];
            parameters.push_back(parameter.by_ref ? m_ptr : llvm_type(parameter.type));
        }

        LLVMTypeRef type = LLVMFunctionType(llvm_type(function.return_type), parameters.data(),
                                            static_cast<unsigned>(parameters.size()), 0);
        if (LLVMValueRef found = LLVMGetNamedFunction(m_module.get(), external.symbol.c_str())) {
            return { .type = type, .value = found };
        }

        LLVMValueRef value = LLVMAddFunction(m_module.get(), external.symbol.c_str(), type);
        extend_for_c(value, 0, function.return_type);
        for (std::size_t i = 0; i < function.parameter_count; ++i) {
            if (!function.locals[i].by_ref) {
                extend_for_c(value, static_cast<unsigned>(i + 1), function.locals[i].type);
            }
        }

        return { .type = type, .value = value };
    }

    /// How a Struct goes by the target's C ABI, as an argument taking `registers`, or as the
    /// result.
    c_struct_abi_t struct_abi(const type_id_t type, const bool result, c_registers_t& registers) {
        if (c_abi_of(m_triple) == c_abi_t::OTHER) {
            m_unsupported = std::format(
                "a Struct goes to and from C by value only on x86-64 and AArch64 yet, not on {}",
                m_triple);
        }

        c_struct_abi_t abi{
            .passing = classify(c_layout(*m_mir.types, type, m_integers), c_abi_of(m_triple),
                                result, registers),
        };
        for (std::size_t i = 0; i < abi.passing.pieces.size(); ++i) {
            abi.offsets.push_back(8 * i);
        }

        return abi;
    }

    /// The LLVM type of one piece a Struct goes in.
    [[nodiscard]] LLVMTypeRef piece_type(const c_piece_t& piece) const {
        switch (piece.part) {
        case c_part_t::INTEGER:
            return LLVMIntTypeInContext(context(), static_cast<unsigned>(piece.size * 8));
        case c_part_t::FLOAT:
            return LLVMFloatTypeInContext(context());
        case c_part_t::DOUBLE:
            return LLVMDoubleTypeInContext(context());
        case c_part_t::TWO_FLOATS:
            return LLVMVectorType(LLVMFloatTypeInContext(context()), 2);
        }

        std::unreachable();
    }

    /// The LLVM types a Struct's pieces go as: each its own, or one array of them all, which
    /// AArch64 keeps in consecutive registers.
    [[nodiscard]] std::vector<LLVMTypeRef> pieces_types(const c_passing_t& passing) const {
        if (passing.together) {
            return { LLVMArrayType2(piece_type(passing.pieces.front()), passing.pieces.size()) };
        }

        std::vector<LLVMTypeRef> types;
        types.reserve(passing.pieces.size());
        for (const c_piece_t& piece : passing.pieces) {
            types.push_back(piece_type(piece));
        }

        return types;
    }

    /// An attribute like "sret" or "byval" that holds a type, or "align" with a number.
    void add_type_attribute(LLVMValueRef function, const LLVMAttributeIndex index,
                            const std::string_view name, LLVMTypeRef type) {
        const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
        LLVMAddAttributeAtIndex(function, index, LLVMCreateTypeAttribute(context(), kind, type));
    }

    void add_align(LLVMValueRef function, const LLVMAttributeIndex index,
                   const std::uint64_t align) {
        constexpr std::string_view name = "align";
        const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
        LLVMAddAttributeAtIndex(function, index, LLVMCreateEnumAttribute(context(), kind, align));
    }

    /// An Extern Function's shape as C sees it.
    [[nodiscard]] static c_shape_t shape_of(const mir_function_t& function) {
        c_shape_t shape{ .result = function.return_type };
        for (std::size_t i = 0; i < function.parameter_count; ++i) {
            shape.parameters.push_back(function.locals[i].type);
            shape.by_ref.push_back(function.locals[i].by_ref);
        }

        return shape;
    }

    /// A Callback's shape, whose parameters C passes by value.
    [[nodiscard]] c_shape_t shape_of_callback(const type_id_t callback) const {
        const type_t& info = m_mir.types->get(callback);
        return {
            .result = info.inner,
            .parameters = info.parameters,
            .by_ref = std::vector<bool>(info.parameters.size(), false),
        };
    }

    /// Whether a shape takes or gives a Struct by value, which the C ABI passes its own way.
    [[nodiscard]] bool has_structs(const c_shape_t& shape) const {
        if (is_struct(shape.result)) {
            return true;
        }

        for (std::size_t i = 0; i < shape.parameters.size(); ++i) {
            if (!shape.by_ref[i] && is_struct(shape.parameters[i])) {
                return true;
            }
        }

        return false;
    }

    /// The LLVM function type of a shape that takes or gives a Struct by value, as clang
    /// declares the C: a Struct in registers as its pieces, through a pointer to a copy, or in
    /// memory, byval for an argument and sret for the result. Scalars take registers before and
    /// after. `signature` gets how each Struct goes.
    LLVMTypeRef c_struct_function_type(const c_shape_t& shape, c_signature_t& signature) {
        c_registers_t registers;
        std::vector<LLVMTypeRef> parameters;
        LLVMTypeRef result = llvm_type(shape.result);
        if (is_struct(shape.result)) {
            signature.result = struct_abi(shape.result, true, registers);
            if (signature.result->passing.pass == c_pass_t::MEMORY) {
                parameters.push_back(m_ptr);
                registers.integers = registers.integers > 0 ? registers.integers - 1 : 0;
                result = m_void;
            } else {
                std::vector<LLVMTypeRef> pieces = pieces_types(signature.result->passing);
                result = pieces.size() == 1
                             ? pieces.front()
                             : LLVMStructTypeInContext(context(), pieces.data(),
                                                       static_cast<unsigned>(pieces.size()), 0);
            }
        }

        for (std::size_t i = 0; i < shape.parameters.size(); ++i) {
            const type_id_t type = shape.parameters[i];
            if (shape.by_ref[i] || !is_struct(type)) {
                // A scalar takes a register of its kind, while one is left.
                unsigned& left =
                    !shape.by_ref[i] && is_float(type) ? registers.sse : registers.integers;
                left = left > 0 ? left - 1 : 0;
                parameters.push_back(shape.by_ref[i] ? m_ptr : llvm_type(type));
                signature.parameters.emplace_back();
                continue;
            }

            const c_struct_abi_t abi = struct_abi(type, false, registers);
            if (abi.passing.pass == c_pass_t::DIRECT) {
                std::ranges::copy(pieces_types(abi.passing), std::back_inserter(parameters));
            } else {
                parameters.push_back(m_ptr);
            }

            signature.parameters.emplace_back(abi);
        }

        return LLVMFunctionType(result, parameters.data(), static_cast<unsigned>(parameters.size()),
                                0);
    }

    /// The attributes clang gives a function of a shape that takes or gives a Struct by value,
    /// or a call of one, each by `add` at its index: sret, byval, their alignments, and C's
    /// extension of a scalar.
    void add_c_attributes(const c_shape_t& shape, const c_signature_t& signature,
                          const std::function<void(unsigned, LLVMAttributeRef)>& add) {
        const auto typed = [this](const std::string_view name, const type_id_t type) {
            const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
            return LLVMCreateTypeAttribute(context(), kind, llvm_type(type));
        };
        const auto aligned = [this](const std::uint64_t align) {
            constexpr std::string_view name = "align";
            const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
            return LLVMCreateEnumAttribute(context(), kind, align);
        };
        const auto extend = [this, &add](const unsigned index, const type_id_t type) {
            if (const std::string_view name = c_extension(type); !name.empty()) {
                const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
                add(index, LLVMCreateEnumAttribute(context(), kind, 0));
            }
        };

        unsigned index = 1;
        if (signature.result && signature.result->passing.pass == c_pass_t::MEMORY) {
            add(index, typed("sret", shape.result));
            add(index, aligned(c_layout(*m_mir.types, shape.result, m_integers).align));
            ++index;
        } else if (!signature.result) {
            extend(0, shape.result);
        }

        for (std::size_t i = 0; i < shape.parameters.size(); ++i) {
            const std::optional<c_struct_abi_t>& abi = signature.parameters[i];
            if (!abi) {
                if (!shape.by_ref[i]) {
                    extend(index, shape.parameters[i]);
                }

                ++index;
            } else if (abi->passing.pass == c_pass_t::DIRECT) {
                index += static_cast<unsigned>(pieces_types(abi->passing).size());
            } else {
                // A SysV argument in memory takes eightbytes of the stack, as clang has it.
                if (abi->passing.pass == c_pass_t::MEMORY) {
                    add(index, typed("byval", shape.parameters[i]));
                    add(index,
                        aligned(std::max<std::uint64_t>(
                            c_layout(*m_mir.types, shape.parameters[i], m_integers).align, 8)));
                }

                ++index;
            }
        }
    }

    /// An Extern Function that takes or gives a Struct by value, declared as the C ABI has it.
    function_ref_t declare_c_structs(const mir_function_t& function, const mir_extern_t& external) {
        const c_shape_t shape = shape_of(function);
        c_signature_t signature;
        LLVMTypeRef type = c_struct_function_type(shape, signature);
        m_c_signatures[m_functions.size()] = signature;
        if (LLVMValueRef found = LLVMGetNamedFunction(m_module.get(), external.symbol.c_str())) {
            return { .type = type, .value = found };
        }

        LLVMValueRef value = LLVMAddFunction(m_module.get(), external.symbol.c_str(), type);
        add_c_attributes(shape, signature, [value](const unsigned index, LLVMAttributeRef made) {
            LLVMAddAttributeAtIndex(value, index, made);
        });
        return { .type = type, .value = value };
    }

    /// Memory for a Struct of `type` in the entry block, aligned for the C ABI's 8-byte pieces, and
    /// at least 16 bytes, since AArch64 reads a Struct of 12 bytes as two i64s, and one of 4 as an
    /// i64.
    LLVMValueRef entry_alloca(const type_id_t type) {
        const std::uint64_t size =
            std::max<std::uint64_t>(c_layout(*m_mir.types, type, m_integers).size, 16);
        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder());
        LLVMPositionBuilderAtEnd(builder(), m_entry); // it has no terminator until the end
        LLVMValueRef slot = LLVMBuildAlloca(
            builder(), LLVMArrayType2(LLVMInt8TypeInContext(context()), (size + 7) / 8 * 8),
            "c_struct");
        LLVMSetAlignment(slot, 16);
        LLVMPositionBuilderAtEnd(builder(), current);
        return slot;
    }

    /// A call's arguments by `signature`: a Struct as its pieces, or a pointer to a copy of it,
    /// and the result's memory first when it comes back in memory.
    c_arguments_t pass_to_c(const c_signature_t& signature, const type_id_t result,
                            const std::span<const c_argument_t> arguments) {
        c_arguments_t passed;
        if (signature.result && signature.result->passing.pass == c_pass_t::MEMORY) {
            passed.result_memory = entry_alloca(result);
            passed.values.push_back(passed.result_memory);
        }

        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const c_argument_t& argument = arguments[i];
            const std::optional<c_struct_abi_t>& abi = signature.parameters[i];
            if (argument.by_ref || !abi) {
                passed.values.push_back(argument.value);
                continue;
            }

            LLVMValueRef copy = entry_alloca(argument.type);
            LLVMBuildStore(builder(), argument.value, copy);
            if (abi->passing.pass != c_pass_t::DIRECT) {
                passed.values.push_back(copy);
                continue;
            }

            // Pieces that go together are one array, the Struct's bytes from its start.
            if (abi->passing.together) {
                passed.values.push_back(
                    LLVMBuildLoad2(builder(), pieces_types(abi->passing).front(), copy, ""));
                continue;
            }

            for (std::size_t k = 0; k < abi->passing.pieces.size(); ++k) {
                LLVMValueRef offset = LLVMConstInt(m_i64, abi->offsets[k], 0);
                LLVMValueRef at = LLVMBuildGEP2(builder(), LLVMInt8TypeInContext(context()), copy,
                                                &offset, 1, "");
                passed.values.push_back(
                    LLVMBuildLoad2(builder(), piece_type(abi->passing.pieces[k]), at, ""));
            }
        }

        return passed;
    }

    /// What a call by `signature` made, as fb's value of `result_type`: the Struct from its
    /// memory, or from its pieces.
    LLVMValueRef from_c(LLVMValueRef made, const c_signature_t& signature,
                        const type_id_t result_type, LLVMValueRef result_memory) {
        if (result_memory != nullptr) {
            return LLVMBuildLoad2(builder(), llvm_type(result_type), result_memory, "");
        }

        if (!signature.result) {
            return made;
        }

        // The pieces go back into the Struct's bytes, an array of them at its start.
        LLVMValueRef back = entry_alloca(result_type);
        const std::vector<c_piece_t>& pieces = signature.result->passing.pieces;
        if (signature.result->passing.together) {
            LLVMBuildStore(builder(), made, back);
            return LLVMBuildLoad2(builder(), llvm_type(result_type), back, "");
        }

        for (std::size_t k = 0; k < pieces.size(); ++k) {
            LLVMValueRef piece =
                pieces.size() == 1
                    ? made
                    : LLVMBuildExtractValue(builder(), made, static_cast<unsigned>(k), "");
            LLVMValueRef offset = LLVMConstInt(m_i64, signature.result->offsets[k], 0);
            LLVMValueRef at =
                LLVMBuildGEP2(builder(), LLVMInt8TypeInContext(context()), back, &offset, 1, "");
            LLVMBuildStore(builder(), piece, at);
        }

        return LLVMBuildLoad2(builder(), llvm_type(result_type), back, "");
    }

    /// A call of an Extern Function that takes or gives a Struct by value, by `signature`.
    LLVMValueRef call_c_structs(const function_ref_t& function, const c_signature_t& signature,
                                const call_t& node) {
        std::vector<c_argument_t> arguments;
        arguments.reserve(node.arguments.size());
        for (const call_argument_t& argument : node.arguments) {
            if (argument.by_ref) {
                arguments.push_back({
                    .value = address_of(std::get<place_t>(argument.value)),
                    .by_ref = true,
                });
            } else {
                arguments.push_back({
                    .value = value_of(argument.value),
                    .type = type_of(argument.value),
                });
            }
        }

        const type_id_t result_type = m_mir.functions[index(node.function)].return_type;
        c_arguments_t passed = pass_to_c(signature, result_type, arguments);
        LLVMValueRef made = call(function, std::move(passed.values));
        // The call says what's byval and sret too, as clang's does.
        const unsigned byval = LLVMGetEnumAttributeKindForName("byval", 5);
        unsigned position = passed.result_memory != nullptr ? 2 : 1;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const std::optional<c_struct_abi_t>& abi = signature.parameters[i];
            if (arguments[i].by_ref || !abi) {
                ++position;
            } else if (abi->passing.pass == c_pass_t::DIRECT) {
                position += static_cast<unsigned>(pieces_types(abi->passing).size());
            } else {
                if (abi->passing.pass == c_pass_t::MEMORY) {
                    LLVMAddCallSiteAttribute(
                        made, position,
                        LLVMCreateTypeAttribute(context(), byval, llvm_type(arguments[i].type)));
                }

                ++position;
            }
        }

        if (passed.result_memory != nullptr) {
            const unsigned kind = LLVMGetEnumAttributeKindForName("sret", 4);
            LLVMAddCallSiteAttribute(
                made, 1, LLVMCreateTypeAttribute(context(), kind, llvm_type(result_type)));
        }

        return from_c(made, signature, result_type, passed.result_memory);
    }

    /// C passes a Bool extended to a register with zeros, and on x86-64 outside Windows and on
    /// Apple's targets, an integer narrower than 32 bits too, with zeros for an unsigned one and
    /// its sign for a signed one; Windows leaves those as they are, and AArch64 outside Apple's
    /// targets a Bool too, as clang does. `index` is 0 for the result, and from 1 for the
    /// parameters.
    void extend_for_c(LLVMValueRef function, const unsigned index, const type_id_t type) {
        if (const std::string_view name = c_extension(type); !name.empty()) {
            const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
            LLVMAddAttributeAtIndex(function, index, LLVMCreateEnumAttribute(context(), kind, 0));
        }
    }

    /// The same, for a call through a Callback.
    void extend_call_for_c(LLVMValueRef call, const unsigned index, const type_id_t type) {
        if (const std::string_view name = c_extension(type); !name.empty()) {
            const unsigned kind = LLVMGetEnumAttributeKindForName(name.data(), name.size());
            LLVMAddCallSiteAttribute(call, index, LLVMCreateEnumAttribute(context(), kind, 0));
        }
    }

    /// "zeroext" or "signext" for a value C passes extended, or empty for one it doesn't.
    [[nodiscard]] std::string_view c_extension(const type_id_t type) const {
        const type_id_t integer =
            on_target(is_enum(type) ? m_mir.types->get(type).inner : type, m_integers);
        const bool apple = m_triple.contains("apple");
        if (integer == type_id_t::BOOL) {
            return c_abi_of(m_triple) == c_abi_t::AAPCS64 && !apple ? "" : "zeroext";
        }

        const bool small_extended =
            !m_triple.contains("windows") && (m_triple.starts_with("x86_64") || apple);
        if (!small_extended || !is_integer(integer) || bit_width(integer) >= 32) {
            return {};
        }

        return is_signed(integer) ? "signext" : "zeroext";
    }

    /// A Callback's LLVM function type: C's for its parameters and result, with a Struct by
    /// value as the C ABI passes it.
    LLVMTypeRef callback_type(const type_id_t callback) {
        if (const c_shape_t shape = shape_of_callback(callback); has_structs(shape)) {
            c_signature_t signature;
            return c_struct_function_type(shape, signature);
        }

        const type_t& info = m_mir.types->get(callback);
        std::vector<LLVMTypeRef> parameters;
        parameters.reserve(info.parameters.size());
        for (const type_id_t parameter : info.parameters) {
            parameters.push_back(llvm_type(parameter));
        }

        return LLVMFunctionType(llvm_type(info.inner), parameters.data(),
                                static_cast<unsigned>(parameters.size()), 0);
    }

    /// A Callback's address: a function by the C ABI, one for each function it calls, which
    /// passes its arguments on, and a null closure first to a lambda's code.
    LLVMValueRef value(const callback_t& node) {
        // An Extern Function is C's own, which C code calls and compares as it is.
        if (const mir_function_t& code = m_mir.functions[index(node.function)];
            !node.closure && code.external && code.external->c_abi) {
            return m_functions[index(node.function)].value;
        }

        const auto key = std::pair(std::to_underlying(node.function), node.closure);
        if (const auto found = m_thunks.find(key); found != m_thunks.end()) {
            return found->second;
        }

        const type_t& info = m_mir.types->get(node.type);
        const std::string name =
            std::format("fb.callback.{}", m_mir.functions[index(node.function)].name);
        LLVMValueRef thunk =
            LLVMAddFunction(m_module.get(), name.c_str(), callback_type(node.type));
        // A Function that another binary has, or uses, has one Callback in the program, so its
        // address is the same in each.
        const bool shared = !node.closure && m_mir.functions[index(node.function)].linkage !=
                                                 mir_linkage_t::INTERNAL;
        set_linkage(thunk, shared ? mir_linkage_t::SHARED : mir_linkage_t::INTERNAL);
        const c_shape_t shape = shape_of_callback(node.type);
        c_signature_t signature;
        if (has_structs(shape)) {
            (void)c_struct_function_type(shape, signature);
            add_c_attributes(shape, signature,
                             [thunk](const unsigned index, LLVMAttributeRef made) {
                                 LLVMAddAttributeAtIndex(thunk, index, made);
                             });
        } else {
            extend_for_c(thunk, 0, info.inner);
            for (std::size_t i = 0; i < info.parameters.size(); ++i) {
                extend_for_c(thunk, static_cast<unsigned>(i + 1), info.parameters[i]);
            }
        }

        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder());
        LLVMValueRef outer = std::exchange(m_llvm_function, thunk);
        // The allocas go in a block of their own, which jumps to the body last, as a Function's
        // do, since the body's Enum checks end blocks with branches.
        LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context(), thunk, "entry");
        LLVMBasicBlockRef body = LLVMAppendBasicBlockInContext(context(), thunk, "body");
        LLVMBasicBlockRef outer_entry = std::exchange(m_entry, entry);
        // A thunk made while another function's body is generated has blocks of its own, not
        // before that function's next one.
        LLVMBasicBlockRef outer_next = std::exchange(m_next_block, nullptr);
        LLVMPositionBuilderAtEnd(builder(), body);
        std::vector<LLVMValueRef> arguments;
        if (node.closure) {
            arguments.push_back(LLVMConstPointerNull(m_ptr));
        }

        // C's parameters, past the result's memory when it gives a Struct in memory.
        const bool result_in_memory =
            signature.result && signature.result->passing.pass == c_pass_t::MEMORY;
        auto next = static_cast<unsigned>(result_in_memory ? 1 : 0);
        for (std::size_t i = 0; i < info.parameters.size(); ++i) {
            if (const std::optional<c_struct_abi_t>& abi =
                    i < signature.parameters.size() ? signature.parameters[i] : std::nullopt;
                abi.has_value()) {
                LLVMValueRef value = struct_from_c(thunk, next, *abi, info.parameters[i]);
                // Each Enum in a Struct C passes has to be one of its values, as in one an
                // Extern Function gives.
                if (holds_checked_enum(info.parameters[i])) {
                    const mir_function_t& code = m_mir.functions[index(node.function)];
                    const std::string parameter_name(code.locals[i + (node.closure ? 1 : 0)].name);
                    LLVMValueRef copy = entry_alloca(info.parameters[i]);
                    LLVMBuildStore(builder(), value, copy);
                    check_c_enums(copy, info.parameters[i], {}, node.span,
                                  [&](const std::string& path, const std::string_view enumeration) {
                                      return std::format(
                                          "C passed Field {} of '{}' a value that isn't one of "
                                          "{}'s",
                                          path, parameter_name, enumeration);
                                  });
                }

                arguments.push_back(value);
                continue;
            }

            LLVMValueRef argument = LLVMGetParam(thunk, next++);
            // An Enum C passes has to be one of its values.
            const type_t& parameter = m_mir.types->get(info.parameters[i]);
            if (parameter.kind == type_kind_t::ENUM && !parameter.flags && !parameter.open) {
                const mir_function_t& code = m_mir.functions[index(node.function)];
                const std::string_view parameter_name =
                    code.locals[i + (node.closure ? 1 : 0)].name;
                panic_if(LLVMBuildNot(builder(), is_enum_value(argument, info.parameters[i]), ""),
                         std::format("C passed '{}' a value that isn't one of {}'s", parameter_name,
                                     m_mir.types->name(info.parameters[i])),
                         node.span);
            }

            arguments.push_back(argument);
        }

        // C gives a @PanicsAtCaller function no place, so its panics report where they are.
        if (m_mir.functions[index(node.function)].panics_at_caller) {
            arguments.push_back(LLVMConstNull(m_ptr));
        }

        LLVMValueRef result = call(m_functions[index(node.function)], std::move(arguments));
        if (info.inner == type_id_t::NONE) {
            LLVMBuildRetVoid(builder());
        } else if (result_in_memory) {
            LLVMBuildStore(builder(), result, LLVMGetParam(thunk, 0));
            LLVMBuildRetVoid(builder());
        } else if (signature.result) {
            LLVMBuildRet(builder(), struct_to_c(result, *signature.result, info.inner));
        } else {
            LLVMBuildRet(builder(), result);
        }

        LLVMPositionBuilderAtEnd(builder(), entry);
        LLVMBuildBr(builder(), body);
        m_entry = outer_entry;
        m_next_block = outer_next;
        m_llvm_function = outer;
        LLVMPositionBuilderAtEnd(builder(), current);
        m_thunks.emplace(key, thunk);
        return thunk;
    }

    /// A Struct C passed a Callback's code by `abi`, from its parameters from `next` on, which
    /// moves past them: its pieces, or a pointer to a copy of it, which the caller owns.
    LLVMValueRef struct_from_c(LLVMValueRef function, unsigned& next, const c_struct_abi_t& abi,
                               const type_id_t type) {
        if (abi.passing.pass != c_pass_t::DIRECT) {
            return LLVMBuildLoad2(builder(), llvm_type(type), LLVMGetParam(function, next++), "");
        }

        LLVMValueRef bytes = entry_alloca(type);
        if (abi.passing.together) {
            LLVMBuildStore(builder(), LLVMGetParam(function, next++), bytes);
            return LLVMBuildLoad2(builder(), llvm_type(type), bytes, "");
        }

        for (std::size_t k = 0; k < abi.passing.pieces.size(); ++k) {
            LLVMValueRef offset = LLVMConstInt(m_i64, abi.offsets[k], 0);
            LLVMValueRef at =
                LLVMBuildGEP2(builder(), LLVMInt8TypeInContext(context()), bytes, &offset, 1, "");
            LLVMBuildStore(builder(), LLVMGetParam(function, next++), at);
        }

        return LLVMBuildLoad2(builder(), llvm_type(type), bytes, "");
    }

    /// A Struct a Callback's code gives C back by `abi`, in registers: its pieces.
    LLVMValueRef struct_to_c(LLVMValueRef value, const c_struct_abi_t& abi, const type_id_t type) {
        LLVMValueRef bytes = entry_alloca(type);
        LLVMBuildStore(builder(), value, bytes);
        std::vector<LLVMTypeRef> types = pieces_types(abi.passing);
        if (abi.passing.together || types.size() == 1) {
            return LLVMBuildLoad2(builder(), types.front(), bytes, "");
        }

        LLVMTypeRef both = LLVMStructTypeInContext(context(), types.data(),
                                                   static_cast<unsigned>(types.size()), 0);
        LLVMValueRef pieces = LLVMGetUndef(both);
        for (std::size_t k = 0; k < types.size(); ++k) {
            LLVMValueRef offset = LLVMConstInt(m_i64, abi.offsets[k], 0);
            LLVMValueRef at =
                LLVMBuildGEP2(builder(), LLVMInt8TypeInContext(context()), bytes, &offset, 1, "");
            pieces =
                LLVMBuildInsertValue(builder(), pieces, LLVMBuildLoad2(builder(), types[k], at, ""),
                                     static_cast<unsigned>(k), "");
        }

        return pieces;
    }

    /// Whether a value of `type` has an Enum inside that C could set to another value: one that's
    /// neither @Flags nor @Open, in a Struct's Fields or a fixed array's elements, but not in a
    /// union, whose bytes may be any of its Fields', as lowering has it for an Extern's.
    [[nodiscard]] bool holds_checked_enum(const type_id_t type) const {
        const type_t& info = m_mir.types->get(type);
        if (info.kind == type_kind_t::ENUM) {
            return !info.flags && !info.open;
        }

        if (info.kind == type_kind_t::FIXED_ARRAY) {
            return holds_checked_enum(info.inner);
        }

        return is_struct(type) && !info.c_union &&
               std::ranges::any_of(info.fields, [this](const field_t& field) {
                   return holds_checked_enum(field.type);
               });
    }

    /// Panics where an Enum in the value of `type` at `address`, at `path` inside it, isn't one
    /// of its values, with what `message` says of the Field's path and the Enum's name: each
    /// Field's and fixed array element's, but a union's. Its reads are at alignment 1, as a
    /// packed Struct's Fields may be anywhere.
    void
    check_c_enums(LLVMValueRef address, const type_id_t type, const std::string& path,
                  const span_t span,
                  const std::function<std::string(const std::string&, std::string_view)>& message) {
        if (!holds_checked_enum(type)) {
            return;
        }

        const type_t& info = m_mir.types->get(type);
        if (info.kind == type_kind_t::ENUM) {
            LLVMValueRef value = LLVMBuildLoad2(builder(), llvm_type(type), address, "");
            LLVMSetAlignment(value, 1);
            panic_if(LLVMBuildNot(builder(), is_enum_value(value, type), ""),
                     message(path, m_mir.types->name(type)), span);
            return;
        }

        if (info.kind == type_kind_t::FIXED_ARRAY) {
            // A loop over the elements, each checked as one value.
            LLVMBasicBlockRef before = LLVMGetInsertBlock(builder());
            LLVMBasicBlockRef head = add_block("enum_element");
            LLVMBasicBlockRef done = add_block("enum_elements_done");
            LLVMBuildBr(builder(), head);
            LLVMPositionBuilderAtEnd(builder(), head);
            LLVMValueRef counter = LLVMBuildPhi(builder(), m_i64, "");
            LLVMValueRef zero = LLVMConstInt(m_i64, 0, 0);
            LLVMAddIncoming(counter, &zero, &before, 1);
            std::array<LLVMValueRef, 2> at{ zero, counter };
            LLVMValueRef element =
                LLVMBuildGEP2(builder(), llvm_type(type), address, at.data(), 2, "");
            check_c_enums(element, info.inner, path, span, message);
            LLVMValueRef next = LLVMBuildAdd(builder(), counter, LLVMConstInt(m_i64, 1, 0), "");
            LLVMBasicBlockRef from = LLVMGetInsertBlock(builder());
            LLVMAddIncoming(counter, &next, &from, 1);
            LLVMValueRef more =
                LLVMBuildICmp(builder(), LLVMIntULT, next,
                              LLVMConstInt(m_i64, m_mir.types->element_count(type), 0), "");
            LLVMBuildCondBr(builder(), more, head, done);
            LLVMPositionBuilderAtEnd(builder(), done);
            return;
        }

        for (std::size_t i = 0; i < info.fields.size(); ++i) {
            const field_t& field = info.fields[i];
            check_c_enums(field_address(type, address, static_cast<unsigned>(i)), field.type,
                          path.empty() ? field.name : path + "." + field.name, span, message);
        }
    }

    /// Whether `value`, an Enum's integer, is one of the Enum's values.
    LLVMValueRef is_enum_value(LLVMValueRef value, const type_id_t type) {
        LLVMTypeRef integer = LLVMTypeOf(value);
        LLVMValueRef found = LLVMConstInt(m_bool, 0, 0);
        for (const enum_value_t& member : m_mir.types->get(type).values) {
            LLVMValueRef same = LLVMBuildICmp(builder(), LLVMIntEQ, value,
                                              LLVMConstInt(integer, member.bits, 0), "");
            found = LLVMBuildOr(builder(), found, same, "");
        }

        return found;
    }

    // Constants

    /// A String constant becomes a static literal. Null is its T?'s zero, and any other T?
    /// constant holds its value.
    LLVMValueRef constant(const const_value_t& value) {
        if (std::holds_alternative<std::nullptr_t>(value.data)) {
            return zero_constant(value.type);
        }

        if (is_nullable(value.type)) {
            LLVMValueRef inner = constant({ .type = inner_of(value.type), .data = value.data });
            if (is_nullable_reference(value.type)) {
                return inner;
            }

            std::array<LLVMValueRef, 2> fields{ LLVMConstInt(m_bool, 1, 0), inner };
            return LLVMConstStructInContext(context(), fields.data(),
                                            static_cast<unsigned>(fields.size()), 0);
        }

        LLVMTypeRef type = llvm_type(value.type);
        if (const auto* flag = std::get_if<bool>(&value.data)) {
            return LLVMConstInt(type, *flag ? 1U : 0U, 0);
        }

        if (const auto* number = std::get_if<std::int64_t>(&value.data)) {
            return LLVMConstInt(type, static_cast<unsigned long long>(*number), 1);
        }

        if (const auto* number = std::get_if<std::uint64_t>(&value.data)) {
            return LLVMConstInt(type, *number, 0);
        }

        if (const auto* number = std::get_if<double>(&value.data)) {
            return LLVMConstReal(type, *number);
        }

        return static_string(std::get<std::string>(value.data));
    }

    /// What a variable of `type` starts as. A String's zero is the static "", never null, and a
    /// Struct's has each field's zero. A T? that isn't a reference holds its T's zero while it's
    /// Null, so releasing what's inside is always safe.
    LLVMValueRef zero_constant(const type_id_t type) {
        if (type == type_id_t::STRING) {
            return static_string("");
        }

        if (is_nullable(type) && !is_nullable_reference(type)) {
            LLVMValueRef inner = zero_constant(inner_of(type));
            std::array<LLVMValueRef, 2> fields{ LLVMConstInt(m_bool, 0, 0), inner };
            return LLVMConstStructInContext(context(), fields.data(),
                                            static_cast<unsigned>(fields.size()), 0);
        }

        const type_t& info = m_mir.types->get(type);
        if (zero_is_null(type)) {
            return LLVMConstNull(llvm_type(type));
        }

        if (info.kind == type_kind_t::ENUM) {
            return LLVMConstInt(llvm_type(type), m_mir.types->enum_zero(type), 0);
        }

        if (info.kind == type_kind_t::FIXED_ARRAY) {
            std::vector<LLVMValueRef> elements(m_mir.types->element_count(type),
                                               zero_constant(info.inner));
            return LLVMConstArray2(llvm_type(info.inner), elements.data(), elements.size());
        }

        // One laid out by C has its Fields' zeros in its body, and zero bytes between them.
        if (const c_struct_layout_t* laid = c_struct_of(type)) {
            const unsigned count = LLVMCountStructElementTypes(laid->body);
            std::vector<LLVMValueRef> body;
            body.reserve(count);
            for (unsigned i = 0; i < count; ++i) {
                body.push_back(LLVMConstNull(LLVMStructGetTypeAtIndex(laid->body, i)));
            }

            for (std::size_t i = 0; i < info.fields.size(); ++i) {
                body[laid->elements[i]] = zero_constant(info.fields[i].type);
            }

            std::array<LLVMValueRef, 2> outer{
                LLVMConstNull(LLVMStructGetTypeAtIndex(llvm_type(type), 0)),
                LLVMConstStructInContext(context(), body.data(), count, 1),
            };
            return LLVMConstNamedStruct(llvm_type(type), outer.data(), 2);
        }

        std::vector<LLVMValueRef> fields;
        fields.reserve(info.fields.size());
        for (const field_t& field : info.fields) {
            fields.push_back(zero_constant(field.type));
        }

        return LLVMConstNamedStruct(llvm_type(type), fields.data(),
                                    static_cast<unsigned>(fields.size()));
    }

    /// A String literal: a static block with refcount -1, which retain and release ignore.
    LLVMValueRef static_string(const std::string& text) {
        if (const auto found = m_strings.find(text); found != m_strings.end()) {
            return found->second;
        }

        std::array<LLVMValueRef, 3> fields{
            LLVMConstAllOnes(m_i64),
            LLVMConstInt(m_i64, text.size(), 0),
            LLVMConstStringInContext2(context(), text.data(), text.size(), 1),
        };
        LLVMValueRef value = LLVMConstStructInContext(context(), fields.data(),
                                                      static_cast<unsigned>(fields.size()), 0);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(value), "fb.string");
        LLVMSetInitializer(global, value);
        LLVMSetGlobalConstant(global, 1);
        LLVMSetLinkage(global, LLVMPrivateLinkage);
        LLVMSetUnnamedAddress(global, LLVMGlobalUnnamedAddr);
        // The runtime reads it as an fb_string_t, so it needs the header's alignment.
        LLVMSetAlignment(global, 8);
        m_strings.emplace(text, global);
        return global;
    }

    /// A NUL-terminated copy of `text`, for the runtime's `const char*` parameters.
    LLVMValueRef c_string(const std::string& text) {
        if (const auto found = m_c_strings.find(text); found != m_c_strings.end()) {
            return found->second;
        }

        LLVMValueRef value = LLVMConstStringInContext2(context(), text.data(), text.size(), 0);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(value), "fb.text");
        LLVMSetInitializer(global, value);
        LLVMSetGlobalConstant(global, 1);
        LLVMSetLinkage(global, LLVMPrivateLinkage);
        LLVMSetUnnamedAddress(global, LLVMGlobalUnnamedAddr);
        m_c_strings.emplace(text, global);
        return global;
    }

    /// An fb_location_t for a span, for panics to report. In a @PanicsAtCaller function's code,
    /// it's where its call is, when its caller gives one.
    LLVMValueRef location(const span_t span) {
        LLVMValueRef own = own_location(span);
        LLVMValueRef place = caller_place();
        if (place == nullptr) {
            return own;
        }

        LLVMValueRef none = LLVMBuildICmp(builder(), LLVMIntEQ, place, LLVMConstNull(m_ptr), "");
        return LLVMBuildSelect(builder(), none, own, place, "");
    }

    /// The fb_location_t of where a call that can panic is, or, in code the compiler makes
    /// itself, which has no place, null.
    LLVMValueRef location_or_null(const std::optional<span_t> span) {
        return span ? location(*span) : LLVMConstNull(m_ptr);
    }

    /// In the code of a @PanicsAtCaller function: the place its caller gives, the hidden
    /// parameter after the others, which is null where the caller has none. Null in other code.
    [[nodiscard]] LLVMValueRef caller_place() const {
        if (m_function == nullptr || !m_function->panics_at_caller) {
            return nullptr;
        }

        const auto at = static_cast<std::size_t>(m_function - m_mir.functions.data());
        if (m_llvm_function != m_functions[at].value) {
            return nullptr;
        }

        return LLVMGetParam(m_llvm_function, static_cast<unsigned>(m_function->parameter_count));
    }

    /// The fb_location_t of `span` itself, or null for one that's nowhere, so a panic there shows
    /// no place, and its trace shows where the program was.
    LLVMValueRef own_location(const span_t span) {
        if (span.nowhere()) {
            return LLVMConstNull(m_ptr);
        }

        const source_file_t& file = m_sources.get(span.file);
        const location_t start = file.location_of(span.begin, column_unit_t::CODEPOINT);
        std::array<LLVMValueRef, 3> fields{
            c_string(file.built_path()),
            LLVMConstInt(m_i32, start.line + 1, 0),
            LLVMConstInt(m_i32, start.column + 1, 0),
        };
        LLVMValueRef value = LLVMConstStructInContext(context(), fields.data(),
                                                      static_cast<unsigned>(fields.size()), 0);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(value), "fb.location");
        LLVMSetInitializer(global, value);
        LLVMSetGlobalConstant(global, 1);
        LLVMSetLinkage(global, LLVMPrivateLinkage);
        return global;
    }

    // Debug info

    /// A source file's compile unit, with the builder that makes what's in it.
    struct debug_unit_t {
        std::unique_ptr<LLVMOpaqueDIBuilder, debug_builder_deleter_t> builder;
        LLVMMetadataRef unit = nullptr;
        LLVMMetadataRef file = nullptr;
    };

    /// The compile unit of each file a function is in, made when the first one is.
    std::map<file_id_t, debug_unit_t> m_units;
    /// Each file's debug info, by the file.
    std::unordered_map<file_id_t, LLVMMetadataRef> m_debug_files;
    /// How traces name the files that debug info names another way.
    trace_names_t m_trace_names;
    /// Each type's debug info, made the first time a variable needs it: a String's, a Class's,
    /// and a T[]'s are its name for a pointer to its object.
    std::unordered_map<type_id_t, LLVMMetadataRef> m_debug_types;
    /// The subprogram each scope that code is in is in: a subprogram's own, and that of each
    /// scope for a file other than its own.
    std::unordered_map<LLVMMetadataRef, LLVMMetadataRef> m_scope_subprograms;
    /// The function being generated's subprogram and file, null for code that has no place,
    /// the lexical block of each scope of the source its code is in, by the scope's number, and
    /// the scope for each other file its code comes from inside each, by both.
    LLVMMetadataRef m_subprogram = nullptr;
    file_id_t m_subprogram_file{};
    std::unordered_map<std::uint32_t, LLVMMetadataRef> m_lexical_blocks;
    std::map<std::pair<std::uint32_t, file_id_t>, LLVMMetadataRef> m_file_scopes;
    /// Where the code being generated is, which code that has no place of its own keeps.
    LLVMMetadataRef m_line = nullptr;
    /// Where the function being generated's first statement with a line is.
    LLVMMetadataRef m_first_line = nullptr;
    /// An object's header, as an Interface's value points at one, made when it's first needed.
    LLVMMetadataRef m_object_debug_type = nullptr;
    // DWARF's numbers for what the C API takes as numbers.
    static constexpr unsigned dwarf_structure = 0x13;
    static constexpr unsigned dwarf_union = 0x17;
    static constexpr std::uint64_t dwarf_deref = 0x06;
    static constexpr std::uint64_t dwarf_plus = 0x23;
    static constexpr unsigned dwarf_boolean = 0x02;
    static constexpr unsigned dwarf_float = 0x04;
    static constexpr unsigned dwarf_signed = 0x05;
    static constexpr unsigned dwarf_signed_char = 0x06;
    static constexpr unsigned dwarf_unsigned = 0x08;
    static constexpr unsigned dwarf_utf = 0x10;

    /// A debug build has full debug info: lines, variables, and their types. A release build has
    /// the lines, which stack traces read.
    [[nodiscard]] bool full_debug_info() const {
        return m_options.mode == build_mode_t::DEBUG;
    }

    /// DWARF everywhere, and CodeView too on Windows, which lld writes as a PDB.
    void begin_debug_info() {
        const auto flag = [this](const std::string_view name, const unsigned value) {
            LLVMAddModuleFlag(m_module.get(), LLVMModuleFlagBehaviorWarning, name.data(),
                              name.size(), LLVMValueAsMetadata(LLVMConstInt(m_i32, value, 0)));
        };
        flag("Debug Info Version", LLVMDebugMetadataVersion());
        flag("Dwarf Version", 4);
        if (m_triple.contains("windows")) {
            flag("CodeView", 1);
        }

        (void)unit(m_main_file);
    }

    /// The path debug info names a file by. A debug build's program has where it is on disk, as
    /// messages do, so a debugger opens it. A release build, which may go to other PCs, names it
    /// as panics do, and so does a library's, which is the same wherever it's built.
    [[nodiscard]] const std::string& debug_path(const source_file_t& file) const {
        return full_debug_info() && !m_mir.library ? file.path() : file.built_path();
    }

    /// The folder a file's path is from, which a debugger finds it by: std's own folder's for
    /// std's files; for a file that a library's build names by its path in the program, the
    /// folder that path is from where the file is on disk; and the folder fb runs in for the
    /// others. An absolute path needs none, and a release build has none, nor has a library's
    /// that was given none, a prebuilt one's.
    [[nodiscard]] std::string folder_of(const source_file_t& file) const {
        std::string folder = m_options.folder;
        if (!full_debug_info() || (m_mir.library && folder.empty())) {
            return {};
        }

        const std::string& path = debug_path(file);
        if (path.starts_with("std/")) {
            return toolchain().std.parent_path().generic_string();
        }

        std::ranges::replace(folder, '\\', '/');
        if (path != file.path() && !folder.empty()) {
            std::string disk = file.path();
            std::ranges::replace(disk, '\\', '/');
            const bool absolute = disk.starts_with('/') || (disk.size() > 1 && disk[1] == ':');
            if (!absolute && !folder.empty()) {
                disk = folder + "/" + disk;
            }

            if (disk.ends_with("/" + path)) {
                return disk.substr(0, disk.size() - path.size() - 1);
            }
        }

        return folder;
    }

    LLVMMetadataRef debug_file(const file_id_t id) {
        if (const auto found = m_debug_files.find(id); found != m_debug_files.end()) {
            return found->second;
        }

        LLVMMetadataRef file = make_debug_file(unit(m_main_file).builder.get(), id);
        m_debug_files.emplace(id, file);
        return file;
    }

    LLVMMetadataRef make_debug_file(LLVMDIBuilderRef builder, const file_id_t id) {
        const source_file_t& source = m_sources.get(id);
        const std::string& path = debug_path(source);
        const std::string folder = folder_of(source);
        if (path != source.built_path()) {
            m_trace_names.insert_or_assign({ folder, path }, source.built_path());
        }

        return LLVMDIBuilderCreateFile(builder, path.data(), path.size(), folder.data(),
                                       folder.size());
    }

    debug_unit_t& unit(const file_id_t id) {
        auto [at, added] = m_units.try_emplace(id);
        debug_unit_t& made = at->second;
        if (!added) {
            return made;
        }

        made.builder.reset(LLVMCreateDIBuilder(m_module.get()));
        made.file = make_debug_file(made.builder.get(), id);
        m_debug_files.emplace(id, made.file);
        constexpr std::string_view producer = "FutureBlitz";
        made.unit = LLVMDIBuilderCreateCompileUnit(
            made.builder.get(), LLVMDWARFSourceLanguageC, made.file, producer.data(),
            producer.size(), checked() ? 0 : 1, "", 0, 0, "", 0,
            full_debug_info() ? LLVMDWARFEmissionFull : LLVMDWARFEmissionLineTablesOnly, 0, 0, 0,
            "", 0, "", 0);
        return made;
    }

    /// The line and column where a span starts, from 1.
    [[nodiscard]] location_t start_of(const span_t span) const {
        const location_t at =
            m_sources.get(span.file).location_of(span.begin, column_unit_t::CODEPOINT);
        return { .line = at.line + 1, .column = at.column + 1 };
    }

    /// Where a function is: its name where it's declared, or for code the compiler makes, its
    /// first statement's place. nullopt for code with no place at all.
    [[nodiscard]] static std::optional<span_t> place_of(const mir_function_t& function) {
        if (!function.span.empty()) {
            return function.span;
        }

        for (const basic_block_t& block : function.blocks) {
            for (const mir_place_t& place : block.places) {
                if (place.span) {
                    return place.span;
                }
            }

            if (block.terminator_place.span) {
                return block.terminator_place.span;
            }
        }

        return std::nullopt;
    }

    /// A function's name as a debugger and a stack trace show it: its MIR name without its
    /// parameters' types or the number that tells it from another of its name, and for a
    /// module's top-level code, "top-level code".
    [[nodiscard]] std::string debug_name(const std::size_t function_index) const {
        if (function_index == index(m_mir.entry)) {
            return "top-level code";
        }

        if (!m_mir.functions[function_index].trace_name.empty()) {
            return m_mir.functions[function_index].trace_name;
        }

        std::string_view name = m_mir.functions[function_index].name;
        if (const std::size_t number = name.rfind('#');
            number != std::string_view::npos &&
            name.find_first_of(") ", number) == std::string_view::npos) {
            name = name.substr(0, number);
        }

        if (name.ends_with(".(init)")) {
            return "top-level code";
        }

        // The parameters' types are in the parentheses at the end, which can hold some of their
        // own, as a Func type's do.
        if (name.ends_with(')')) {
            int depth = 0;
            for (std::size_t i = name.size(); i-- > 0;) {
                if (name[i] == ')') {
                    ++depth;
                } else if (name[i] == '(' && --depth == 0) {
                    name = name.substr(0, i);
                    break;
                }
            }
        }

        return std::string(name);
    }

    /// Starts a MIR function's debug info: its subprogram, in its file's unit, and its first
    /// line. A function with no place has none here, and finish_debug_info() gives it one.
    void begin_subprogram(const std::size_t function_index) {
        m_lexical_blocks.clear();
        m_file_scopes.clear();
        m_subprogram = nullptr;
        m_line = nullptr;
        m_first_line = nullptr;
        const std::optional<span_t> place = place_of(m_mir.functions[function_index]);
        if (!place) {
            LLVMSetCurrentDebugLocation2(builder(), nullptr);
            return;
        }

        const debug_unit_t& owner = unit(place->file);
        const location_t start = start_of(*place);
        // Without a linkage name, which debuggers would show instead.
        const std::string name = debug_name(function_index);
        LLVMMetadataRef type = LLVMDIBuilderCreateSubroutineType(owner.builder.get(), owner.file,
                                                                 nullptr, 0, LLVMDIFlagZero);
        const LLVMLinkage linked = LLVMGetLinkage(m_llvm_function);
        const bool local = linked == LLVMInternalLinkage || linked == LLVMPrivateLinkage;
        m_subprogram =
            LLVMDIBuilderCreateFunction(owner.builder.get(), owner.file, name.data(), name.size(),
                                        "", 0, owner.file, start.line, type, local ? 1 : 0, 1,
                                        start.line, LLVMDIFlagPrototyped, checked() ? 0 : 1);
        LLVMSetSubprogram(m_llvm_function, m_subprogram);
        m_scope_subprograms.emplace(m_subprogram, m_subprogram);
        m_subprogram_file = place->file;
        m_line = LLVMDIBuilderCreateDebugLocation(context(), start.line, start.column, m_subprogram,
                                                  nullptr);
        // What the entry block does first, like storing the parameters, has no line, so a
        // debugger stops after it at the first line.
        LLVMSetCurrentDebugLocation2(builder(), nullptr);
    }

    void end_subprogram() {
        m_subprogram = nullptr;
        m_line = nullptr;
        LLVMSetCurrentDebugLocation2(builder(), nullptr);
    }

    /// The lexical block of a scope of the source in the function being generated, inside its
    /// enclosing one's, made where `span` is when it's first needed, so a Local of a block shows
    /// only in its code, apart from one of its name in a block beside it. Scope 0 is the
    /// subprogram's own.
    LLVMMetadataRef lexical_scope(const std::uint32_t scope, const std::optional<span_t> span) {
        if (scope == 0 || scope > m_function->scopes.size()) {
            return m_subprogram;
        }

        if (const auto found = m_lexical_blocks.find(scope); found != m_lexical_blocks.end()) {
            return found->second;
        }

        LLVMMetadataRef parent = lexical_scope(m_function->scopes[scope - 1], span);
        location_t start{ .line = LLVMDISubprogramGetLine(m_subprogram), .column = 0 };
        if (span && span->file == m_subprogram_file) {
            start = start_of(*span);
        }

        LLVMMetadataRef block = LLVMDIBuilderCreateLexicalBlock(
            unit(m_subprogram_file).builder.get(), parent, debug_file(m_subprogram_file),
            start.line, start.column);
        m_lexical_blocks.emplace(scope, block);
        m_scope_subprograms.emplace(block, m_subprogram);
        return block;
    }

    /// The scope of the function being generated's code at `place`: its lexical block's, or
    /// one for the place's file inside it, as a default argument's code from another file is.
    LLVMMetadataRef scope_for(const span_t span, const std::uint32_t scope) {
        LLVMMetadataRef block = lexical_scope(scope, span);
        if (span.file == m_subprogram_file) {
            return block;
        }

        const auto key = std::pair(scope, span.file);
        if (const auto found = m_file_scopes.find(key); found != m_file_scopes.end()) {
            return found->second;
        }

        LLVMMetadataRef made = LLVMDIBuilderCreateLexicalBlockFile(
            unit(m_subprogram_file).builder.get(), block, debug_file(span.file), 0);
        m_file_scopes.emplace(key, made);
        m_scope_subprograms.emplace(made, m_subprogram);
        return made;
    }

    /// A block's code starts at line 0, until a statement with a place: code the compiler makes
    /// at its start, like an If's join, would otherwise have the line of the block generated
    /// before it, which needn't run before it.
    void start_block_line() {
        if (m_subprogram != nullptr) {
            m_line = LLVMDIBuilderCreateDebugLocation(context(), 0, 0, m_subprogram, nullptr);
        }
    }

    /// The code generated next is at `place`, or where the code before it in the block is when
    /// it has no span.
    void locate(const mir_place_t& place) {
        if (m_subprogram == nullptr) {
            return;
        }

        if (place.span) {
            const location_t start = start_of(*place.span);
            m_line = LLVMDIBuilderCreateDebugLocation(context(), start.line, start.column,
                                                      scope_for(*place.span, place.scope), nullptr);
            if (m_first_line == nullptr && start.line != 0) {
                m_first_line = m_line;
            }
        }

        LLVMSetCurrentDebugLocation2(builder(), m_line);
    }

    /// For a Local that a lambda captures, which lives in a Cell<T> object, where the value is
    /// in that object: so the debugger shows it as a T.
    [[nodiscard]] std::optional<std::uint64_t> cell_value(const type_id_t type) {
        const type_t& info = m_mir.types->get(type);
        if (info.kind != type_kind_t::CLASS || !info.made || info.fields.size() != 1 ||
            info.fields[0].name != "value" || !info.name.starts_with("Cell<")) {
            return std::nullopt;
        }

        return LLVMOffsetOfElement(LLVMGetModuleDataLayout(m_module.get()), object_type(type), 2);
    }

    /// In a debug build, the debug info of the function being generated's parameters and named
    /// Locals, each where its slot is. A ByRef parameter's slot is where the caller's variable
    /// is, which a slot of its own holds, since the parameter's register doesn't last.
    void declare_variables() {
        if (!full_debug_info() || m_subprogram == nullptr) {
            return;
        }

        LLVMDIBuilderRef maker = unit(m_subprogram_file).builder.get();
        LLVMMetadataRef file = debug_file(m_subprogram_file);
        const unsigned first = LLVMDILocationGetLine(m_line);
        std::array<std::uint64_t, 1> deref{ dwarf_deref };
        for (std::size_t i = 0; i < m_function->locals.size(); ++i) {
            const local_t& local = m_function->locals[i];
            if (local.name.empty()) {
                continue;
            }

            const unsigned line = local.span ? start_of(*local.span).line : first;
            LLVMMetadataRef scope = lexical_scope(local.scope, local.span);
            const std::optional<std::uint64_t> cell =
                local.by_ref ? std::nullopt : cell_value(local.type);
            LLVMMetadataRef type =
                debug_type(cell ? m_mir.types->get(local.type).fields[0].type : local.type);
            LLVMMetadataRef variable =
                i < m_function->parameter_count
                    ? LLVMDIBuilderCreateParameterVariable(
                          maker, scope, local.name.data(), local.name.size(),
                          static_cast<unsigned>(i + 1), file, line, type, 1, LLVMDIFlagZero)
                    : LLVMDIBuilderCreateAutoVariable(maker, scope, local.name.data(),
                                                      local.name.size(), file, line, type, 1,
                                                      LLVMDIFlagZero, 0);
            LLVMValueRef storage = m_slots[i];
            LLVMMetadataRef expression = LLVMDIBuilderCreateExpression(maker, nullptr, 0);
            if (local.by_ref) {
                storage = LLVMBuildAlloca(builder(), m_ptr, "");
                LLVMBuildStore(builder(), m_slots[i], storage);
                expression = LLVMDIBuilderCreateExpression(maker, deref.data(), deref.size());
            } else if (cell) {
                std::array<std::uint64_t, 3> inside{ dwarf_deref, dwarf_plus, *cell };
                expression = LLVMDIBuilderCreateExpression(maker, inside.data(), inside.size());
            }

            LLVMMetadataRef at =
                LLVMDIBuilderCreateDebugLocation(context(), line, 0, scope, nullptr);
            LLVMDIBuilderInsertDeclareRecordAtEnd(maker, storage, variable, expression, at,
                                                  m_entry);
        }
    }

    [[nodiscard]] std::uint64_t size_in_bits(LLVMTypeRef type) const {
        return LLVMABISizeOfType(LLVMGetModuleDataLayout(m_module.get()), type) * 8;
    }

    [[nodiscard]] std::uint32_t align_in_bits(LLVMTypeRef type) const {
        return LLVMABIAlignmentOfType(LLVMGetModuleDataLayout(m_module.get()), type) * 8;
    }

    /// The builder types are made with, the main file's unit's.
    LLVMDIBuilderRef type_maker() {
        return unit(m_main_file).builder.get();
    }

    LLVMMetadataRef basic_type(const std::string_view name, const std::uint64_t bits,
                               const unsigned encoding) {
        return LLVMDIBuilderCreateBasicType(type_maker(), name.data(), name.size(), bits, encoding,
                                            LLVMDIFlagZero);
    }

    LLVMMetadataRef named(LLVMMetadataRef type, const std::string_view name) {
        return LLVMDIBuilderCreateTypedef(type_maker(), type, name.data(), name.size(),
                                          debug_file(m_main_file), 0, nullptr, 0);
    }

    /// A pointer to `type`, or to nothing that's known for null.
    LLVMMetadataRef pointer_to(LLVMMetadataRef type) {
        return LLVMDIBuilderCreatePointerType(type_maker(), type, 64, 0, 0, nullptr, 0);
    }

    /// A member of a struct's debug info, at its element's place in the struct's layout.
    struct debug_member_t {
        std::string name;
        LLVMMetadataRef type = nullptr;
        bool artificial = false;
    };

    /// The debug info of `type`, a struct laid out as `layout`, whose members `members` makes.
    /// They can come back to it, through a pointer, so it's a temporary node until they're made,
    /// which stands for it meanwhile: for a reference, under its name for a pointer to it.
    LLVMMetadataRef debug_struct(const type_id_t type, const std::string& name, LLVMTypeRef layout,
                                 const bool reference,
                                 const std::function<std::vector<debug_member_t>()>& members) {
        LLVMMetadataRef file = debug_file(m_main_file);
        const std::uint64_t size = size_in_bits(layout);
        std::uint32_t align = align_in_bits(layout);
        const c_struct_layout_t* laid = reference ? nullptr : c_struct_of(type);
        const bool united = laid != nullptr && m_mir.types->get(type).c_union;
        // One laid out by C says its alignment only where its packing lowers it, as clang does.
        if (laid != nullptr) {
            std::uint64_t natural = 1;
            for (const field_t& field : m_mir.types->get(type).fields) {
                natural = std::max(natural, c_layout(*m_mir.types, field.type, m_integers).align);
            }

            align = laid->layout.align < natural ? align : 0;
        }
        // A Class's struct is by its full name, which its fb_class_t has, so the script tells it
        // from another module's of its name.
        const std::string struct_name =
            reference ? "fb." + (is_class(type) ? full_name(type) : name) : name;
        LLVMMetadataRef temporary = LLVMDIBuilderCreateReplaceableCompositeType(
            type_maker(), united ? dwarf_union : dwarf_structure, struct_name.data(),
            struct_name.size(), nullptr, file, 0, 0, size, align, LLVMDIFlagZero, "", 0);
        LLVMMetadataRef holder = reference ? named(pointer_to(temporary), name) : temporary;
        m_debug_types[type] = holder;
        LLVMTargetDataRef data = LLVMGetModuleDataLayout(m_module.get());
        std::vector<LLVMMetadataRef> made;
        const std::vector<debug_member_t> list = members();
        for (std::size_t i = 0; i < list.size(); ++i) {
            // One laid out by C has each Field at C's offset, each a union's at 0.
            LLVMTypeRef element = laid != nullptr
                                      ? llvm_type(m_mir.types->get(type).fields[i].type)
                                      : LLVMStructGetTypeAtIndex(layout, static_cast<unsigned>(i));
            const std::uint64_t offset =
                laid != nullptr ? laid->layout.offsets[i]
                                : LLVMOffsetOfElement(data, layout, static_cast<unsigned>(i));
            made.push_back(LLVMDIBuilderCreateMemberType(
                type_maker(), temporary, list[i].name.data(), list[i].name.size(), file, 0,
                size_in_bits(element), laid != nullptr ? 0 : align_in_bits(element), offset * 8,
                list[i].artificial ? LLVMDIFlagArtificial : LLVMDIFlagZero, list[i].type));
        }

        LLVMMetadataRef real =
            united ? LLVMDIBuilderCreateUnionType(type_maker(), nullptr, struct_name.data(),
                                                  struct_name.size(), file, 0, size, align,
                                                  LLVMDIFlagZero, made.data(),
                                                  static_cast<unsigned>(made.size()), 0, "", 0)
                   : LLVMDIBuilderCreateStructType(
                         type_maker(), nullptr, struct_name.data(), struct_name.size(), file, 0,
                         size, align, LLVMDIFlagZero, nullptr, made.data(),
                         static_cast<unsigned>(made.size()), 0, nullptr, "", 0);
        LLVMMetadataReplaceAllUsesWith(temporary, real);
        if (!reference) {
            m_debug_types[type] = real;
        }

        return m_debug_types[type];
    }

    /// An object's header, which the debugger's script leaves out: its counts and its Class.
    std::vector<debug_member_t> header_members() {
        return {
            { .name = "header.counts", .type = debug_type(type_id_t::INT64), .artificial = true },
            { .name = "header.class", .type = pointer_to(nullptr), .artificial = true },
        };
    }

    /// A type's debug info, as tools/lldb/futureblitz.py shows it: a number, Bool, or Char as
    /// itself, a Struct, tuple, or value T? as its fields, an Enum as its members, and a String,
    /// Class, or T[] as its name for a pointer to its object, whose header comes first. A String?,
    /// Class?, or T[]? is a struct of its Value, the String, Class, or T[].
    LLVMMetadataRef debug_type(const type_id_t type) {
        if (const auto found = m_debug_types.find(type); found != m_debug_types.end()) {
            return found->second;
        }

        const std::string name(m_mir.types->name(type));
        LLVMMetadataRef made = nullptr;
        switch (type) {
        case type_id_t::BOOL:
            made = basic_type(name, 8, dwarf_boolean);
            break;
        case type_id_t::INT8:
        case type_id_t::INT16:
        case type_id_t::INT32:
        case type_id_t::INT64:
            made = basic_type(name, bit_width(type), dwarf_signed);
            break;
        case type_id_t::UINT8:
        case type_id_t::UINT16:
        case type_id_t::UINT32:
        case type_id_t::UINT64:
            made = basic_type(name, bit_width(type), dwarf_unsigned);
            break;
        case type_id_t::CLONG:
        case type_id_t::CULONG:
        case type_id_t::CWCHAR:
            made = named(debug_type(on_target(type, m_integers)), name);
            break;
        case type_id_t::CHAR:
            made = basic_type(name, 32, dwarf_utf);
            break;
        case type_id_t::FLOAT32:
            made = basic_type(name, 32, dwarf_float);
            break;
        case type_id_t::FLOAT64:
            made = basic_type(name, 64, dwarf_float);
            break;
        case type_id_t::STRING: {
            // Its header, its count of owners, then its length in bytes, which its bytes follow.
            std::array header{ m_i64, m_i64 };
            LLVMTypeRef text = LLVMStructTypeInContext(context(), header.data(),
                                                       static_cast<unsigned>(header.size()), 0);
            return debug_struct(type, name, text, true, [this] {
                return std::vector<debug_member_t>{
                    {
                        .name = "header.counts",
                        .type = debug_type(type_id_t::INT64),
                        .artificial = true,
                    },
                    { .name = "Length", .type = debug_type(type_id_t::INT64) },
                };
            });
        }
        case type_id_t::CSTRING:
            made = named(pointer_to(basic_type("char", 8, dwarf_signed_char)), name);
            break;
        default:
            break;
        }

        if (made != nullptr) {
            m_debug_types.emplace(type, made);
            return made;
        }

        return debug_type_of_kind(type, name);
    }

    /// The debug info of a type that isn't built in.
    LLVMMetadataRef debug_type_of_kind(const type_id_t type, const std::string& name) {
        const type_t& info = m_mir.types->get(type);
        LLVMTypeRef layout = llvm_type(type);
        LLVMMetadataRef made = nullptr;
        switch (info.kind) {
        case type_kind_t::STRUCT:
        case type_kind_t::TUPLE:
        case type_kind_t::MUTEX:
            return debug_struct(type, name, layout, false, [this, type] {
                std::vector<debug_member_t> members;
                for (const field_t& field : m_mir.types->get(type).fields) {
                    members.push_back({ .name = field.name, .type = debug_type(field.type) });
                }

                return members;
            });
        case type_kind_t::CLASS:
            return debug_struct(type, name, object_type(type), true, [this, type] {
                std::vector<debug_member_t> members = header_members();
                for (const field_t& field : m_mir.types->get(type).fields) {
                    members.push_back({ .name = field.name, .type = debug_type(field.type) });
                }

                return members;
            });
        case type_kind_t::ARRAY:
            return debug_struct(type, name, m_array_type, true, [this, type] {
                std::vector<debug_member_t> members = header_members();
                members.push_back({ .name = "Count", .type = debug_type(type_id_t::INT64) });
                members.push_back({ .name = "Capacity", .type = debug_type(type_id_t::INT64) });
                members.push_back(
                    { .name = "Items", .type = pointer_to(debug_type(inner_of(type))) });
                return members;
            });
        case type_kind_t::NULLABLE:
            if (is_nullable_reference(type)) {
                // A struct of its Value, the reference, as lldb would show a null pointer as its
                // own "NULL", without asking the script.
                LLVMTypeRef reference = m_ptr;
                LLVMTypeRef held = LLVMStructTypeInContext(context(), &reference, 1, 0);
                return debug_struct(type, name, held, false, [this, type] {
                    return std::vector<debug_member_t>{
                        { .name = "Value", .type = debug_type(inner_of(type)) },
                    };
                });
            }

            return debug_struct(type, name, layout, false, [this, type] {
                return std::vector<debug_member_t>{
                    { .name = "HasValue", .type = debug_type(type_id_t::BOOL) },
                    { .name = "Value", .type = debug_type(inner_of(type)) },
                };
            });
        case type_kind_t::FIXED_ARRAY: {
            std::vector<LLVMMetadataRef> ranges;
            ranges.reserve(info.sizes.size());
            for (const std::uint32_t size : info.sizes) {
                ranges.push_back(LLVMDIBuilderGetOrCreateSubrange(type_maker(), 0, size));
            }

            made = LLVMDIBuilderCreateArrayType(
                type_maker(), size_in_bits(layout), align_in_bits(layout),
                debug_type(inner_of(type)), ranges.data(), static_cast<unsigned>(ranges.size()));
            break;
        }
        case type_kind_t::ENUM: {
            const bool is_unsigned = !is_signed(inner_of(type));
            std::vector<LLVMMetadataRef> members;
            members.reserve(info.values.size());
            for (const enum_value_t& value : info.values) {
                members.push_back(LLVMDIBuilderCreateEnumerator(
                    type_maker(), value.name.data(), value.name.size(),
                    static_cast<std::int64_t>(value.bits), is_unsigned ? 1 : 0));
            }

            made = LLVMDIBuilderCreateEnumerationType(
                type_maker(), nullptr, name.data(), name.size(), debug_file(m_main_file), 0,
                size_in_bits(layout), align_in_bits(layout), members.data(),
                static_cast<unsigned>(members.size()), debug_type(inner_of(type)));
            break;
        }
        case type_kind_t::WEAK:
        case type_kind_t::ATOMIC:
            made = named(debug_type(inner_of(type)), name);
            break;
        case type_kind_t::INTERFACE:
            // A pointer to an object of a Class that implements it, which the script finds by
            // its header.
            made = named(pointer_to(object_header_type()), name);
            break;
        default:
            made = LLVMGetTypeKind(layout) == LLVMPointerTypeKind
                       ? named(pointer_to(nullptr), name)
                       : LLVMDIBuilderCreateUnspecifiedType(type_maker(), name.data(), name.size());
            break;
        }

        m_debug_types.emplace(type, made);
        return made;
    }

    /// An object whose Class isn't known, as an Interface's value refers to: its header.
    LLVMMetadataRef object_header_type() {
        if (m_object_debug_type == nullptr) {
            const std::vector<debug_member_t> members = header_members();
            LLVMMetadataRef file = debug_file(m_main_file);
            LLVMTargetDataRef data = LLVMGetModuleDataLayout(m_module.get());
            std::vector<LLVMMetadataRef> made;
            for (std::size_t i = 0; i < members.size(); ++i) {
                LLVMTypeRef element =
                    LLVMStructGetTypeAtIndex(m_object_header, static_cast<unsigned>(i));
                made.push_back(LLVMDIBuilderCreateMemberType(
                    type_maker(), nullptr, members[i].name.data(), members[i].name.size(), file, 0,
                    size_in_bits(element), align_in_bits(element),
                    LLVMOffsetOfElement(data, m_object_header, static_cast<unsigned>(i)) * 8,
                    LLVMDIFlagArtificial, members[i].type));
            }

            constexpr std::string_view name = "fb.Object";
            m_object_debug_type = LLVMDIBuilderCreateStructType(
                type_maker(), nullptr, name.data(), name.size(), file, 0,
                size_in_bits(m_object_header), align_in_bits(m_object_header), LLVMDIFlagZero,
                nullptr, made.data(), static_cast<unsigned>(made.size()), 0, nullptr, "", 0);
        }

        return m_object_debug_type;
    }

    /// Gives every function the module defines a subprogram, one of line 0 for code with no
    /// place, and each call in it a place, line 0 for one with none, as LLVM needs where a call
    /// can be inlined. Code generated while another function's place was current gets line 0
    /// too. Then the debug info is finished.
    void finish_debug_info() {
        const debug_unit_t& main = unit(m_main_file);
        for (LLVMValueRef function = LLVMGetFirstFunction(m_module.get()); function != nullptr;
             function = LLVMGetNextFunction(function)) {
            if (LLVMIsDeclaration(function) != 0) {
                continue;
            }

            LLVMMetadataRef subprogram = LLVMGetSubprogram(function);
            if (subprogram == nullptr) {
                std::size_t length = 0;
                const char* name = LLVMGetValueName2(function, &length);
                LLVMMetadataRef type = LLVMDIBuilderCreateSubroutineType(
                    main.builder.get(), main.file, nullptr, 0, LLVMDIFlagZero);
                subprogram = LLVMDIBuilderCreateFunction(
                    main.builder.get(), main.file, name, length, name, length, main.file, 0, type,
                    1, 1, 0, LLVMDIFlagArtificial, checked() ? 0 : 1);
                LLVMSetSubprogram(function, subprogram);
            }

            LLVMMetadataRef nowhere = nullptr;
            for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block != nullptr;
                 block = LLVMGetNextBasicBlock(block)) {
                for (LLVMValueRef instruction = LLVMGetFirstInstruction(block);
                     instruction != nullptr; instruction = LLVMGetNextInstruction(instruction)) {
                    LLVMMetadataRef at = LLVMInstructionGetDebugLoc(instruction);
                    const bool misplaced =
                        at != nullptr
                            ? m_scope_subprograms[LLVMDILocationGetScope(at)] != subprogram
                            : LLVMIsACallInst(instruction) != nullptr;
                    if (!misplaced) {
                        continue;
                    }

                    if (nowhere == nullptr) {
                        nowhere =
                            LLVMDIBuilderCreateDebugLocation(context(), 0, 0, subprogram, nullptr);
                    }

                    LLVMInstructionSetDebugLoc(instruction, nowhere);
                }
            }
        }

        // Each Class's struct, which a debugger finds an object's own Class by, though no
        // variable has the Class as its type: its release's parameter has.
        if (full_debug_info()) {
            for (std::size_t i = 0; i < m_mir.classes.size(); ++i) {
                LLVMMetadataRef releases = LLVMGetSubprogram(m_class_functions[i].release.value);
                if (releases != nullptr) {
                    constexpr std::string_view object = "object";
                    LLVMDIBuilderCreateParameterVariable(
                        main.builder.get(), releases, object.data(), object.size(), 1, main.file, 0,
                        debug_type(m_mir.classes[i].type), 1, LLVMDIFlagArtificial);
                }
            }
        }

        for (auto& [file, made] : m_units) {
            LLVMDIBuilderFinalize(made.builder.get());
        }

        LLVMSetCurrentDebugLocation2(builder(), nullptr);
    }

    // Functions

    /// Fills in the body of a declared function.
    void generate(const std::size_t function_index) {
        m_function = &m_mir.functions[function_index];
        m_llvm_function = m_functions[function_index].value;
        m_entry = LLVMAppendBasicBlockInContext(context(), m_llvm_function, "entry");
        LLVMPositionBuilderAtEnd(builder(), m_entry);

        // Every local lives in an alloca; LLVM turns them into registers when optimizing. A
        // ByRef parameter is already the address of the caller's variable. An Async Function's
        // coroutine starts before the parameters are stored, so they're in its frame.
        m_slots.clear();
        std::vector<std::pair<LLVMValueRef, LLVMValueRef>> stores;
        for (std::size_t i = 0; i < m_function->locals.size(); ++i) {
            const local_t& local = m_function->locals[i];
            const bool parameter = i < m_function->parameter_count;
            LLVMValueRef argument =
                parameter ? LLVMGetParam(m_llvm_function, static_cast<unsigned>(i)) : nullptr;
            if (local.by_ref) {
                m_slots.push_back(argument);
                continue;
            }

            const std::string name(local.name);
            LLVMValueRef slot = LLVMBuildAlloca(builder(), llvm_type(local.type), name.c_str());
            if (parameter) {
                stores.emplace_back(argument, slot);
            }

            m_slots.push_back(slot);
        }

        begin_subprogram(function_index);
        declare_variables();
        if (m_function->is_async) {
            begin_coroutine();
        }

        for (const auto& [argument, slot] : stores) {
            LLVMBuildStore(builder(), argument, slot);
        }

        m_blocks.clear();
        for (std::size_t i = 0; i < m_function->blocks.size(); ++i) {
            const std::string name = std::format("bb{}", i);
            m_blocks.push_back(
                LLVMAppendBasicBlockInContext(context(), m_llvm_function, name.c_str()));
        }

        for (std::size_t i = 0; i < m_function->blocks.size(); ++i) {
            m_next_block = i + 1 < m_blocks.size() ? m_blocks[i + 1] : nullptr;
            LLVMPositionBuilderAtEnd(builder(), m_blocks[i]);
            const basic_block_t& block = m_function->blocks[i];
            start_block_line();
            for (std::size_t j = 0; j < block.statements.size(); ++j) {
                locate(j < block.places.size() ? block.places[j] : mir_place_t{});
                std::visit([this](const auto& node) { this->generate(node); }, block.statements[j]);
            }

            locate(block.terminator_place);
            std::visit([this](const auto& node) { this->generate(node); }, block.terminator);
        }

        m_next_block = nullptr;
        // The entry block gets its jump last, since join adds allocas to it along the way. The
        // jump is at the first statement: where a jump stays at -O0, as on AArch64, the prologue
        // ends at the first code with a line, and a debugger stops there when it steps in, which
        // would otherwise be the Function's line, at the parameters' stores.
        LLVMPositionBuilderAtEnd(builder(), m_entry);
        LLVMSetCurrentDebugLocation2(builder(), m_first_line);
        LLVMBuildBr(builder(), m_blocks[0]);
        end_subprogram();
    }

    /// A Class's functions for the runtime. Its destroy, when an object's last owner lets go,
    /// runs the Class's Destroy(), then those of the Classes it extends. Its release releases the
    /// object's fields, after the destroy, or instead when New threw. Its visit calls the visitor
    /// with each object the fields refer to strongly, for the cycle detector.
    void generate_class_functions(const std::size_t class_index) {
        const mir_class_t& info = m_mir.classes[class_index];
        const class_functions_t& functions = m_class_functions[class_index];
        if (functions.destroy) {
            LLVMValueRef function = functions.destroy->value;
            LLVMPositionBuilderAtEnd(builder(),
                                     LLVMAppendBasicBlockInContext(context(), function, "entry"));
            LLVMValueRef object = LLVMGetParam(function, 0);
            for (type_id_t type = info.type; type != type_id_t::INVALID;
                 type = m_mir.types->get(type).base) {
                if (const mir_class_t& current = m_mir.classes[m_class_index.at(type)];
                    current.destroy) {
                    call(m_functions[index(*current.destroy)], { object });
                }
            }

            LLVMBuildRetVoid(builder());
        }

        // The fields come after the header's two.
        const std::vector<field_t>& fields = m_mir.types->get(info.type).fields;
        LLVMValueRef release = functions.release.value;
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), release, "entry"));
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (m_mir.types->has_references(fields[i].type)) {
                LLVMValueRef field = LLVMBuildStructGEP2(builder(), object_type(info.type),
                                                         LLVMGetParam(release, 0), i + 2, "");
                for_each_reference(field, fields[i].type, false);
            }
        }

        // A Task's or Thread's job is the runtime's, and so is the trace of where an error was
        // thrown.
        if (is_task(info.type)) {
            call(m_task_release, { LLVMGetParam(release, 0) });
        } else if (is_error(info.type)) {
            call(m_error_released, { LLVMGetParam(release, 0) });
        }

        LLVMBuildRetVoid(builder());

        LLVMValueRef visit = functions.visit.value;
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), visit, "entry"));
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (holds_objects(fields[i].type)) {
                LLVMValueRef field = LLVMBuildStructGEP2(builder(), object_type(info.type),
                                                         LLVMGetParam(visit, 0), i + 2, "");
                visit_objects(field, fields[i].type, visit, c_string(field_label(info.type, i)));
            }
        }

        LLVMBuildRetVoid(builder());
    }

    /// Whether a Class is std.core's Error or extends it.
    [[nodiscard]] bool is_error(const type_id_t type) const {
        type_id_t root = type;
        while (m_mir.types->get(root).base != type_id_t::INVALID) {
            root = m_mir.types->get(root).base;
        }

        return m_mir.types->qualified_name(root) == "std.core.error.Error";
    }

    /// A Class's field as leak reports name it: its name, and the Class it's declared in when a
    /// field after it has the name too, as one of a Class extending that Class can where it
    /// can't see it: "hidden (lib.Node's)".
    [[nodiscard]] std::string field_label(const type_id_t type, const std::uint32_t at) const {
        const std::vector<field_t>& fields = m_mir.types->get(type).fields;
        const std::string& name = fields[at].name;
        if (std::ranges::none_of(fields.begin() + at + 1, fields.end(),
                                 [&](const field_t& field) { return field.name == name; })) {
            return name;
        }

        // The Class that declares it is the furthest one along the bases that has it.
        type_id_t owner = type;
        for (type_id_t base = m_mir.types->get(type).base;
             base != type_id_t::INVALID && m_mir.types->get(base).fields.size() > at;
             base = m_mir.types->get(base).base) {
            owner = base;
        }

        return std::format("{} ({}'s)", name, full_name(owner));
    }

    /// Whether a value of `type` refers to objects strongly, which could make a cycle: a Class or
    /// T[], or a Struct, tuple, T?, or fixed array with one inside. A String refers to nothing,
    /// and a Weak<T> doesn't keep its object.
    [[nodiscard]] bool holds_objects(const type_id_t type) const {
        const type_t& info = m_mir.types->get(type);
        switch (info.kind) {
        case type_kind_t::CLASS:
        case type_kind_t::INTERFACE:
        case type_kind_t::ARRAY:
        case type_kind_t::FUNCTION:
        case type_kind_t::TASK:
        case type_kind_t::THREAD:
        case type_kind_t::CHANNEL:
        case type_kind_t::SCHEDULER:
            return true;
        case type_kind_t::NULLABLE:
        case type_kind_t::FIXED_ARRAY:
            return holds_objects(info.inner);
        case type_kind_t::STRUCT:
        case type_kind_t::TUPLE:
        case type_kind_t::MUTEX:
            return std::ranges::any_of(
                info.fields, [this](const field_t& field) { return holds_objects(field.type); });
        default:
            return false;
        }
    }

    /// In a visit, `function`: calls its visitor with each object in the value of `type` at
    /// `address`, and `name`, the field it's in.
    void visit_objects(LLVMValueRef address, const type_id_t type, LLVMValueRef function,
                       LLVMValueRef name) {
        if (is_nullable(type)) {
            if (!is_nullable_reference(type)) {
                address = LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, "");
            }

            visit_objects(address, inner_of(type), function, name);
            return;
        }

        if (is_object(type) || is_array(type)) {
            std::array<LLVMValueRef, 3> arguments{
                LLVMGetParam(function, 2),
                LLVMBuildLoad2(builder(), m_ptr, address, ""),
                name,
            };
            LLVMBuildCall2(builder(), m_visitor, LLVMGetParam(function, 1), arguments.data(),
                           static_cast<unsigned>(arguments.size()), "");
            return;
        }

        if (is_fixed_array(type)) {
            const type_id_t element = inner_of(type);
            LLVMValueRef count = LLVMConstInt(m_i64, m_mir.types->element_count(type), 0);
            for_each_element(address, llvm_type(element), count, [&](LLVMValueRef item) {
                visit_objects(item, element, function, name);
            });
            return;
        }

        const std::vector<field_t>& fields = m_mir.types->get(type).fields;
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (holds_objects(fields[i].type)) {
                visit_objects(field_address(type, address, i), fields[i].type, function, name);
            }
        }
    }

    /// A T[]'s fb_class_t, made the first time it's needed. It's named like "Int32[]", its release
    /// releases the elements and frees the buffer, and its visit visits the elements.
    LLVMValueRef array_class(const type_id_t type) {
        if (const auto found = m_classes.find(type); found != m_classes.end()) {
            return found->second;
        }

        const std::string name = m_mir.types->qualified_name(type);
        const array_class_t functions{
            .type = type,
            .release = declare_internal(std::format("fb.{}.release", name), m_void, { m_ptr }),
            .visit =
                declare_internal(std::format("fb.{}.visit", name), m_void, { m_ptr, m_ptr, m_ptr }),
        };
        // Its tables, when its objects go where an Interface is expected.
        const auto tables = std::ranges::find(m_mir.array_classes, type, &mir_class_t::type);
        const bool tabled = tables != m_mir.array_classes.end();
        // Its debug form, once the program shows one.
        std::optional<function_id_t> debug = tabled ? tables->debug : std::nullopt;
        if (const auto shown = std::ranges::find(m_mir.array_debugs, type,
                                                 &std::pair<type_id_t, function_id_t>::first);
            shown != m_mir.array_debugs.end()) {
            debug = shown->second;
        }

        LLVMValueRef info = class_value(
            type, LLVMSizeOf(m_array_type), std::nullopt, functions.release, functions.visit, debug,
            tabled ? implementations(*tables)
                   : std::pair{ LLVMConstNull(m_ptr), LLVMConstInt(m_i64, 0, 0) },
            LLVMConstNull(m_ptr), {});
        const std::string global_name = std::format("fb.{}.class", name);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(info), global_name.c_str());
        LLVMSetInitializer(global, info);
        set_linkage(global, shared_type(type) ? mir_linkage_t::SHARED : mir_linkage_t::INTERNAL);
        m_classes.emplace(type, global);
        m_array_classes.push_back(functions);
        return global;
    }

    /// Each T[]'s functions: its release releases the elements and frees the buffer, and the
    /// runtime frees the object. Its visit visits the elements, which aren't in fields.
    void generate_array_functions() {
        for (const array_class_t& functions : m_array_classes) {
            const type_id_t element = inner_of(functions.type);
            LLVMValueRef release = functions.release.value;
            LLVMPositionBuilderAtEnd(builder(),
                                     LLVMAppendBasicBlockInContext(context(), release, "entry"));
            LLVMValueRef array = LLVMGetParam(release, 0);
            for_each_reference_in(array, element, false);
            call(m_array_free, { array });
            LLVMBuildRetVoid(builder());

            LLVMValueRef visit = functions.visit.value;
            LLVMPositionBuilderAtEnd(builder(),
                                     LLVMAppendBasicBlockInContext(context(), visit, "entry"));
            if (holds_objects(element)) {
                LLVMValueRef elements = LLVMGetParam(visit, 0);
                LLVMValueRef data = LLVMBuildLoad2(
                    builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, elements, 4, ""),
                    "");
                for_each_element(data, llvm_type(element), count_of(elements),
                                 [&](LLVMValueRef item) {
                                     visit_objects(item, element, visit, LLVMConstNull(m_ptr));
                                 });
            }

            LLVMBuildRetVoid(builder());
        }
    }

    /// main: starts the runtime, runs the top-level code, waits for the pool's jobs, releases
    /// the Globals, and lets the runtime check that nothing leaked, with every Class's count.
    /// Debug builds keep track of the objects, so the report can point out cycles among the ones
    /// left.
    void generate_main() {
        const function_ref_t main = declare("main", m_i32, {});
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), main.value, "entry"));
        call(m_start, {});
        if (checked()) {
            call(m_track_objects, {});
        }

        if (!m_options.beside.empty()) {
            call(declare_internal("fb.(load beside)", m_void, {}), {});
        }

        call(m_functions[index(m_mir.entry)], {});
        // The coroutines run to their ends, and a job may still use a Global.
        call(m_scheduler_finish, {});
        // The pool's threads release their ThreadLocals as they end, and then the main thread
        // does its own, before the Globals, which their Destroys can use.
        call(m_pool_finish, {});
        call(m_thread_locals_release, {});
        // Then the Globals let go of what they hold, the last first, so a Destroy that runs can
        // use the ones above its object's. One that uses a Global already let go of panics where
        // the Global has a ready flag, and reads its zero otherwise.
        // A prebuilt library's binary lets go of its modules' own, at their modules' places.
        const std::size_t globals = m_mir.globals.size();
        std::vector<std::size_t> releasing(globals + m_mir.modules.size());
        // NOLINTNEXTLINE(modernize-use-ranges): Apple's libc++ has no std::ranges::iota.
        std::iota(releasing.begin(), releasing.end(), std::size_t{ 0 });
        std::ranges::stable_sort(releasing, std::ranges::greater{}, [&](const std::size_t i) {
            return i < globals ? m_mir.globals[i].order : m_mir.modules[i - globals].order;
        });
        for (const std::size_t i : releasing) {
            if (i >= globals) {
                call(releaser(m_mir.modules[i - globals]), {});
                continue;
            }

            if (m_mir.globals[i].is_thread_local ||
                m_mir.globals[i].linkage == mir_linkage_t::IMPORTED) {
                continue;
            }

            if (m_ready[i] != nullptr) {
                LLVMBuildStore(builder(), LLVMConstInt(m_i32, released, 0), m_ready[i]);
            }

            if (m_mir.types->has_references(m_mir.globals[i].type)) {
                let_go(m_globals[i], m_mir.globals[i].type);
            }
        }

        // Linked with libraries' binaries, the list is all of theirs, which the module counts
        // once they're linked.
        const auto [list, count] = add_class_list();
        if (m_linking) {
            LLVMValueRef counted = LLVMAddGlobal(m_module.get(), m_i64, "fb.(class count)");
            call(m_finish, { list, LLVMBuildLoad2(builder(), m_i64, counted, "") });
        } else {
            call(m_finish, { list, LLVMConstInt(m_i64, count, 0) });
        }

        LLVMBuildRet(builder(), LLVMConstInt(m_i32, 0, 0));
    }

    /// The module's Classes, for the runtime's counts: a list of their fb_class_t's, and how
    /// many. In a build that links, each binary's list goes into one as they're linked.
    std::pair<LLVMValueRef, std::size_t> add_class_list() {
        std::vector<LLVMValueRef> classes;
        classes.reserve(m_mir.classes.size());
        for (const mir_class_t& info : m_mir.classes) {
            classes.push_back(m_classes.at(info.type));
        }

        for (const array_class_t& entry : m_array_classes) {
            classes.push_back(m_classes.at(entry.type));
        }

        for (const array_class_t& entry : m_channel_classes) {
            classes.push_back(m_classes.at(entry.type));
        }

        if (m_scheduler_class) {
            classes.push_back(m_classes.at(m_scheduler_class->type));
        }

        if (classes.empty() && !m_linking) {
            return { LLVMConstNull(m_ptr), 0 };
        }

        LLVMValueRef array =
            LLVMConstArray2(m_ptr, classes.data(), static_cast<std::uint64_t>(classes.size()));
        // In a build that links, its name is one no FutureBlitz name makes.
        LLVMValueRef list = LLVMAddGlobal(m_module.get(), LLVMTypeOf(array),
                                          m_linking ? "fb.(classes)" : "fb.classes");
        LLVMSetInitializer(list, array);
        if (m_linking) {
            LLVMSetLinkage(list, LLVMAppendingLinkage);
        } else {
            LLVMSetGlobalConstant(list, 1);
            LLVMSetLinkage(list, LLVMPrivateLinkage);
        }

        return { list, classes.size() };
    }

    /// Once the libraries' binaries are linked: the list of every binary's Classes, each once,
    /// since a Class that two of them have is one, and how many.
    void finish_class_list() {
        LLVMValueRef appended = LLVMGetNamedGlobal(m_module.get(), "fb.(classes)");
        LLVMValueRef counted = LLVMGetNamedGlobal(m_module.get(), "fb.(class count)");
        if (appended == nullptr || counted == nullptr) {
            return;
        }

        std::vector<LLVMValueRef> classes;
        LLVMValueRef array = LLVMGetInitializer(appended);
        const int size = array != nullptr ? LLVMGetNumOperands(array) : 0;
        for (int i = 0; i < size; ++i) {
            LLVMValueRef each = LLVMGetOperand(array, static_cast<unsigned>(i));
            if (!std::ranges::contains(classes, each)) {
                classes.push_back(each);
            }
        }

        LLVMValueRef unique_array =
            LLVMConstArray2(m_ptr, classes.data(), static_cast<std::uint64_t>(classes.size()));
        LLVMValueRef list =
            LLVMAddGlobal(m_module.get(), LLVMTypeOf(unique_array), "fb.(class list)");
        LLVMSetInitializer(list, unique_array);
        LLVMSetGlobalConstant(list, 1);
        LLVMSetLinkage(list, LLVMPrivateLinkage);
        LLVMReplaceAllUsesWith(appended, list);
        LLVMDeleteGlobal(appended);
        LLVMSetInitializer(counted, LLVMConstInt(m_i64, classes.size(), 0));
        LLVMSetGlobalConstant(counted, 1);
    }

    /// What lets go of a library's module's Globals, "fb.<module>.(release)", which its binary
    /// has: in a library's build, made by generate_releasers().
    function_ref_t releaser(const mir_library_module_t& module) {
        const std::string name = std::format("fb.{}.(release)", module.name);
        if (LLVMValueRef found = LLVMGetNamedFunction(m_module.get(), name.c_str())) {
            return { .type = LLVMFunctionType(m_void, nullptr, 0, 0), .value = found };
        }

        return declare(name.c_str(), m_void, {});
    }

    /// A library's build: for each of its modules, what lets go of its Globals, the last first,
    /// as main would, which a program's main calls where it lets go of the module's.
    void generate_releasers() {
        for (const mir_library_module_t& module : m_mir.modules) {
            const function_ref_t function = releaser(module);
            LLVMPositionBuilderAtEnd(
                builder(), LLVMAppendBasicBlockInContext(context(), function.value, "entry"));
            std::vector<global_id_t> releasing = module.globals;
            std::ranges::stable_sort(releasing, std::ranges::greater{}, [&](const global_id_t id) {
                return m_mir.globals[index(id)].order;
            });
            for (const global_id_t id : releasing) {
                const std::size_t i = index(id);
                if (m_mir.globals[i].is_thread_local) {
                    continue;
                }

                if (m_ready[i] != nullptr) {
                    LLVMBuildStore(builder(), LLVMConstInt(m_i32, released, 0), m_ready[i]);
                }

                if (m_mir.types->has_references(m_mir.globals[i].type)) {
                    let_go(m_globals[i], m_mir.globals[i].type);
                }
            }

            LLVMBuildRetVoid(builder());
        }
    }

    LLVMValueRef call(const function_ref_t& function, std::vector<LLVMValueRef> arguments) {
        return LLVMBuildCall2(builder(), function.type, function.value, arguments.data(),
                              static_cast<unsigned>(arguments.size()), "");
    }

    /// A float to a power: x ** 2 is x * x, which is exact, and any other the C library's pow
    /// or powf, as debug and release builds both call it, which llvm.pow wouldn't be, as the
    /// optimizer works one out when it knows its arguments.
    LLVMValueRef power(LLVMValueRef base, LLVMValueRef exponent) {
        LLVMTypeRef type = LLVMTypeOf(base);
        LLVMBool lost = 0;
        if (LLVMIsAConstantFP(exponent) != nullptr &&
            LLVMConstRealGetDouble(exponent, &lost) == 2.0) {
            return LLVMBuildFMul(builder(), base, base, "");
        }

        const char* name = LLVMGetTypeKind(type) == LLVMFloatTypeKind ? "powf" : "pow";
        std::array<LLVMTypeRef, 2> parameters{ type, type };
        LLVMTypeRef function_type = LLVMFunctionType(type, parameters.data(), 2, 0);
        LLVMValueRef function = LLVMGetNamedFunction(m_module.get(), name);
        if (function == nullptr) {
            function = LLVMAddFunction(m_module.get(), name, function_type);
        }

        return call({ .type = function_type, .value = function }, { base, exponent });
    }

    /// Calls an LLVM intrinsic like "llvm.sadd.with.overflow", overloaded on `type`.
    LLVMValueRef call_intrinsic(const std::string_view name, LLVMTypeRef type,
                                std::vector<LLVMValueRef> arguments) {
        const unsigned id = LLVMLookupIntrinsicID(name.data(), name.size());
        const function_ref_t intrinsic{
            .type = LLVMIntrinsicGetType(context(), id, &type, 1),
            .value = LLVMGetIntrinsicDeclaration(m_module.get(), id, &type, 1),
        };
        return call(intrinsic, std::move(arguments));
    }

    /// A new block in the function code is being generated in. In a MIR function's code it goes
    /// before the next MIR block's, so a line's code stays in the order it's written, as a
    /// debugger puts a line's breakpoint at its lowest address.
    LLVMBasicBlockRef add_block(const char* name) {
        LLVMValueRef function = LLVMGetBasicBlockParent(LLVMGetInsertBlock(builder()));
        if (function == m_llvm_function && m_next_block != nullptr) {
            return LLVMInsertBasicBlockInContext(context(), m_next_block, name);
        }

        return LLVMAppendBasicBlockInContext(context(), function, name);
    }

    /// Branches to a panic when `failed` is true, and carries on otherwise.
    void panic_if(LLVMValueRef failed, const std::string& message, const span_t span) {
        LLVMBasicBlockRef fail = add_block("panic");
        LLVMBasicBlockRef ok = add_block("ok");
        LLVMBuildCondBr(builder(), failed, fail, ok);
        LLVMPositionBuilderAtEnd(builder(), fail);
        panic(message, span);
        LLVMPositionBuilderAtEnd(builder(), ok);
    }

    void panic(const std::string& message, const span_t span) {
        call(m_panic, { c_string(message), location(span) });
        LLVMBuildUnreachable(builder());
    }

    // Places and operands

    [[nodiscard]] type_id_t type_of(const place_t& place) const {
        type_id_t type = type_id_t::INVALID;
        if (const auto* local = std::get_if<local_id_t>(&place.root)) {
            type = m_function->locals[index(*local)].type;
        } else {
            type = m_mir.globals[index(std::get<global_id_t>(place.root))].type;
        }

        for (const step_t& step : place.steps) {
            const type_t& info = m_mir.types->get(type);
            type = step.indices.empty() ? info.fields[step.field].type : info.inner;
        }

        return type;
    }

    [[nodiscard]] type_id_t type_of(const operand_t& operand) const {
        if (const auto* value = std::get_if<const_value_t>(&operand)) {
            return value->type;
        }

        return type_of(std::get<place_t>(operand));
    }

    /// A local's alloca, a ByRef parameter's pointer, or a global, then a step to each field.
    /// `align`, when given, is set to the alignment the place is sure to have: its type's own but
    /// in a packed Struct, whose Field may be off it.
    [[nodiscard]] LLVMValueRef address_of(const place_t& place,
                                          std::uint64_t* const align = nullptr) {
        LLVMValueRef address = nullptr;
        type_id_t type = type_id_t::INVALID;
        if (const auto* local = std::get_if<local_id_t>(&place.root)) {
            address = m_slots[index(*local)];
            type = m_function->locals[index(*local)].type;
        } else {
            const auto global = index(std::get<global_id_t>(place.root));
            address = m_globals[global];
            type = m_mir.globals[global].type;
        }

        std::uint64_t known = abi_align(type);
        for (const step_t& step : place.steps) {
            if (!step.indices.empty()) {
                // A fixed array's element is a multiple of its size on; any other array's or a
                // Ptr's is at its own alignment.
                if (is_fixed_array(type)) {
                    known =
                        aligned_at(known, LLVMABISizeOfType(LLVMGetModuleDataLayout(m_module.get()),
                                                            llvm_type(inner_of(type))));
                } else {
                    known = abi_align(inner_of(type));
                }

                address = element_address(address, type, step);
                type = inner_of(type);
                continue;
            }

            // A Ptr's variable holds the address of what it points at.
            if (is_pointer(type)) {
                address = pointee(LLVMBuildLoad2(builder(), m_ptr, address, ""), step.span);
                type = inner_of(type);
                known = abi_align(type);
                continue;
            }

            const std::uint32_t field = step.field;
            const type_id_t inner =
                is_nullable(type) ? inner_of(type) : m_mir.types->get(type).fields[field].type;
            if (is_class(type) || is_task(type)) {
                // A Class's variable holds a pointer; the fields are in the object, after the
                // header's two.
                LLVMValueRef object = LLVMBuildLoad2(builder(), m_ptr, address, "");
                address = LLVMBuildStructGEP2(builder(), object_type(type), object, field + 2, "");
                known = abi_align(inner);
            } else if (is_nullable(type)) {
                // The T in a T?: the reference itself, or what comes after the flag.
                if (!is_nullable_reference(type)) {
                    known = aligned_at(known,
                                       LLVMOffsetOfElement(LLVMGetModuleDataLayout(m_module.get()),
                                                           llvm_type(type), 1));
                    address = LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, "");
                }
            } else {
                known = aligned_at(known, field_offset(type, field));
                address = field_address(type, address, field);
            }

            type = inner;
        }

        if (align != nullptr) {
            *align = known;
        }

        return address;
    }

    /// Where an array's element is, from where the array is: a T[] holds a reference to its
    /// object, whose buffer has the elements, and a fixed array has them inline. An index out of
    /// range panics.
    LLVMValueRef element_address(LLVMValueRef address, const type_id_t type, const step_t& step) {
        // From a Ptr, the index counts T's on from where it points, or back.
        if (is_pointer(type)) {
            LLVMValueRef base = pointee(LLVMBuildLoad2(builder(), m_ptr, address, ""), step.span);
            LLVMValueRef position = index_value(step.indices[0]);
            return LLVMBuildGEP2(builder(), llvm_type(inner_of(type)), base, &position, 1, "");
        }

        if (is_array(type)) {
            LLVMValueRef array = LLVMBuildLoad2(builder(), m_ptr, address, "");
            return array_element(array, inner_of(type), index_value(step.indices[0]),
                                 index_type(step.indices[0]), step.span);
        }

        // One index counts every element of a fixed array; more go one per dimension.
        const std::vector<std::uint32_t>& sizes = m_mir.types->get(type).sizes;
        LLVMValueRef flat = nullptr;
        if (step.indices.size() == 1) {
            LLVMValueRef count = LLVMConstInt(m_i64, m_mir.types->element_count(type), 0);
            flat = check_index(index_value(step.indices[0]), index_type(step.indices[0]), count,
                               step.span);
        } else {
            for (std::size_t i = 0; i < sizes.size(); ++i) {
                LLVMValueRef size = LLVMConstInt(m_i64, sizes[i], 0);
                LLVMValueRef position = check_index(index_value(step.indices[i]),
                                                    index_type(step.indices[i]), size, step.span);
                flat = flat == nullptr
                           ? position
                           : LLVMBuildAdd(builder(), LLVMBuildMul(builder(), flat, size, ""),
                                          position, "");
            }
        }

        return LLVMBuildGEP2(builder(), llvm_type(inner_of(type)), address, &flat, 1, "");
    }

    /// What a Ptr, `address`, points at. A debug build panics at `span` when it's Null.
    LLVMValueRef pointee(LLVMValueRef address, const span_t span) {
        if (checked()) {
            panic_if(LLVMBuildIsNull(builder(), address, ""), "the Ptr is Null", span);
        }

        return address;
    }

    /// The address of a T[]'s element at `position`, an index of type `index` as an Int64, which
    /// panics when it's out of range.
    LLVMValueRef array_element(LLVMValueRef array, const type_id_t element, LLVMValueRef position,
                               const type_id_t index, const span_t span) {
        check_index(position, index, count_of(array), span);
        LLVMValueRef data = LLVMBuildLoad2(
            builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, array, 4, ""), "");
        return LLVMBuildGEP2(builder(), llvm_type(element), data, &position, 1, "");
    }

    /// A T[]'s count, an Int64.
    LLVMValueRef count_of(LLVMValueRef array) {
        return LLVMBuildLoad2(builder(), m_i64,
                              LLVMBuildStructGEP2(builder(), m_array_type, array, 2, ""), "");
    }

    /// Panics unless `position`, an index of type `index` as an Int64, is from 0 to `count` minus
    /// 1, then gives it back. Unsigned, so a negative one is out of range too. The panic shows a
    /// UInt64's past an Int64's range as it is.
    LLVMValueRef check_index(LLVMValueRef position, const type_id_t index, LLVMValueRef count,
                             const span_t span) {
        LLVMBasicBlockRef fail = add_block("out_of_range");
        LLVMBasicBlockRef ok = add_block("in_range");
        LLVMBuildCondBr(builder(), LLVMBuildICmp(builder(), LLVMIntUGE, position, count, ""), fail,
                        ok);
        LLVMPositionBuilderAtEnd(builder(), fail);
        call(on_target(index, m_integers) == type_id_t::UINT64 ? m_unsigned_index_out_of_range
                                                               : m_index_out_of_range,
             { position, count, location(span) });
        LLVMBuildUnreachable(builder());
        LLVMPositionBuilderAtEnd(builder(), ok);
        return position;
    }

    /// An index's value as an Int64.
    LLVMValueRef index_value(const local_id_t local) {
        return to_int64(place_t{ local });
    }

    /// An index's type.
    [[nodiscard]] type_id_t index_type(const local_id_t local) const {
        return type_of(place_t{ local });
    }

    LLVMValueRef to_int64(const operand_t& operand) {
        const type_id_t type = on_target(type_of(operand), m_integers);
        return LLVMBuildIntCast2(builder(), value_of(operand), m_i64, is_signed(type) ? 1 : 0, "");
    }

    /// Runs `body` on the address of each of `count` elements of `type` from `first`, in a loop.
    template <typename Body>
    void for_each_element(LLVMValueRef first, LLVMTypeRef type, LLVMValueRef count,
                          const Body& body) {
        LLVMBasicBlockRef before = LLVMGetInsertBlock(builder());
        LLVMBasicBlockRef head = add_block("each");
        LLVMBasicBlockRef loop = add_block("element");
        LLVMBasicBlockRef done = add_block("done");
        LLVMBuildBr(builder(), head);
        LLVMPositionBuilderAtEnd(builder(), head);
        LLVMValueRef position = LLVMBuildPhi(builder(), m_i64, "");
        LLVMBuildCondBr(builder(), LLVMBuildICmp(builder(), LLVMIntULT, position, count, ""), loop,
                        done);
        LLVMPositionBuilderAtEnd(builder(), loop);
        body(LLVMBuildGEP2(builder(), type, first, &position, 1, ""));
        LLVMValueRef next = LLVMBuildAdd(builder(), position, LLVMConstInt(m_i64, 1, 0), "");
        LLVMBasicBlockRef end = LLVMGetInsertBlock(builder());
        LLVMBuildBr(builder(), head);
        std::array<LLVMValueRef, 2> values{ LLVMConstInt(m_i64, 0, 0), next };
        std::array<LLVMBasicBlockRef, 2> blocks{ before, end };
        LLVMAddIncoming(position, values.data(), blocks.data(), 2);
        LLVMPositionBuilderAtEnd(builder(), done);
    }

    /// Retains, or releases, every reference in a T[]'s elements.
    void for_each_reference_in(LLVMValueRef array, const type_id_t element, const bool retain) {
        if (!m_mir.types->has_references(element)) {
            return;
        }

        LLVMValueRef data = LLVMBuildLoad2(
            builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, array, 4, ""), "");
        for_each_element(data, llvm_type(element), count_of(array), [&](LLVMValueRef address) {
            for_each_reference(address, element, retain);
        });
    }

    /// Retains, or releases, every reference in the value of `type` at `address`: a String, an
    /// object, or each one among a Struct's fields or in a T?. The runtime ignores null, which a
    /// String? or Class? holds for Null, and any other T? holds its T's zero then.
    void for_each_reference(LLVMValueRef address, const type_id_t type, const bool retain) {
        if (is_nullable(type)) {
            if (!is_nullable_reference(type)) {
                address = LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, "");
            }

            for_each_reference(address, inner_of(type), retain);
            return;
        }

        if (type == type_id_t::STRING) {
            call(retain ? m_retain : m_release, { LLVMBuildLoad2(builder(), m_ptr, address, "") });
            return;
        }

        if (is_object(type) || is_array(type)) {
            call(retain ? m_object_retain : m_object_release,
                 { LLVMBuildLoad2(builder(), m_ptr, address, "") });
            return;
        }

        if (is_weak(type)) {
            call(retain ? m_retain_weak : m_release_weak,
                 { LLVMBuildLoad2(builder(), m_ptr, address, "") });
            return;
        }

        if (is_fixed_array(type)) {
            const type_id_t element = inner_of(type);
            if (m_mir.types->has_references(element)) {
                LLVMValueRef count = LLVMConstInt(m_i64, m_mir.types->element_count(type), 0);
                for_each_element(address, llvm_type(element), count, [&](LLVMValueRef item) {
                    for_each_reference(item, element, retain);
                });
            }

            return;
        }

        const std::vector<field_t>& fields = m_mir.types->get(type).fields;
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (m_mir.types->has_references(fields[i].type)) {
                for_each_reference(field_address(type, address, i), fields[i].type, retain);
            }
        }
    }

    /// Releases every reference in the value of `type` at `address`, as for_each_reference does,
    /// but sets each to its zero before releasing it, and a T? that holds its T inline to Null
    /// first. A Destroy that runs meanwhile reads what's still there, or a zero, never what's
    /// been released.
    void let_go(LLVMValueRef address, const type_id_t type) {
        if (is_nullable(type) && !is_nullable_reference(type)) {
            LLVMBuildStore(builder(), LLVMConstInt(m_bool, 0, 0),
                           LLVMBuildStructGEP2(builder(), llvm_type(type), address, 0, ""));
            let_go(LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, ""), inner_of(type));
            return;
        }

        if (is_fixed_array(type)) {
            const type_id_t element = inner_of(type);
            LLVMValueRef count = LLVMConstInt(m_i64, m_mir.types->element_count(type), 0);
            for_each_element(address, llvm_type(element), count,
                             [&](LLVMValueRef item) { let_go(item, element); });
            return;
        }

        // A reference: a String, an object, a T[], or a Weak, or a T? of one, whose Null is null.
        const type_id_t inner = is_nullable(type) ? inner_of(type) : type;
        if (inner == type_id_t::STRING || is_object(inner) || is_array(inner) || is_weak(inner)) {
            LLVMValueRef reference = LLVMBuildLoad2(builder(), m_ptr, address, "");
            LLVMBuildStore(builder(), zero_constant(type), address);
            if (inner == type_id_t::STRING) {
                call(m_release, { reference });
            } else if (is_weak(inner)) {
                call(m_release_weak, { reference });
            } else {
                call(m_object_release, { reference });
            }

            return;
        }

        const std::vector<field_t>& fields = m_mir.types->get(type).fields;
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (m_mir.types->has_references(fields[i].type)) {
                let_go(field_address(type, address, i), fields[i].type);
            }
        }
    }

    LLVMValueRef value_of(const operand_t& operand) {
        if (const auto* value = std::get_if<const_value_t>(&operand)) {
            return constant(*value);
        }

        const auto& place = std::get<place_t>(operand);
        std::uint64_t align = 0;
        LLVMValueRef address = address_of(place, &align);
        const type_id_t type = type_of(place);
        return with_align(LLVMBuildLoad2(builder(), llvm_type(type), address, ""), type, align);
    }

    // Statements

    void generate(const assign_t& node) {
        // A value that holds a fixed array goes in a part at a time, since LLVM handles a large
        // aggregate loaded, built, or stored whole badly, or not at all.
        const type_id_t type = type_of(node.target);
        std::uint64_t align = 0;
        if (m_mir.types->holds_fixed_array(type)) {
            const auto* use = std::get_if<use_t>(&node.value);
            if (const auto* place = use != nullptr ? std::get_if<place_t>(&use->value) : nullptr) {
                std::uint64_t from = 0;
                LLVMValueRef source = address_of(*place, &from);
                LLVMValueRef target = address_of(node.target, &align);
                copy_bytes(target, source, type, align, from);
                return;
            }

            // A union's only aggregate is its zero.
            const auto* aggregate = std::get_if<aggregate_t>(&node.value);
            const c_struct_layout_t* laid = aggregate != nullptr ? c_struct_of(type) : nullptr;
            if (std::holds_alternative<zero_t>(node.value) ||
                (laid != nullptr && laid->elements.empty())) {
                LLVMValueRef target = address_of(node.target, &align);
                put_zero(target, type, align);
                return;
            }

            if (aggregate != nullptr) {
                LLVMValueRef address = address_of(node.target, &align);
                for (std::size_t i = 0; i < aggregate->fields.size(); ++i) {
                    const auto field = static_cast<unsigned>(i);
                    put(field_address(type, address, field), m_mir.types->get(type).fields[i].type,
                        aggregate->fields[i], aligned_at(align, field_offset(type, field)));
                }

                return;
            }
        }

        LLVMValueRef value =
            std::visit([this](const auto& rvalue) { return this->value(rvalue); }, node.value);
        LLVMValueRef target = address_of(node.target, &align);
        with_align(LLVMBuildStore(builder(), value, target), type, align);
    }

    /// Puts an operand at `address`, aligned to `align`, as bytes when its type holds a fixed
    /// array.
    void put(LLVMValueRef address, const type_id_t type, const operand_t& operand,
             const std::uint64_t align) {
        const auto* place = std::get_if<place_t>(&operand);
        if (place != nullptr && m_mir.types->holds_fixed_array(type)) {
            std::uint64_t from = 0;
            LLVMValueRef source = address_of(*place, &from);
            copy_bytes(address, source, type, align, from);
        } else {
            with_align(LLVMBuildStore(builder(), value_of(operand), address), type, align);
        }
    }

    /// Copies a value of `type` from one address to another as bytes, each aligned as said. They
    /// may be the same.
    void copy_bytes(LLVMValueRef target, LLVMValueRef source, const type_id_t type,
                    const std::uint64_t target_align, const std::uint64_t source_align) {
        LLVMTypeRef llvm = llvm_type(type);
        const std::uint64_t own = abi_align(type);
        LLVMBuildMemMove(builder(), target, static_cast<unsigned>(std::min(own, target_align)),
                         source, static_cast<unsigned>(std::min(own, source_align)),
                         LLVMSizeOf(llvm));
    }

    /// Puts the zero of a type that holds a fixed array at `address`, aligned to `align`: zero
    /// bytes where that's what it is, or else each element's and field's zero.
    void put_zero(LLVMValueRef address, const type_id_t type, const std::uint64_t align) {
        const type_t& info = m_mir.types->get(type);
        if (zero_is_null(type)) {
            LLVMTypeRef llvm = llvm_type(type);
            LLVMBuildMemSet(builder(), address,
                            LLVMConstInt(LLVMInt8TypeInContext(context()), 0, 0), LLVMSizeOf(llvm),
                            static_cast<unsigned>(std::min(abi_align(type), align)));
        } else if (!m_mir.types->holds_fixed_array(type)) {
            with_align(LLVMBuildStore(builder(), zero_constant(type), address), type, align);
        } else if (info.kind == type_kind_t::FIXED_ARRAY) {
            LLVMValueRef count = LLVMConstInt(m_i64, m_mir.types->element_count(type), 0);
            const std::uint64_t each =
                aligned_at(align, LLVMABISizeOfType(LLVMGetModuleDataLayout(m_module.get()),
                                                    llvm_type(info.inner)));
            for_each_element(address, llvm_type(info.inner), count,
                             [&](LLVMValueRef item) { put_zero(item, info.inner, each); });
        } else if (info.kind == type_kind_t::NULLABLE) {
            LLVMBuildStore(builder(), LLVMConstInt(m_bool, 0, 0),
                           LLVMBuildStructGEP2(builder(), llvm_type(type), address, 0, ""));
            put_zero(LLVMBuildStructGEP2(builder(), llvm_type(type), address, 1, ""), info.inner,
                     abi_align(info.inner));
        } else {
            for (std::uint32_t i = 0; i < info.fields.size(); ++i) {
                put_zero(field_address(type, address, i), info.fields[i].type,
                         aligned_at(align, field_offset(type, i)));
            }
        }
    }

    void generate(const evaluate_t& node) {
        std::visit([this](const auto& rvalue) { this->value(rvalue); }, node.value);
    }

    void generate(const retain_t& node) {
        if (const auto* place = std::get_if<place_t>(&node.value)) {
            for_each_reference(address_of(*place), type_of(*place), true);
        } else {
            call(m_retain, { value_of(node.value) });
        }
    }

    void generate(const release_t& node) {
        for_each_reference(address_of(node.target), type_of(node.target), false);
    }

    /// Marks a Global main has set, or panics where a function uses one it hasn't yet, which an
    /// earlier Global's initializer reached, or one the program has released at its end. Only a
    /// Global with a ready flag has either: in debug builds, each one main sets, and in release
    /// builds, one whose zero holds a null object.
    void generate(const ready_t& node) {
        // Only a ThreadLocal Global has a maker.
        if (const std::optional<function_ref_t>& maker = m_thread_makers[index(node.global)]) {
            make_thread_local(node, *maker);
            return;
        }

        LLVMValueRef flag = m_ready[index(node.global)];
        if (flag == nullptr) {
            return;
        }

        if (node.mark) {
            LLVMBuildStore(builder(), LLVMConstInt(m_i32, ready, 0), flag);
            return;
        }

        const std::string& name = m_mir.globals[index(node.global)].name;
        LLVMValueRef state = LLVMBuildLoad2(builder(), m_i32, flag, "");
        LLVMBasicBlockRef unready = add_block("unready");
        LLVMBasicBlockRef ok = add_block("ok");
        LLVMBuildCondBr(
            builder(),
            LLVMBuildICmp(builder(), LLVMIntEQ, state, LLVMConstInt(m_i32, ready, 0), ""), ok,
            unready);
        LLVMPositionBuilderAtEnd(builder(), unready);
        panic_if(LLVMBuildICmp(builder(), LLVMIntEQ, state, LLVMConstInt(m_i32, released, 0), ""),
                 std::format("'{}' is used after it's released, since Globals are released "
                             "last to first when the program ends",
                             name),
                 node.span);
        panic(std::format("'{}' is used before its initializer has run, since Globals "
                          "initialize in source order",
                          name),
              node.span);
        LLVMPositionBuilderAtEnd(builder(), ok);
    }

    /// Before a use of a ThreadLocal Global: the thread makes its own the first time, with its
    /// maker, and panics where its initializer reaches it, or where it's used after the thread
    /// released it.
    void make_thread_local(const ready_t& node, const function_ref_t& maker) {
        const std::size_t global = index(node.global);
        const std::string& name = m_mir.globals[global].name;
        LLVMValueRef state = LLVMBuildLoad2(builder(), m_i32, m_thread_states[global], "");
        LLVMBasicBlockRef unmade = add_block("unmade");
        LLVMBasicBlockRef ok = add_block("ok");
        LLVMBuildCondBr(
            builder(),
            LLVMBuildICmp(builder(), LLVMIntEQ, state, LLVMConstInt(m_i32, ready, 0), ""), ok,
            unmade);
        LLVMPositionBuilderAtEnd(builder(), unmade);
        panic_if(LLVMBuildICmp(builder(), LLVMIntEQ, state, LLVMConstInt(m_i32, released, 0), ""),
                 std::format("'{}' is used after it's released, since a thread releases its "
                             "ThreadLocal Globals as it ends",
                             name),
                 node.span);
        panic_if(LLVMBuildICmp(builder(), LLVMIntEQ, state, LLVMConstInt(m_i32, making, 0), ""),
                 std::format("'{}' is used before its initializer has run, since its "
                             "initializer reaches it",
                             name),
                 node.span);
        call(maker, {});
        LLVMBuildBr(builder(), ok);
        LLVMPositionBuilderAtEnd(builder(), ok);
    }

    // Terminators

    void generate(const goto_t& node) {
        LLVMBuildBr(builder(), m_blocks[index(node.target)]);
    }

    void generate(const branch_t& node) {
        LLVMBuildCondBr(builder(), value_of(node.condition), m_blocks[index(node.if_true)],
                        m_blocks[index(node.if_false)]);
    }

    /// An Async Function's coroutine: its frame, from the runtime, holds what lives across an
    /// Await. Its end frees the frame, and gives LLVM the handle.
    void begin_coroutine() {
        LLVMValueRef null = LLVMConstNull(m_ptr);
        m_coroutine_id =
            call_plain_intrinsic("llvm.coro.id", { LLVMConstInt(m_i32, 0, 0), null, null, null });
        LLVMValueRef size = call_intrinsic("llvm.coro.size", m_i64, {});
        LLVMValueRef frame = call(m_coroutine_alloc, { size });
        m_coroutine = call_plain_intrinsic("llvm.coro.begin", { m_coroutine_id, frame });
        LLVMBasicBlockRef entry = LLVMGetInsertBlock(builder());

        m_coroutine_cleanup = LLVMAppendBasicBlockInContext(context(), m_llvm_function, "free");
        m_coroutine_end = LLVMAppendBasicBlockInContext(context(), m_llvm_function, "end");
        LLVMPositionBuilderAtEnd(builder(), m_coroutine_cleanup);
        // In a debug build every named variable is used after each Await, here at its end, so the
        // coroutine's frame keeps it, and the debugger shows it once it resumes.
        if (full_debug_info()) {
            for (std::size_t i = 0; i < m_function->locals.size(); ++i) {
                const local_t& local = m_function->locals[i];
                if (!local.name.empty() && !local.by_ref) {
                    LLVMSetVolatile(
                        LLVMBuildLoad2(builder(), llvm_type(local.type), m_slots[i], ""), 1);
                }
            }
        }

        LLVMValueRef memory =
            call_plain_intrinsic("llvm.coro.free", { m_coroutine_id, m_coroutine });
        call(m_coroutine_free, { memory });
        LLVMBuildBr(builder(), m_coroutine_end);
        LLVMPositionBuilderAtEnd(builder(), m_coroutine_end);
        std::vector<LLVMValueRef> end{ m_coroutine, LLVMConstInt(m_bool, 0, 0) };
        const unsigned end_id = LLVMLookupIntrinsicID("llvm.coro.end", 13);
        if (LLVMCountParamTypes(LLVMIntrinsicGetType(context(), end_id, nullptr, 0)) == 3) {
            end.push_back(LLVMConstNull(LLVMTokenTypeInContext(context())));
        }

        call_plain_intrinsic("llvm.coro.end", std::move(end));
        LLVMBuildRet(builder(), m_coroutine);
        LLVMPositionBuilderAtEnd(builder(), entry);
    }

    /// Calls an LLVM intrinsic that isn't overloaded, like "llvm.coro.begin".
    LLVMValueRef call_plain_intrinsic(const std::string_view name,
                                      std::vector<LLVMValueRef> arguments) {
        const unsigned id = LLVMLookupIntrinsicID(name.data(), name.size());
        const function_ref_t intrinsic{
            .type = LLVMIntrinsicGetType(context(), id, nullptr, 0),
            .value = LLVMGetIntrinsicDeclaration(m_module.get(), id, nullptr, 0),
        };
        return call(intrinsic, std::move(arguments));
    }

    /// The coroutine stops; LLVM's switch says where it goes when it's resumed, or destroyed,
    /// which ends at the block that frees the frame.
    void generate(const suspend_t& node) {
        LLVMValueRef none = LLVMConstNull(LLVMTokenTypeInContext(context()));
        LLVMValueRef state =
            call_plain_intrinsic("llvm.coro.suspend", { none, LLVMConstInt(m_bool, 0, 0) });
        LLVMTypeRef i8 = LLVMInt8TypeInContext(context());
        LLVMValueRef choice = LLVMBuildSwitch(builder(), state, m_coroutine_end, 2);
        LLVMAddCase(choice, LLVMConstInt(i8, 0, 0), m_blocks[index(node.resume)]);
        LLVMAddCase(choice, LLVMConstInt(i8, 1, 0), m_blocks[index(node.cancel)]);
    }

    void generate(const return_t& node) {
        // An Async Function's Return ends its coroutine, whose result is in its Task.
        if (m_function->is_async) {
            LLVMBuildBr(builder(), m_coroutine_cleanup);
            return;
        }

        if (node.value) {
            LLVMBuildRet(builder(), value_of(*node.value));
        } else {
            LLVMBuildRetVoid(builder());
        }
    }

    void generate(const panic_t& node) {
        // A message with a NUL in it goes as a String, which is shown whole.
        if (node.text || node.message.contains('\0')) {
            LLVMValueRef text = node.text ? value_of(*node.text) : static_string(node.message);
            call(m_panic_string, { text, location(node.span) });
            LLVMBuildUnreachable(builder());
            return;
        }

        panic(node.message, node.span);
    }

    void generate(const unreachable_t& /*node*/) {
        LLVMBuildUnreachable(builder());
    }

    // Rvalues

    LLVMValueRef value(const use_t& node) {
        return value_of(node.value);
    }

    LLVMValueRef value(const unary_t& node) {
        const type_id_t type = type_of(node.operand);
        LLVMValueRef operand = value_of(node.operand);
        switch (node.op) {
        case unary_op_t::NOT:
        case unary_op_t::BIT_NOT:
            return LLVMBuildNot(builder(), operand, "");
        case unary_op_t::NEGATE:
            if (is_float(type)) {
                return LLVMBuildFNeg(builder(), operand, "");
            }

            // 0 - x, which only overflows for the most negative value.
            if (checked()) {
                return with_overflow("llvm.ssub.with.overflow", LLVMConstNull(LLVMTypeOf(operand)),
                                     operand, "-", node.span);
            }

            return LLVMBuildNeg(builder(), operand, "");
        }

        std::unreachable();
    }

    /// Integer + - * that panics on overflow.
    LLVMValueRef with_overflow(const std::string_view intrinsic, LLVMValueRef left,
                               LLVMValueRef right, const std::string_view op, const span_t span) {
        LLVMValueRef result = call_intrinsic(intrinsic, LLVMTypeOf(left), { left, right });
        panic_if(LLVMBuildExtractValue(builder(), result, 1, ""),
                 std::format("integer overflow in '{}'", op), span);
        return LLVMBuildExtractValue(builder(), result, 0, "");
    }

    LLVMValueRef value(const binary_t& node) {
        const type_id_t type = on_target(type_of(node.left), m_integers);
        if (is_nullable(type)) {
            return compare_nullable(node, type);
        }

        LLVMValueRef left = value_of(node.left);
        LLVMValueRef right = value_of(node.right);
        // Ptrs, CStrings, and Callbacks compare their addresses.
        if (is_pointer(type) || type == type_id_t::CSTRING || is_callback(type)) {
            return LLVMBuildICmp(builder(), node.op == binary_op_t::EQUAL ? LLVMIntEQ : LLVMIntNE,
                                 left, right, "");
        }

        if (is_float(type)) {
            return float_operation(node.op, type, left, right);
        }

        if (type == type_id_t::BOOL) {
            switch (node.op) {
            case binary_op_t::AND:
                return LLVMBuildAnd(builder(), left, right, "");
            case binary_op_t::OR:
                return LLVMBuildOr(builder(), left, right, "");
            case binary_op_t::EQUAL:
                return LLVMBuildICmp(builder(), LLVMIntEQ, left, right, "");
            default:
                return LLVMBuildICmp(builder(), LLVMIntNE, left, right, "");
            }
        }

        const bool is_signed_type = is_signed(type);
        if (node.overflows) {
            return overflows(node.op, type, left, right);
        }

        // Lowering marks arithmetic it adds itself, like a For loop's counting, as wrapping.
        const bool check = checked() && !node.wrapping;
        switch (node.op) {
        case binary_op_t::ADD:
            if (check) {
                return with_overflow(is_signed_type ? "llvm.sadd.with.overflow"
                                                    : "llvm.uadd.with.overflow",
                                     left, right, "+", node.span);
            }

            return LLVMBuildAdd(builder(), left, right, "");
        case binary_op_t::SUBTRACT:
            if (check) {
                return with_overflow(is_signed_type ? "llvm.ssub.with.overflow"
                                                    : "llvm.usub.with.overflow",
                                     left, right, "-", node.span);
            }

            return LLVMBuildSub(builder(), left, right, "");
        case binary_op_t::MULTIPLY:
            if (check) {
                return with_overflow(is_signed_type ? "llvm.smul.with.overflow"
                                                    : "llvm.umul.with.overflow",
                                     left, right, "*", node.span);
            }

            return LLVMBuildMul(builder(), left, right, "");
        case binary_op_t::DIVIDE:
        case binary_op_t::REMAINDER:
            return divide(node.op, type, left, right, node.span);
        case binary_op_t::POWER:
            return power(type, left, right, node.span);
        case binary_op_t::SHIFT_LEFT:
        case binary_op_t::SHIFT_RIGHT:
            return shift(node.op, type, left, right, node.span);
        case binary_op_t::BIT_AND:
            return LLVMBuildAnd(builder(), left, right, "");
        case binary_op_t::BIT_OR:
            return LLVMBuildOr(builder(), left, right, "");
        case binary_op_t::BIT_XOR:
            return LLVMBuildXor(builder(), left, right, "");
        case binary_op_t::EQUAL:
            return LLVMBuildICmp(builder(), LLVMIntEQ, left, right, "");
        case binary_op_t::NOT_EQUAL:
            return LLVMBuildICmp(builder(), LLVMIntNE, left, right, "");
        case binary_op_t::LESS:
            return LLVMBuildICmp(builder(), is_signed_type ? LLVMIntSLT : LLVMIntULT, left, right,
                                 "");
        case binary_op_t::LESS_EQUAL:
            return LLVMBuildICmp(builder(), is_signed_type ? LLVMIntSLE : LLVMIntULE, left, right,
                                 "");
        case binary_op_t::GREATER:
            return LLVMBuildICmp(builder(), is_signed_type ? LLVMIntSGT : LLVMIntUGT, left, right,
                                 "");
        case binary_op_t::GREATER_EQUAL:
            return LLVMBuildICmp(builder(), is_signed_type ? LLVMIntSGE : LLVMIntUGE, left, right,
                                 "");
        default:
            std::unreachable();
        }
    }

    /// == or != on a T?. A String? or Class? compares references, like Classes do. Lowering only
    /// compares any other T? with Null, which asks whether it holds a value.
    LLVMValueRef compare_nullable(const binary_t& node, const type_id_t type) {
        const LLVMIntPredicate predicate = node.op == binary_op_t::EQUAL ? LLVMIntEQ : LLVMIntNE;
        if (is_nullable_reference(type)) {
            return LLVMBuildICmp(builder(), predicate, value_of(node.left), value_of(node.right),
                                 "");
        }

        const operand_t& other = is_null(node.left) ? node.right : node.left;
        LLVMValueRef holds = LLVMBuildExtractValue(builder(), value_of(other), 0, "");
        return LLVMBuildICmp(builder(), predicate, holds, LLVMConstInt(m_bool, 0, 0), "");
    }

    /// Float comparisons are false when either side is NaN, except !=.
    LLVMValueRef float_operation(const binary_op_t op, const type_id_t type, LLVMValueRef left,
                                 LLVMValueRef right) {
        switch (op) {
        case binary_op_t::ADD:
            return LLVMBuildFAdd(builder(), left, right, "");
        case binary_op_t::SUBTRACT:
            return LLVMBuildFSub(builder(), left, right, "");
        case binary_op_t::MULTIPLY:
            return LLVMBuildFMul(builder(), left, right, "");
        case binary_op_t::DIVIDE:
            return LLVMBuildFDiv(builder(), left, right, "");
        case binary_op_t::REMAINDER:
            return LLVMBuildFRem(builder(), left, right, "");
        case binary_op_t::POWER:
            return power(left, right);
        case binary_op_t::EQUAL:
            return LLVMBuildFCmp(builder(), LLVMRealOEQ, left, right, "");
        case binary_op_t::NOT_EQUAL:
            return LLVMBuildFCmp(builder(), LLVMRealUNE, left, right, "");
        case binary_op_t::LESS:
            return LLVMBuildFCmp(builder(), LLVMRealOLT, left, right, "");
        case binary_op_t::LESS_EQUAL:
            return LLVMBuildFCmp(builder(), LLVMRealOLE, left, right, "");
        case binary_op_t::GREATER:
            return LLVMBuildFCmp(builder(), LLVMRealOGT, left, right, "");
        case binary_op_t::GREATER_EQUAL:
            return LLVMBuildFCmp(builder(), LLVMRealOGE, left, right, "");
        default:
            std::unreachable();
        }
    }

    /// Whether integer + - * overflows, from LLVM's intrinsics, or / divides by zero or computes
    /// MIN / -1: a Bool.
    LLVMValueRef overflows(const binary_op_t op, const type_id_t type, LLVMValueRef left,
                           LLVMValueRef right) {
        const bool is_signed_type = is_signed(type);
        LLVMTypeRef llvm = LLVMTypeOf(left);
        if (op == binary_op_t::DIVIDE) {
            LLVMValueRef by_zero =
                LLVMBuildICmp(builder(), LLVMIntEQ, right, LLVMConstNull(llvm), "");
            if (!is_signed_type) {
                return by_zero;
            }

            const unsigned long long min = 1ULL << (bit_width(type) - 1);
            LLVMValueRef is_min =
                LLVMBuildICmp(builder(), LLVMIntEQ, left, LLVMConstInt(llvm, min, 0), "");
            LLVMValueRef is_minus_one =
                LLVMBuildICmp(builder(), LLVMIntEQ, right, LLVMConstAllOnes(llvm), "");
            return LLVMBuildOr(builder(), by_zero,
                               LLVMBuildAnd(builder(), is_min, is_minus_one, ""), "");
        }

        std::string_view intrinsic =
            is_signed_type ? "llvm.smul.with.overflow" : "llvm.umul.with.overflow";
        if (op == binary_op_t::ADD) {
            intrinsic = is_signed_type ? "llvm.sadd.with.overflow" : "llvm.uadd.with.overflow";
        } else if (op == binary_op_t::SUBTRACT) {
            intrinsic = is_signed_type ? "llvm.ssub.with.overflow" : "llvm.usub.with.overflow";
        }

        LLVMValueRef result = call_intrinsic(intrinsic, llvm, { left, right });
        return LLVMBuildExtractValue(builder(), result, 1, "");
    }

    /// Division by zero always panics. MIN / -1 overflows: debug builds panic, and release builds
    /// divide by 1 instead, which gives the wrapped result for both / and %.
    LLVMValueRef divide(const binary_op_t op, const type_id_t type, LLVMValueRef left,
                        LLVMValueRef right, const span_t span) {
        LLVMTypeRef llvm = LLVMTypeOf(left);
        panic_if(LLVMBuildICmp(builder(), LLVMIntEQ, right, LLVMConstNull(llvm), ""),
                 "division by zero", span);
        if (!is_signed(type)) {
            return op == binary_op_t::DIVIDE ? LLVMBuildUDiv(builder(), left, right, "")
                                             : LLVMBuildURem(builder(), left, right, "");
        }

        const unsigned long long min = 1ULL << (bit_width(type) - 1);
        LLVMValueRef is_min =
            LLVMBuildICmp(builder(), LLVMIntEQ, left, LLVMConstInt(llvm, min, 0), "");
        LLVMValueRef is_minus_one =
            LLVMBuildICmp(builder(), LLVMIntEQ, right, LLVMConstAllOnes(llvm), "");
        LLVMValueRef overflows = LLVMBuildAnd(builder(), is_min, is_minus_one, "");
        if (checked()) {
            panic_if(overflows, std::format("integer overflow in '{}'", spelling(op)), span);
        } else {
            right = LLVMBuildSelect(builder(), overflows, LLVMConstInt(llvm, 1, 0), right, "");
        }

        return op == binary_op_t::DIVIDE ? LLVMBuildSDiv(builder(), left, right, "")
                                         : LLVMBuildSRem(builder(), left, right, "");
    }

    /// Integer powers go through the runtime, in 64 bits.
    LLVMValueRef power(const type_id_t type, LLVMValueRef left, LLVMValueRef right,
                       const span_t span) {
        const bool is_signed_type = is_signed(type);
        LLVMValueRef base = LLVMBuildIntCast2(builder(), left, m_i64, is_signed_type ? 1 : 0, "");
        LLVMValueRef exponent =
            LLVMBuildIntCast2(builder(), right, m_i64, is_signed_type ? 1 : 0, "");
        LLVMValueRef result = call(is_signed_type ? m_power_int : m_power_uint,
                                   {
                                       base,
                                       exponent,
                                       LLVMConstInt(m_i32, bit_width(type), 0),
                                       LLVMConstInt(m_i32, checked() ? 1U : 0U, 0),
                                       location(span),
                                   });
        return LLVMBuildIntCast2(builder(), result, LLVMTypeOf(left), 0, "");
    }

    /// The amount can be any integer type. Out of range, debug builds panic and release builds
    /// mask it.
    LLVMValueRef shift(const binary_op_t op, const type_id_t type, LLVMValueRef left,
                       LLVMValueRef amount, const span_t span) {
        const unsigned bits = bit_width(type);
        LLVMTypeRef amount_type = LLVMTypeOf(amount);
        if (checked()) {
            // Unsigned, so a negative amount is out of range too.
            LLVMValueRef out_of_range = LLVMBuildICmp(builder(), LLVMIntUGE, amount,
                                                      LLVMConstInt(amount_type, bits, 0), "");
            panic_if(out_of_range, std::format("the shift amount must be from 0 to {}", bits - 1),
                     span);
        } else {
            amount = LLVMBuildAnd(builder(), amount, LLVMConstInt(amount_type, bits - 1, 0), "");
        }

        amount = LLVMBuildIntCast2(builder(), amount, LLVMTypeOf(left), 0, "");
        if (op == binary_op_t::SHIFT_LEFT) {
            return LLVMBuildShl(builder(), left, amount, "");
        }

        return is_signed(type) ? LLVMBuildAShr(builder(), left, amount, "")
                               : LLVMBuildLShr(builder(), left, amount, "");
    }

    LLVMValueRef value(const cast_t& node) {
        const type_id_t from = type_of(node.value);
        LLVMValueRef value = value_of(node.value);
        if (is_nullable(node.type)) {
            return to_nullable(value, from, node.type, node.span);
        }

        return convert(value, from, node.type, node.span);
    }

    /// A T, or a T?, as a U? whose U the T converts to. A String? or Class? is the reference
    /// either way; any other gets the converted value and the flag. A T? as a U? of the same
    /// depth keeps its flag, and in a deeper one it's wrapped, so a U?? holds its Null.
    LLVMValueRef to_nullable(LLVMValueRef value, const type_id_t from, const type_id_t to,
                             const span_t span) {
        if (from == to || is_nullable_reference(to)) {
            return value;
        }

        LLVMValueRef holds = LLVMConstInt(m_bool, 1, 0);
        type_id_t from_inner = from;
        if (is_nullable(from) && nullable_depth(from) == nullable_depth(to)) {
            if (is_nullable_reference(from)) {
                holds = LLVMBuildIsNotNull(builder(), value, "");
            } else {
                holds = LLVMBuildExtractValue(builder(), value, 0, "");
                value = LLVMBuildExtractValue(builder(), value, 1, "");
            }

            from_inner = inner_of(from);
        }

        value = is_nullable(inner_of(to)) ? to_nullable(value, from_inner, inner_of(to), span)
                                          : convert(value, from_inner, inner_of(to), span);
        LLVMValueRef result = LLVMGetUndef(llvm_type(to));
        result = LLVMBuildInsertValue(builder(), result, holds, 0, "");
        return LLVMBuildInsertValue(builder(), result, value, 1, "");
    }

    /// Between numbers, or from a Bool to an integer. An object of a Class is the same
    /// reference as an object of the one it extends, or of an Interface it implements, as an
    /// array is, and an Enum is its integer type.
    LLVMValueRef convert(LLVMValueRef value, const type_id_t from, const type_id_t to,
                         const span_t span) {
        if (is_enum(from) || is_enum(to)) {
            return convert(value, is_enum(from) ? inner_of(from) : from,
                           is_enum(to) ? inner_of(to) : to, span);
        }

        // A Weak<T> is made from the reference, or from null for Null.
        LLVMTypeRef target = llvm_type(to);
        if (from == to || ((is_object(from) || is_array(from)) && is_object(to)) || is_weak(to)) {
            return value;
        }

        // A Ptr, CString, or Callback is an address, which an integer holds.
        const auto is_address = [this](const type_id_t type) {
            return is_pointer(type) || type == type_id_t::CSTRING ||
                   m_mir.types->get(type).kind == type_kind_t::CALLBACK;
        };
        const bool from_address = is_address(from);
        const bool to_address = is_address(to);
        if (from_address && to_address) {
            return value;
        }

        if (from_address) {
            return LLVMBuildPtrToInt(builder(), value, target, "");
        }

        if (to_address) {
            return LLVMBuildIntToPtr(builder(), value, target, "");
        }

        if (from == type_id_t::BOOL) {
            return LLVMBuildZExt(builder(), value, target, "");
        }

        if (from == type_id_t::CHAR) {
            return LLVMBuildIntCast2(builder(), value, target, 0, "");
        }

        if (to == type_id_t::CHAR) {
            return to_char(value, from, span);
        }

        // C's integers are the target's.
        const bool from_signed = is_signed(on_target(from, m_integers));
        if (is_integer(from) && is_integer(to)) {
            return LLVMBuildIntCast2(builder(), value, target, from_signed ? 1 : 0, "");
        }

        if (is_integer(from)) {
            return from_signed ? LLVMBuildSIToFP(builder(), value, target, "")
                               : LLVMBuildUIToFP(builder(), value, target, "");
        }

        if (is_float(to)) {
            return LLVMBuildFPCast(builder(), value, target, "");
        }

        // Float to integer drops the fraction, and the rest has to fit. NaN never does.
        LLVMTypeRef source = LLVMTypeOf(value);
        LLVMValueRef whole = call_intrinsic("llvm.trunc", source, { value });
        const type_id_t integer = on_target(to, m_integers);
        const bool to_signed = is_signed(integer);
        const double limit =
            std::ldexp(1.0, static_cast<int>(bit_width(integer)) - (to_signed ? 1 : 0));
        LLVMValueRef above_low =
            to_signed
                ? LLVMBuildFCmp(builder(), LLVMRealOGE, whole, LLVMConstReal(source, -limit), "")
                : LLVMBuildFCmp(builder(), LLVMRealOGT, whole, LLVMConstReal(source, -1.0), "");
        LLVMValueRef below_high =
            LLVMBuildFCmp(builder(), LLVMRealOLT, whole, LLVMConstReal(source, limit), "");
        LLVMValueRef fits = LLVMBuildAnd(builder(), above_low, below_high, "");
        panic_if(LLVMBuildNot(builder(), fits, ""),
                 std::format("the value doesn't fit in {}", m_mir.types->name(to)), span);
        return to_signed ? LLVMBuildFPToSI(builder(), whole, target, "")
                         : LLVMBuildFPToUI(builder(), whole, target, "");
    }

    /// An integer of type `from` as a Char, which panics at `span` unless it's a Unicode scalar
    /// value: from 0 to 0x10FFFF, but not a surrogate, 0xD800 to 0xDFFF. As an unsigned 64-bit
    /// number, a negative one is past them all.
    LLVMValueRef to_char(LLVMValueRef value, const type_id_t from, const span_t span) {
        LLVMValueRef wide = LLVMBuildIntCast2(builder(), value, m_i64, is_signed(from) ? 1 : 0, "");
        const auto at_most = [&](const std::uint64_t limit) {
            return LLVMBuildICmp(builder(), LLVMIntULE, wide, LLVMConstInt(m_i64, limit, 0), "");
        };
        LLVMValueRef surrogate = LLVMBuildAnd(
            builder(),
            LLVMBuildICmp(builder(), LLVMIntUGE, wide, LLVMConstInt(m_i64, 0xD800, 0), ""),
            at_most(0xDFFF), "");
        LLVMValueRef fits =
            LLVMBuildAnd(builder(), at_most(0x10FFFF), LLVMBuildNot(builder(), surrogate, ""), "");
        panic_if(LLVMBuildNot(builder(), fits, ""),
                 "the value isn't a Unicode scalar value, which a Char holds", span);
        return LLVMBuildTrunc(builder(), wide, m_i32, "");
    }

    LLVMValueRef value(const address_of_t& node) {
        return address_of(node.place);
    }

    /// A Ptr's steps are its T's size, and a count of them is an Int64.
    LLVMValueRef value(const pointer_t& node) {
        const type_id_t type = type_of(node.left);
        LLVMTypeRef element = llvm_type(inner_of(type));
        LLVMValueRef left = value_of(node.left);
        if (is_pointer(type_of(node.right))) {
            return LLVMBuildPtrDiff2(builder(), element, left, value_of(node.right), "");
        }

        LLVMValueRef count = to_int64(node.right);
        if (node.op == binary_op_t::SUBTRACT) {
            count = LLVMBuildNeg(builder(), count, "");
        }

        return LLVMBuildGEP2(builder(), element, left, &count, 1, "");
    }

    /// A call through the Method table goes to the slot's function in the table of the
    /// object's Class.
    LLVMValueRef value(const call_t& node) {
        if (const auto found = m_c_signatures.find(index(node.function));
            found != m_c_signatures.end()) {
            return call_c_structs(m_functions[index(node.function)], found->second, node);
        }

        std::vector<LLVMValueRef> arguments;
        arguments.reserve(node.arguments.size());
        for (const call_argument_t& argument : node.arguments) {
            arguments.push_back(argument.by_ref ? address_of(std::get<place_t>(argument.value))
                                                : value_of(argument.value));
        }

        // A @PanicsAtCaller function takes where its call is, or null where no code calls it. In
        // another one's code, it takes the place that one's caller gives, which is null where
        // the caller has none, so its panics report where they are.
        if (m_mir.functions[index(node.function)].panics_at_caller) {
            LLVMValueRef place = caller_place();
            if (place == nullptr) {
                place = node.place ? own_location(*node.place) : LLVMConstNull(m_ptr);
            }

            arguments.push_back(place);
        }

        function_ref_t function = m_functions[index(node.function)];
        if (node.interface != type_id_t::INVALID && node.slot) {
            function.value = interface_method(arguments[0], node.interface, *node.slot);
        } else if (node.slot) {
            function.value = method_of(arguments[0], *node.slot);
        }

        return call(function, std::move(arguments));
    }

    /// The function in a slot of the table that an object's Class has for an Interface, which
    /// the runtime finds.
    LLVMValueRef interface_method(LLVMValueRef object, const type_id_t interface,
                                  const std::uint32_t slot) {
        LLVMValueRef table = call(m_interface_methods, { object, interface_info(interface) });
        LLVMValueRef position = LLVMConstInt(m_i64, slot, 0);
        LLVMValueRef entry = LLVMBuildGEP2(builder(), m_ptr, table, &position, 1, "");
        return LLVMBuildLoad2(builder(), m_ptr, entry, "");
    }

    /// The function in a slot of an object's Method table, which its Class's info holds.
    LLVMValueRef method_of(LLVMValueRef object, const std::uint32_t slot) {
        LLVMValueRef type_field = LLVMBuildStructGEP2(builder(), m_object_header, object, 1, "");
        LLVMValueRef type = LLVMBuildLoad2(builder(), m_ptr, type_field, "");
        std::array<LLVMValueRef, 3> path{
            LLVMConstInt(m_i32, 0, 0),
            LLVMConstInt(m_i32, methods_field, 0),
            LLVMConstInt(m_i64, slot, 0),
        };
        LLVMValueRef entry = LLVMBuildGEP2(builder(), m_class_header, type, path.data(),
                                           static_cast<unsigned>(path.size()), "");
        return LLVMBuildLoad2(builder(), m_ptr, entry, "");
    }

    /// An Atomic's operation, in one order that every thread sees. A Bool goes in and out of
    /// its byte.
    LLVMValueRef value(const atomic_t& node) {
        const bool flag = inner_of(node.type) == type_id_t::BOOL;
        LLVMTypeRef storage = llvm_type(node.type);
        const auto in = [&](const operand_t& operand) {
            LLVMValueRef given = value_of(operand);
            return flag ? LLVMBuildZExt(builder(), given, storage, "") : given;
        };
        const auto out = [&](LLVMValueRef held) {
            return flag ? LLVMBuildTrunc(builder(), held, m_bool, "") : held;
        };

        if (node.op == atomic_op_t::MAKE || !node.target) {
            return in(node.operands.front());
        }

        constexpr LLVMAtomicOrdering order = LLVMAtomicOrderingSequentiallyConsistent;
        const auto bytes = static_cast<unsigned>(LLVMGetIntTypeWidth(storage) / 8);
        LLVMValueRef address = address_of(*node.target);
        const auto modify = [&](const LLVMAtomicRMWBinOp op) {
            return out(
                LLVMBuildAtomicRMW(builder(), op, address, in(node.operands.front()), order, 0));
        };

        switch (node.op) {
        case atomic_op_t::LOAD: {
            LLVMValueRef loaded = LLVMBuildLoad2(builder(), storage, address, "");
            LLVMSetOrdering(loaded, order);
            LLVMSetAlignment(loaded, bytes);
            return out(loaded);
        }
        case atomic_op_t::STORE: {
            LLVMValueRef stored = LLVMBuildStore(builder(), in(node.operands.front()), address);
            LLVMSetOrdering(stored, order);
            LLVMSetAlignment(stored, bytes);
            return stored;
        }
        case atomic_op_t::ADD:
            return modify(LLVMAtomicRMWBinOpAdd);
        case atomic_op_t::SUBTRACT:
            return modify(LLVMAtomicRMWBinOpSub);
        case atomic_op_t::EXCHANGE:
            return modify(LLVMAtomicRMWBinOpXchg);
        default: {
            LLVMValueRef pair = LLVMBuildAtomicCmpXchg(builder(), address, in(node.operands[0]),
                                                       in(node.operands[1]), order, order, 0);
            return LLVMBuildExtractValue(builder(), pair, 1, "");
        }
        }
    }

    /// A new Channel, of a Class made for its type, or a new Scheduler.
    LLVMValueRef value(const channel_t& node) {
        if (m_mir.types->get(node.type).kind == type_kind_t::SCHEDULER) {
            return call(m_scheduler_new, { scheduler_class(node.type) });
        }

        LLVMValueRef size = LLVMSizeOf(llvm_type(inner_of(node.type)));
        return call(m_channel_new, {
                                       channel_class(node.type),
                                       size,
                                       value_of(node.capacity),
                                       location(node.span),
                                   });
    }

    /// A Channel type's fb_class_t, made the first time it's needed. Threads share its objects.
    LLVMValueRef channel_class(const type_id_t type) {
        if (const auto found = m_classes.find(type); found != m_classes.end()) {
            return found->second;
        }

        const std::string name = m_mir.types->qualified_name(type);
        const array_class_t functions{
            .type = type,
            .release = declare_internal(std::format("fb.{}.release", name), m_void, { m_ptr }),
            .visit =
                declare_internal(std::format("fb.{}.visit", name), m_void, { m_ptr, m_ptr, m_ptr }),
        };
        LLVMValueRef info = class_value(type, LLVMSizeOf(m_channel_type), std::nullopt,
                                        functions.release, functions.visit, std::nullopt,
                                        { LLVMConstNull(m_ptr), LLVMConstInt(m_i64, 0, 0) },
                                        LLVMConstNull(m_ptr), {}, true);
        const std::string global_name = std::format("fb.{}.class", name);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(info), global_name.c_str());
        LLVMSetInitializer(global, info);
        set_linkage(global, shared_type(type) ? mir_linkage_t::SHARED : mir_linkage_t::INTERNAL);
        m_classes.emplace(type, global);
        m_channel_classes.push_back(functions);
        return global;
    }

    /// The Scheduler's fb_class_t, made the first time it's needed. Its objects stay on the main
    /// thread.
    LLVMValueRef scheduler_class(const type_id_t type) {
        if (const auto found = m_classes.find(type); found != m_classes.end()) {
            return found->second;
        }

        const array_class_t functions{
            .type = type,
            .release = declare_internal("fb.Scheduler.release", m_void, { m_ptr }),
            .visit = declare_internal("fb.Scheduler.visit", m_void, { m_ptr, m_ptr, m_ptr }),
        };
        std::array fields{ m_object_header, m_ptr };
        LLVMTypeRef object = LLVMStructTypeInContext(context(), fields.data(),
                                                     static_cast<unsigned>(fields.size()), 0);
        LLVMValueRef info =
            class_value(type, LLVMSizeOf(object), std::nullopt, functions.release, functions.visit,
                        std::nullopt, { LLVMConstNull(m_ptr), LLVMConstInt(m_i64, 0, 0) },
                        LLVMConstNull(m_ptr), {}, false);
        LLVMValueRef global = LLVMAddGlobal(m_module.get(), LLVMTypeOf(info), "fb.Scheduler.class");
        LLVMSetInitializer(global, info);
        LLVMSetLinkage(global, LLVMInternalLinkage);
        m_classes.emplace(type, global);
        m_scheduler_class = functions;
        return global;
    }

    /// The Scheduler's functions: its release frees what the runtime keeps for it, and its visit
    /// visits nothing, since the runtime holds its Tasks.
    void generate_scheduler_functions() {
        if (!m_scheduler_class) {
            return;
        }

        const array_class_t& functions = *m_scheduler_class;
        LLVMValueRef release = functions.release.value;
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), release, "entry"));
        call(m_scheduler_free, { LLVMGetParam(release, 0) });
        LLVMBuildRetVoid(builder());
        LLVMValueRef visit = functions.visit.value;
        LLVMPositionBuilderAtEnd(builder(),
                                 LLVMAppendBasicBlockInContext(context(), visit, "entry"));
        LLVMBuildRetVoid(builder());
    }

    /// Each Channel type's functions: its release releases the elements left, then frees the
    /// ring and the lock, and the runtime frees the object. Its visit goes over the elements left
    /// in the ring, for the leak report, once no thread uses the Channel.
    void generate_channel_functions() {
        for (const array_class_t& functions : m_channel_classes) {
            const type_id_t element = inner_of(functions.type);
            LLVMValueRef release = functions.release.value;
            LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(context(), release, "entry");
            LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(context(), release, "next");
            LLVMBasicBlockRef one = LLVMAppendBasicBlockInContext(context(), release, "one");
            LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(context(), release, "done");
            LLVMValueRef channel = LLVMGetParam(release, 0);
            LLVMPositionBuilderAtEnd(builder(), entry);
            LLVMBuildBr(builder(), next);
            LLVMPositionBuilderAtEnd(builder(), next);
            LLVMValueRef left = call(m_channel_take_left, { channel });
            LLVMBuildCondBr(builder(), LLVMBuildIsNull(builder(), left, ""), done, one);
            LLVMPositionBuilderAtEnd(builder(), one);
            if (m_mir.types->has_references(element)) {
                for_each_reference(left, element, false);
            }

            LLVMBuildBr(builder(), next);
            LLVMPositionBuilderAtEnd(builder(), done);
            call(m_channel_free, { channel });
            LLVMBuildRetVoid(builder());

            // The visit goes over the elements in the ring, oldest first, for the leak report,
            // once no thread uses the Channel.
            LLVMValueRef visit = functions.visit.value;
            LLVMPositionBuilderAtEnd(builder(),
                                     LLVMAppendBasicBlockInContext(context(), visit, "entry"));
            if (holds_objects(element)) {
                LLVMValueRef index = LLVMBuildAlloca(builder(), m_i64, "index");
                LLVMBuildStore(builder(), LLVMConstInt(m_i64, 0, 0), index);
                LLVMBasicBlockRef head = LLVMAppendBasicBlockInContext(context(), visit, "head");
                LLVMBasicBlockRef each = LLVMAppendBasicBlockInContext(context(), visit, "each");
                LLVMBasicBlockRef end = LLVMAppendBasicBlockInContext(context(), visit, "end");
                LLVMBuildBr(builder(), head);
                LLVMPositionBuilderAtEnd(builder(), head);
                LLVMValueRef at = LLVMBuildLoad2(builder(), m_i64, index, "");
                LLVMValueRef item = call(m_channel_element, { LLVMGetParam(visit, 0), at });
                LLVMBuildCondBr(builder(), LLVMBuildIsNull(builder(), item, ""), end, each);
                LLVMPositionBuilderAtEnd(builder(), each);
                visit_objects(item, element, visit, LLVMConstNull(m_ptr));
                LLVMBuildStore(builder(),
                               LLVMBuildAdd(builder(), at, LLVMConstInt(m_i64, 1, 0), ""), index);
                LLVMBuildBr(builder(), head);
                LLVMPositionBuilderAtEnd(builder(), end);
            }

            LLVMBuildRetVoid(builder());
        }
    }

    /// Takes or lets go of a Mutex, through the runtime.
    LLVMValueRef value(const lock_t& node) {
        LLVMValueRef address = address_of(node.target);
        if (node.unlock) {
            return call(m_mutex_unlock, { address });
        }

        return call(m_mutex_lock, { address, location(node.span) });
    }

    /// A function value's code is in slot 0 of its object's Method table. It takes the object
    /// first, then the arguments.
    LLVMValueRef value(const invoke_t& node) {
        if (is_callback(type_of(node.callee))) {
            return call_callback(node);
        }

        const type_t& func = m_mir.types->get(type_of(node.callee));
        std::vector<LLVMTypeRef> parameters{ m_ptr };
        std::vector<LLVMValueRef> arguments{ value_of(node.callee) };
        for (std::size_t i = 0; i < node.arguments.size(); ++i) {
            parameters.push_back(llvm_type(func.parameters[i]));
            arguments.push_back(value_of(node.arguments[i]));
        }

        // What it throws goes where a Function's does: an Error? passed last, by reference.
        if (node.error) {
            parameters.push_back(m_ptr);
            arguments.push_back(address_of(*node.error));
        }

        const function_ref_t code{
            .type = LLVMFunctionType(llvm_type(func.inner), parameters.data(),
                                     static_cast<unsigned>(parameters.size()), 0),
            .value = method_of(arguments.front(), 0),
        };
        return call(code, std::move(arguments));
    }

    /// A Callback's call, by the C ABI, through its address.
    LLVMValueRef call_callback(const invoke_t& node) {
        const type_id_t type = type_of(node.callee);
        const type_t& info = m_mir.types->get(type);
        if (const c_shape_t shape = shape_of_callback(type); has_structs(shape)) {
            return call_callback_structs(node, shape);
        }

        std::vector<LLVMValueRef> arguments;
        arguments.reserve(node.arguments.size());
        for (const operand_t& argument : node.arguments) {
            arguments.push_back(value_of(argument));
        }

        // A debug build panics on a Null Callback, as on a Null Ptr's Value.
        LLVMValueRef callee = value_of(node.callee);
        if (checked()) {
            panic_if(LLVMBuildIsNull(builder(), callee, ""), "the Callback is Null", node.span);
        }

        LLVMValueRef made =
            call({ .type = callback_type(type), .value = callee }, std::move(arguments));
        extend_call_for_c(made, 0, info.inner);
        for (std::size_t i = 0; i < info.parameters.size(); ++i) {
            extend_call_for_c(made, static_cast<unsigned>(i + 1), info.parameters[i]);
        }

        return made;
    }

    /// A Callback's call that passes or gets a Struct by value, as clang's call of a C function
    /// pointer does.
    LLVMValueRef call_callback_structs(const invoke_t& node, const c_shape_t& shape) {
        c_signature_t signature;
        LLVMTypeRef type = c_struct_function_type(shape, signature);
        std::vector<c_argument_t> arguments;
        arguments.reserve(node.arguments.size());
        for (const operand_t& argument : node.arguments) {
            arguments.push_back({ .value = value_of(argument), .type = type_of(argument) });
        }

        LLVMValueRef callee = value_of(node.callee);
        if (checked()) {
            panic_if(LLVMBuildIsNull(builder(), callee, ""), "the Callback is Null", node.span);
        }

        c_arguments_t passed = pass_to_c(signature, shape.result, arguments);
        LLVMValueRef made = call({ .type = type, .value = callee }, std::move(passed.values));
        add_c_attributes(shape, signature,
                         [made](const unsigned index, LLVMAttributeRef attribute) {
                             LLVMAddCallSiteAttribute(made, index, attribute);
                         });
        return from_c(made, signature, shape.result, passed.result_memory);
    }

    LLVMValueRef value(const aggregate_t& node) {
        // A union's only aggregate is its zero, its Fields' defaults, which are all zero bytes;
        // another Struct laid out by C has its Fields in its body, and zeros between them.
        if (const c_struct_layout_t* laid = c_struct_of(node.type)) {
            if (laid->elements.empty()) {
                return LLVMConstNull(llvm_type(node.type));
            }

            LLVMValueRef body = LLVMConstNull(laid->body);
            for (std::size_t i = 0; i < node.fields.size(); ++i) {
                body = LLVMBuildInsertValue(builder(), body, value_of(node.fields[i]),
                                            laid->elements[i], "");
            }

            return LLVMBuildInsertValue(builder(), LLVMConstNull(llvm_type(node.type)), body, 1,
                                        "");
        }

        LLVMValueRef result = LLVMGetUndef(llvm_type(node.type));
        for (std::size_t i = 0; i < node.fields.size(); ++i) {
            result = LLVMBuildInsertValue(builder(), result, value_of(node.fields[i]),
                                          static_cast<unsigned>(i), "");
        }

        return result;
    }

    /// A new T[] holding the elements, or a fixed array's value made of them.
    LLVMValueRef value(const array_t& node) {
        const type_id_t element = inner_of(node.type);
        if (is_fixed_array(node.type)) {
            LLVMValueRef result = LLVMGetUndef(llvm_type(node.type));
            for (std::size_t i = 0; i < node.elements.size(); ++i) {
                result = LLVMBuildInsertValue(builder(), result, value_of(node.elements[i]),
                                              static_cast<unsigned>(i), "");
            }

            return result;
        }

        LLVMValueRef count = LLVMConstInt(m_i64, node.elements.size(), 0);
        LLVMValueRef size = LLVMSizeOf(llvm_type(element));
        LLVMValueRef array = call(m_array_new, { array_class(node.type), size, count });
        for (std::size_t i = 0; i < node.elements.size(); ++i) {
            LLVMValueRef position = LLVMConstInt(m_i64, i, 0);
            LLVMValueRef data = LLVMBuildLoad2(
                builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, array, 4, ""), "");
            LLVMBuildStore(builder(), value_of(node.elements[i]),
                           LLVMBuildGEP2(builder(), llvm_type(element), data, &position, 1, ""));
        }

        return array;
    }

    LLVMValueRef value(const zero_t& node) {
        return zero_constant(node.type);
    }

    LLVMValueRef value(const new_t& node) {
        return call(m_object_new, { m_classes.at(node.type) });
    }

    LLVMValueRef value(const is_t& node) {
        LLVMValueRef is = call(is_interface(node.type) ? m_object_implements : m_object_is,
                               { value_of(node.value), type_info(node.type) });
        return LLVMBuildICmp(builder(), LLVMIntNE, is, LLVMConstNull(m_i32), "");
    }

    /// A Class's fb_class_t, or an Interface's fb_interface_t.
    LLVMValueRef type_info(const type_id_t type) {
        return is_interface(type) ? interface_info(type) : m_classes.at(type);
    }

    /// The runtime checks the object's Class, and reports the one it found. For 'As?', a wrong
    /// Class gives Null instead, and for 'As T?', Null isn't checked. For an Interface, the
    /// Class has to implement it.
    LLVMValueRef value(const downcast_t& node) {
        LLVMValueRef object = value_of(node.value);
        const bool nullable = is_nullable(node.type);
        const type_id_t target = nullable ? inner_of(node.type) : node.type;
        LLVMValueRef type = type_info(target);
        const function_ref_t& is_function =
            is_interface(target) ? m_object_implements : m_object_is;
        const function_ref_t& expect_function =
            is_interface(target) ? m_object_expect_implements : m_object_expect;
        if (node.or_null) {
            LLVMValueRef is = call(is_function, { object, type });
            LLVMValueRef fits = LLVMBuildICmp(builder(), LLVMIntNE, is, LLVMConstNull(m_i32), "");
            return LLVMBuildSelect(builder(), fits, object, LLVMConstNull(m_ptr), "");
        }

        if (!nullable) {
            call(expect_function, { object, type, location(node.span) });
            return object;
        }

        LLVMBasicBlockRef check = add_block("check");
        LLVMBasicBlockRef done = add_block("done");
        LLVMValueRef null = LLVMBuildICmp(builder(), LLVMIntEQ, object, LLVMConstNull(m_ptr), "");
        LLVMBuildCondBr(builder(), null, done, check);
        LLVMPositionBuilderAtEnd(builder(), check);
        call(expect_function, { object, type, location(node.span) });
        LLVMBuildBr(builder(), done);
        LLVMPositionBuilderAtEnd(builder(), done);
        return object;
    }

    LLVMValueRef value(const runtime_call_t& node) {
        switch (node.function) {
        case runtime_function_t::CONCAT:
            return call(m_concat, {
                                      value_of(node.arguments[0]),
                                      value_of(node.arguments[1]),
                                      location_or_null(node.span),
                                  });
        case runtime_function_t::JOIN:
            return join(node.arguments, node.span);
        case runtime_function_t::EQUAL: {
            // The runtime returns an Int32, and MIR wants a Bool.
            LLVMValueRef equal =
                call(m_equal, { value_of(node.arguments[0]), value_of(node.arguments[1]) });
            return LLVMBuildICmp(builder(), LLVMIntNE, equal, LLVMConstNull(m_i32), "");
        }
        case runtime_function_t::TO_TEXT:
            return to_text(node.arguments[0]);
        case runtime_function_t::FORMAT_INT:
            return call(m_format_int, { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::FORMAT_UINT:
            return call(m_format_uint,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::FORMAT_FLOAT:
            return call(m_format_float,
                        {
                            value_of(node.arguments[0]),
                            LLVMBuildZExt(builder(), value_of(node.arguments[1]), m_i32, ""),
                            value_of(node.arguments[2]),
                        });
        case runtime_function_t::DEBUG_STRING:
            return call(m_string_debug, { value_of(node.arguments[0]) });
        case runtime_function_t::DEBUG_CHAR:
            return call(m_char_debug, { value_of(node.arguments[0]) });
        case runtime_function_t::DEBUG_OBJECT:
            return call(m_debug_object,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::DEBUG_INDENT:
            return call(m_debug_indent, { value_of(node.arguments[0]) });
        case runtime_function_t::DEBUG_BEGIN:
            return call(m_debug_begin, {});
        case runtime_function_t::DEBUG_END:
            return call(m_debug_end, {});
        case runtime_function_t::FORMAT_TEXT:
            return call(m_format_text,
                        {
                            value_of(node.arguments[0]),
                            value_of(node.arguments[2]),
                            LLVMBuildZExt(builder(), value_of(node.arguments[1]), m_i32, ""),
                        });
        case runtime_function_t::CSTRING_NEW:
            return call(m_cstring_new, { value_of(node.arguments[0]) });
        case runtime_function_t::CSTRING_FREE:
            return call(m_cstring_free, { value_of(node.arguments[0]) });
        case runtime_function_t::STRING_FROM_CSTRING:
            return call(m_string_from_cstring, { value_of(node.arguments[0]) });
        case runtime_function_t::ERROR_UNCAUGHT:
            return call(m_error_uncaught,
                        { value_of(node.arguments[0]), location(node.span.value_or(span_t{})) });
        case runtime_function_t::DEBUG_BUILD:
            return LLVMConstInt(m_bool, checked() ? 1 : 0, 0);
        // A Throw's place is its own, even in a @PanicsAtCaller function's code.
        case runtime_function_t::ERROR_THROWN:
            return call(m_error_thrown, {
                                            value_of(node.arguments[0]),
                                            own_location(node.span.value_or(span_t{})),
                                        });
        case runtime_function_t::WEAK_LOAD:
            return call(m_load_weak, { value_of(node.arguments[0]) });
        // An object stays where it is while it lives, so its address says which it is. Objects
        // are aligned, so the address is spread over the bits a table takes its slots from:
        // multiplied by 2^64 over the golden ratio, as Fibonacci hashing does, with the high
        // half folded into the low one. Null's is 0.
        case runtime_function_t::REF_HASH: {
            LLVMValueRef address =
                LLVMBuildPtrToInt(m_builder.get(), value_of(node.arguments[0]), m_i64, "");
            LLVMValueRef spread = LLVMBuildMul(m_builder.get(), address,
                                               LLVMConstInt(m_i64, 0x9E3779B97F4A7C15ULL, 0), "");
            LLVMValueRef high =
                LLVMBuildLShr(m_builder.get(), spread, LLVMConstInt(m_i64, 32, 0), "");
            return LLVMBuildXor(m_builder.get(), spread, high, "");
        }
        case runtime_function_t::OBJECT_DISCARD:
            return call(m_discard, { value_of(node.arguments[0]) });
        case runtime_function_t::COMPARE:
            return call(m_compare, { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::HASH:
            return hash(node.arguments[0]);
        case runtime_function_t::HASH_COMBINE:
            return call(m_hash_combine,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::STRING_CHARS:
            return call(m_string_chars,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::STRING_BYTES:
            return call(m_string_bytes,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::TASK_START:
            return call(m_task_start, { value_of(node.arguments[0]) });
        case runtime_function_t::THREAD_START:
            return call(m_task_start_thread, { value_of(node.arguments[0]) });
        case runtime_function_t::TASK_WAIT:
            return call(m_task_wait, { value_of(node.arguments[0]) });
        case runtime_function_t::TASK_DONE:
            return LLVMBuildICmp(builder(), LLVMIntNE,
                                 call(m_task_done, { value_of(node.arguments[0]) }),
                                 LLVMConstInt(m_i32, 0, 0), "");
        case runtime_function_t::CHANNEL_SEND:
            return call(m_channel_send, {
                                            value_of(node.arguments[0]),
                                            address_of(std::get<place_t>(node.arguments[1])),
                                            location(node.span.value_or(span_t{})),
                                        });
        case runtime_function_t::CHANNEL_TRY_SEND:
        case runtime_function_t::CHANNEL_RECEIVE:
        case runtime_function_t::CHANNEL_TRY_RECEIVE: {
            const function_ref_t* function = &m_channel_try_receive;
            if (node.function == runtime_function_t::CHANNEL_TRY_SEND) {
                function = &m_channel_try_send;
            } else if (node.function == runtime_function_t::CHANNEL_RECEIVE) {
                function = &m_channel_receive;
            }

            LLVMValueRef done =
                call(*function, {
                                    value_of(node.arguments[0]),
                                    address_of(std::get<place_t>(node.arguments[1])),
                                });
            return LLVMBuildICmp(builder(), LLVMIntNE, done, LLVMConstInt(m_i32, 0, 0), "");
        }
        case runtime_function_t::CHANNEL_CLOSE:
            return call(m_channel_close, { value_of(node.arguments[0]) });
        case runtime_function_t::CHANNEL_CLOSED:
            return LLVMBuildICmp(builder(), LLVMIntNE,
                                 call(m_channel_closed, { value_of(node.arguments[0]) }),
                                 LLVMConstInt(m_i32, 0, 0), "");
        case runtime_function_t::ASYNC_BEGIN:
            return call(m_task_begin, { value_of(node.arguments[0]) });
        case runtime_function_t::ASYNC_FINISH:
            return call(m_task_finish, { value_of(node.arguments[0]) });
        case runtime_function_t::AWAIT:
            return call(m_await, {
                                     m_coroutine,
                                     value_of(node.arguments[1]),
                                     value_of(node.arguments[0]),
                                 });
        case runtime_function_t::WAIT_TICK:
            return call(m_wait_tick, { value_of(node.arguments[0]) });
        case runtime_function_t::WAIT_TIME:
            return call(m_wait_time,
                        {
                            value_of(node.arguments[0]),
                            value_of(node.arguments[1]),
                            LLVMBuildZExt(builder(), value_of(node.arguments[2]), m_i32, ""),
                        });
        case runtime_function_t::SCHEDULER_RUN:
            return call(m_scheduler_run,
                        { value_of(node.arguments[0]), value_of(node.arguments[1]) });
        case runtime_function_t::SCHEDULER_TICK:
            return call(m_scheduler_tick, {
                                              value_of(node.arguments[0]),
                                              value_of(node.arguments[1]),
                                              location(node.span.value_or(span_t{})),
                                          });
        case runtime_function_t::SCHEDULER_STEP:
            return call(m_scheduler_step, { value_of(node.arguments[0]) });
        case runtime_function_t::SCHEDULER_IDLE:
            return LLVMBuildICmp(builder(), LLVMIntNE,
                                 call(m_scheduler_idle, { value_of(node.arguments[0]) }),
                                 LLVMConstInt(m_i32, 0, 0), "");
        case runtime_function_t::SCHEDULER_MAIN:
            return call(m_scheduler_main, { scheduler_class(m_mir.types->scheduler()) });
        case runtime_function_t::SCHEDULER_CURRENT:
            return call(m_scheduler_current, { scheduler_class(m_mir.types->scheduler()) });
        case runtime_function_t::SCHEDULER_TIME:
            return call(m_scheduler_time, { value_of(node.arguments[0]) });
        case runtime_function_t::PARALLEL_FOR:
            return call(m_parallel_for, {
                                            value_of(node.arguments[0]),
                                            value_of(node.arguments[1]),
                                            value_of(node.arguments[2]),
                                        });
        default:
            return array_call(node);
        }
    }

    /// A value's hash from the runtime: a String's of its bytes, an object's of which object it
    /// is, a float's of its value, and anything else's of its integer bits.
    LLVMValueRef hash(const operand_t& operand) {
        const type_id_t type = type_of(operand);
        LLVMValueRef value = value_of(operand);
        if (type == type_id_t::STRING) {
            return call(m_hash_string, { value });
        }

        if (is_object(type)) {
            return call(m_hash_object, { value });
        }

        if (is_float(type)) {
            LLVMValueRef wide =
                LLVMBuildFPExt(builder(), value, LLVMDoubleTypeInContext(context()), "");
            return call(m_hash_float, { wide });
        }

        const type_id_t integer = on_target(is_enum(type) ? inner_of(type) : type, m_integers);
        LLVMValueRef bits = is_signed(integer) ? LLVMBuildSExt(builder(), value, m_i64, "")
                                               : LLVMBuildZExt(builder(), value, m_i64, "");
        return call(m_hash_integer, { bits });
    }

    /// A T[]'s operations. The runtime moves the elements around, and this stores, retains, and
    /// releases them. Values are read before the array changes, since they may be its elements.
    LLVMValueRef array_call(const runtime_call_t& node) {
        LLVMValueRef array = value_of(node.arguments[0]);
        const type_id_t element = inner_of(type_of(node.arguments[0]));
        LLVMValueRef size = LLVMSizeOf(llvm_type(element));
        switch (node.function) {
        case runtime_function_t::ARRAY_COUNT:
            return LLVMBuildTrunc(builder(), count_of(array), m_i32, "");
        case runtime_function_t::ARRAY_ADD: {
            LLVMValueRef value = value_of(node.arguments[1]);
            LLVMValueRef where = location(node.span.value_or(span_t{}));
            return LLVMBuildStore(builder(), value, call(m_array_push, { array, size, where }));
        }
        case runtime_function_t::ARRAY_INSERT: {
            LLVMValueRef position = to_int64(node.arguments[1]);
            LLVMValueRef value = value_of(node.arguments[2]);
            LLVMValueRef where = location(node.span.value_or(span_t{}));
            LLVMValueRef slot = call(m_array_insert, { array, size, position, where });
            return LLVMBuildStore(builder(), value, slot);
        }
        case runtime_function_t::ARRAY_REMOVE_AT: {
            LLVMValueRef position = to_int64(node.arguments[1]);
            LLVMValueRef address = array_element(
                array, element, position, type_of(node.arguments[1]), node.span.value_or(span_t{}));
            if (m_mir.types->has_references(element)) {
                for_each_reference(address, element, false);
            }

            return call(m_array_remove, { array, size, position });
        }
        case runtime_function_t::ARRAY_CLEAR:
            for_each_reference_in(array, element, false);
            return call(m_array_clear, { array });
        case runtime_function_t::ARRAY_CLONE: {
            LLVMValueRef copy = call(m_array_clone, { array, size });
            for_each_reference_in(copy, element, true);
            return copy;
        }
        case runtime_function_t::ARRAY_SLICE: {
            LLVMValueRef slice = call(m_array_slice, {
                                                         array,
                                                         size,
                                                         to_int64(node.arguments[1]),
                                                         to_int64(node.arguments[2]),
                                                     });
            for_each_reference_in(slice, element, true);
            return slice;
        }
        case runtime_function_t::ARRAY_CAPACITY: {
            LLVMValueRef capacity = LLVMBuildLoad2(
                builder(), m_i64, LLVMBuildStructGEP2(builder(), m_array_type, array, 3, ""), "");
            return LLVMBuildTrunc(builder(), capacity, m_i32, "");
        }
        case runtime_function_t::ARRAY_RESERVE: {
            LLVMValueRef capacity = to_int64(node.arguments[1]);
            LLVMValueRef where = location(node.span.value_or(span_t{}));
            return call(m_array_reserve, { array, size, capacity, where });
        }
        case runtime_function_t::ARRAY_TRIM:
            return call(m_array_trim, { array, size });
        case runtime_function_t::ARRAY_RESIZE:
            return resize(array, element, node);
        default:
            std::unreachable();
        }
    }

    /// Resize: the runtime grows the array in one go, filling it with copies of the fill's bytes,
    /// each of which this retains, or for elements without references, shrinks it. Elements with
    /// them come off one at a time, each released after the count goes down past it, as RemoveAt
    /// has it, so a Destroy that changes the array sees it whole.
    LLVMValueRef resize(LLVMValueRef array, const type_id_t element, const runtime_call_t& node) {
        LLVMTypeRef type = llvm_type(element);
        LLVMValueRef count = to_int64(node.arguments[1]);
        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder());
        LLVMPositionBuilderAtEnd(builder(), m_entry); // it has no terminator until the end
        LLVMValueRef fill = LLVMBuildAlloca(builder(), type, "fill");
        LLVMValueRef removed = LLVMBuildAlloca(builder(), type, "removed");
        LLVMPositionBuilderAtEnd(builder(), current);
        LLVMBuildStore(builder(), value_of(node.arguments[2]), fill);
        const bool references = m_mir.types->has_references(element);
        LLVMValueRef had = call(m_array_resize, {
                                                    array,
                                                    LLVMSizeOf(type),
                                                    count,
                                                    fill,
                                                    LLVMConstInt(m_i32, references ? 1 : 0, 0),
                                                    location(node.span.value_or(span_t{})),
                                                });
        if (!references) {
            return had;
        }

        LLVMValueRef data = LLVMBuildLoad2(
            builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, array, 4, ""), "");
        LLVMValueRef added =
            LLVMBuildSelect(builder(), LLVMBuildICmp(builder(), LLVMIntSGT, count, had, ""),
                            LLVMBuildSub(builder(), count, had, ""), LLVMConstInt(m_i64, 0, 0), "");
        for_each_element(LLVMBuildGEP2(builder(), type, data, &had, 1, ""), type, added,
                         [&](LLVMValueRef address) { for_each_reference(address, element, true); });

        // While the count is more than asked for, it goes down one, and the element past it is
        // copied out and released. Count and data are read each time, since a Destroy may change
        // them.
        LLVMBasicBlockRef head = add_block("shrink");
        LLVMBasicBlockRef body = add_block("shrink_element");
        LLVMBasicBlockRef done = add_block("shrunk");
        LLVMBuildBr(builder(), head);
        LLVMPositionBuilderAtEnd(builder(), head);
        LLVMValueRef now = count_of(array);
        LLVMBuildCondBr(builder(), LLVMBuildICmp(builder(), LLVMIntSGT, now, count, ""), body,
                        done);
        LLVMPositionBuilderAtEnd(builder(), body);
        LLVMValueRef last = LLVMBuildSub(builder(), now, LLVMConstInt(m_i64, 1, 0), "");
        LLVMBuildStore(builder(), last, LLVMBuildStructGEP2(builder(), m_array_type, array, 2, ""));
        LLVMValueRef elements = LLVMBuildLoad2(
            builder(), m_ptr, LLVMBuildStructGEP2(builder(), m_array_type, array, 4, ""), "");
        LLVMBuildStore(builder(),
                       LLVMBuildLoad2(builder(), type,
                                      LLVMBuildGEP2(builder(), type, elements, &last, 1, ""), ""),
                       removed);
        for_each_reference(removed, element, false);
        LLVMBuildBr(builder(), head);
        LLVMPositionBuilderAtEnd(builder(), done);
        return had;
    }

    /// The parts go in an array in the entry block, so a loop doesn't grow the stack.
    LLVMValueRef join(const std::vector<operand_t>& parts, const std::optional<span_t> span) {
        LLVMTypeRef array_type = LLVMArrayType2(m_ptr, parts.size());
        LLVMBasicBlockRef current = LLVMGetInsertBlock(builder());
        LLVMPositionBuilderAtEnd(builder(), m_entry); // it has no terminator until the end
        LLVMValueRef array = LLVMBuildAlloca(builder(), array_type, "parts");
        LLVMPositionBuilderAtEnd(builder(), current);
        for (std::size_t i = 0; i < parts.size(); ++i) {
            LLVMValueRef offset = LLVMConstInt(m_i64, i, 0);
            LLVMValueRef element = LLVMBuildGEP2(builder(), m_ptr, array, &offset, 1, "");
            LLVMBuildStore(builder(), value_of(parts[i]), element);
        }

        return call(m_join,
                    { array, LLVMConstInt(m_i64, parts.size(), 0), location_or_null(span) });
    }

    LLVMValueRef to_text(const operand_t& operand) {
        const type_id_t type = on_target(type_of(operand), m_integers);
        LLVMValueRef value = value_of(operand);
        switch (type) {
        case type_id_t::BOOL:
            return call(m_from_bool, { LLVMBuildZExt(builder(), value, m_i32, "") });
        case type_id_t::CHAR:
            return call(m_from_char, { value });
        case type_id_t::FLOAT32:
            return call(m_from_float32, { value });
        case type_id_t::FLOAT64:
            return call(m_from_float64, { value });
        default:
            if (is_signed(type)) {
                return call(m_from_int, { LLVMBuildSExt(builder(), value, m_i64, "") });
            }

            return call(m_from_uint, { LLVMBuildZExt(builder(), value, m_i64, "") });
        }
    }
};

} // namespace

std::expected<std::string, std::string> emit_ir(const mir_module_t& module,
                                                const source_manager_t& sources,
                                                const file_id_t main,
                                                const codegen_options_t& options) {
    codegen_t codegen(module, sources, sources.get(main), options);
    if (std::expected<void, std::string> built = codegen.build(); !built) {
        return std::unexpected(built.error());
    }

    return codegen.ir();
}

std::expected<void, std::string> read_beside_names(beside_binary_t& binary) {
    const std::unique_ptr<LLVMOpaqueContext, context_deleter_t> context(LLVMContextCreate());
    const std::expected<LLVMModuleRef, std::string> parsed = parse_beside(context.get(), binary);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }

    // What its build exports is its own.
    const std::unique_ptr<LLVMOpaqueModule, module_deleter_t> module(*parsed);
    for (LLVMValueRef function = LLVMGetFirstFunction(module.get()); function != nullptr;
         function = LLVMGetNextFunction(function)) {
        if (LLVMIsDeclaration(function) == 0 && LLVMGetLinkage(function) == LLVMExternalLinkage) {
            binary.functions.emplace_back(LLVMGetValueName(function));
        }
    }

    for (LLVMValueRef global = LLVMGetFirstGlobal(module.get()); global != nullptr;
         global = LLVMGetNextGlobal(global)) {
        if (LLVMIsDeclaration(global) == 0 && LLVMGetLinkage(global) == LLVMExternalLinkage) {
            binary.globals.emplace_back(LLVMGetValueName(global));
        }
    }

    return {};
}

std::expected<std::vector<std::string>, std::string>
emit_beside_object(const beside_binary_t& binary, const codegen_options_t& options,
                   const std::filesystem::path& path) {
    const std::unique_ptr<LLVMOpaqueContext, context_deleter_t> context(LLVMContextCreate());
    const std::expected<LLVMModuleRef, std::string> parsed = parse_beside(context.get(), binary);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }

    const std::unique_ptr<LLVMOpaqueModule, module_deleter_t> module(*parsed);
    const std::string triple =
        normalize(options.target_triple.empty() ? std::string(build_config::target_triple)
                                                : options.target_triple);
    const std::expected<LLVMTargetMachineRef, std::string> made =
        make_machine(triple, options.mode);
    if (!made) {
        return std::unexpected(made.error());
    }

    const std::unique_ptr<LLVMOpaqueTargetMachine, machine_deleter_t> machine(*made);
    const bool windows = triple.contains("windows");
    // What every build shares, the executable has, and the file takes from it; its own code is
    // what it exports, all of what it defines that isn't internal.
    std::vector<LLVMValueRef> shared;
    for (LLVMValueRef function = LLVMGetFirstFunction(module.get()); function != nullptr;
         function = LLVMGetNextFunction(function)) {
        if (LLVMIsDeclaration(function) != 0) {
            continue;
        }

        if (LLVMGetLinkage(function) == LLVMLinkOnceODRLinkage) {
            shared.push_back(function);
        }
    }

    for (LLVMValueRef function : shared) {
        (void)declaration_of(module.get(), function);
    }

    LLVMBuilderRef builder = LLVMCreateBuilderInContext(context.get());
    LLVMTypeRef pointer = LLVMPointerTypeInContext(context.get(), 0);
    std::vector<LLVMValueRef> removed;
    for (LLVMValueRef global = LLVMGetFirstGlobal(module.get()); global != nullptr;
         global = LLVMGetNextGlobal(global)) {
        if (LLVMIsDeclaration(global) != 0) {
            continue;
        }

        const LLVMLinkage linkage = LLVMGetLinkage(global);
        if (linkage == LLVMAppendingLinkage) {
            // Its Classes are counted in the executable's list.
            removed.push_back(global);
        } else if (linkage == LLVMLinkOnceODRLinkage) {
            LLVMSetInitializer(global, nullptr);
            LLVMSetLinkage(global, LLVMExternalLinkage);
        } else if (linkage == LLVMExternalLinkage) {
            // The executable reaches it through what gives its address.
            const std::string name = std::format("fb.(address).{}", LLVMGetValueName(global));
            LLVMTypeRef type = LLVMFunctionType(pointer, nullptr, 0, 0);
            LLVMValueRef accessor = LLVMAddFunction(module.get(), name.c_str(), type);
            LLVMPositionBuilderAtEnd(
                builder, LLVMAppendBasicBlockInContext(context.get(), accessor, "entry"));
            LLVMBuildRet(builder, global);
        }
    }

    for (LLVMValueRef global : removed) {
        LLVMDeleteGlobal(global);
    }

    // The build it is, which the executable checks as it loads it, by its package's name, and on
    // Windows the executable it takes its code from by name.
    const std::string record =
        windows ? std::format("{} for {}", binary.build, options.executable) : binary.build;
    LLVMValueRef build = LLVMConstStringInContext2(context.get(), record.data(), record.size(), 0);
    LLVMValueRef built =
        LLVMAddGlobal(module.get(), LLVMTypeOf(build),
                      std::format("fb.(build).{}",
                                  std::string_view(binary.build).substr(0, binary.build.find(' ')))
                          .c_str());
    LLVMSetInitializer(built, build);
    LLVMSetGlobalConstant(built, 1);
    // macOS binds a library's every symbol as it loads it, so one of another build that can't be
    // bound has its record read from its file, in a section of its own.
    if (triple.contains("apple")) {
        LLVMSetSection(built, "__DATA,__fb_build");
    }

    // A Global of another library beside the executable is in its file, and a ThreadLocal it
    // takes from the executable is each thread's own there, so each is reached through what gives
    // its address, which the executable has.
    std::unordered_set<std::string_view> others;
    for (const beside_binary_t& other : options.beside) {
        if (other.file != binary.file) {
            others.insert(other.globals.begin(), other.globals.end());
        }
    }

    std::vector<LLVMValueRef> reached;
    for (LLVMValueRef global = LLVMGetFirstGlobal(module.get()); global != nullptr;
         global = LLVMGetNextGlobal(global)) {
        if (LLVMIsDeclaration(global) != 0 &&
            (LLVMIsThreadLocal(global) != 0 || others.contains(LLVMGetValueName(global)))) {
            reached.push_back(global);
        }
    }

    for (LLVMValueRef global : reached) {
        const std::string name = std::format("fb.(address).{}", LLVMGetValueName(global));
        LLVMTypeRef type = LLVMFunctionType(pointer, nullptr, 0, 0);
        LLVMValueRef accessor = LLVMAddFunction(module.get(), name.c_str(), type);
        if (!reach_through(builder, global, [&] {
                return LLVMBuildCall2(builder, type, accessor, nullptr, 0, "");
            })) {
            LLVMDisposeBuilder(builder);
            return std::unexpected(std::format("{}'s Global {} is used where only its address "
                                               "can go",
                                               binary.file, LLVMGetValueName(global)));
        }

        LLVMDeleteGlobal(global);
    }

    LLVMDisposeBuilder(builder);
    add_trace_table(module.get());

    // What it takes from the executable: on Windows each through its import library's entry.
    std::vector<std::string> imports;
    for (LLVMValueRef function = LLVMGetFirstFunction(module.get()); function != nullptr;
         function = LLVMGetNextFunction(function)) {
        const std::string_view name = LLVMGetValueName(function);
        if (LLVMIsDeclaration(function) != 0 && !name.starts_with("llvm.") &&
            LLVMGetFirstUse(function) != nullptr) {
            imports.emplace_back(name);
            if (windows) {
                LLVMSetDLLStorageClass(function, LLVMDLLImportStorageClass);
            }
        }
    }

    for (LLVMValueRef global = LLVMGetFirstGlobal(module.get()); global != nullptr;
         global = LLVMGetNextGlobal(global)) {
        if (LLVMIsDeclaration(global) != 0 && LLVMGetFirstUse(global) != nullptr) {
            imports.emplace_back(LLVMGetValueName(global));
            if (windows) {
                LLVMSetDLLStorageClass(global, LLVMDLLImportStorageClass);
            }
        }
    }

    char* error = nullptr;
    if (LLVMVerifyModule(module.get(), LLVMReturnStatusAction, &error) != 0) {
        return std::unexpected("invalid LLVM IR: " + take_message(error));
    }

    take_message(error);
    if (std::expected<void, std::string> optimized =
            run_passes(module.get(), machine.get(), options.mode, passes_for(options.mode));
        !optimized) {
        return std::unexpected(optimized.error());
    }

    fill_trace_table(module.get(), triple, {});
    std::string name = path.string();
    if (LLVMTargetMachineEmitToFile(machine.get(), module.get(), name.data(), LLVMObjectFile,
                                    &error) != 0) {
        return std::unexpected(take_message(error));
    }

    return imports;
}

std::expected<std::string, std::string> emit_bitcode(const mir_module_t& module,
                                                     const source_manager_t& sources,
                                                     const file_id_t main,
                                                     const codegen_options_t& options) {
    codegen_t codegen(module, sources, sources.get(main), options);
    if (std::expected<void, std::string> built = codegen.build(); !built) {
        return std::unexpected(built.error());
    }

    return codegen.bitcode();
}

std::expected<void, std::string> emit_object(const mir_module_t& module,
                                             const source_manager_t& sources, const file_id_t main,
                                             const codegen_options_t& options,
                                             const std::filesystem::path& path) {
    codegen_t codegen(module, sources, sources.get(main), options);
    if (std::expected<void, std::string> built = codegen.build(); !built) {
        return built;
    }

    return codegen.write_object(path);
}

} // namespace fb
