#pragma once

#include <llvm-c/Types.h>
#include <map>
#include <string>
#include <string_view>
#include <utility>

namespace fb {

/// How traces name a file, by the folder and the name its debug info has for it.
using trace_names_t = std::map<std::pair<std::string, std::string>, std::string>;

/// Stack traces come from a table that every binary has, debug and release, which the runtime
/// reads (docs/tooling.md, decision 9): before each call, a marker of where its code is, and for
/// each marker, the call's function, file, and line, then those of each call it's inlined into.
/// This gives a program's or a library beside it's module the function that hands the runtime
/// its table as the binary loads, and the table, which fill_trace_table() fills in.
void add_trace_table(LLVMModuleRef module);

/// Has every function `module` defines keep its frame, which a trace names: unwind tables for any
/// of its code, no tail call, which would take its caller out, as Go makes none, and on Apple's
/// targets the frame pointer their ABI has a function that calls keep. Each of its calls is kept
/// apart from any other alike it, too, so a trace names the one that was made. It's before
/// optimizing, which reads both, and again before fill_trace_table() for what optimizing made.
void keep_frames(LLVMModuleRef module);

/// Fills in the table that add_trace_table() gave `module`, once it's optimized, right before it
/// becomes machine code for `triple`, so its calls are the ones the code has, each with the
/// places debug info gives it. A call whose function has no debug info gets a marker too, which
/// the runtime leaves out of a trace. `names` has what traces name the files debug info names some
/// other way, by its folder and its name for each: a debug build's, whose debug info says where
/// they are on this PC.
void fill_trace_table(LLVMModuleRef module, std::string_view triple, const trace_names_t& names);

} // namespace fb
