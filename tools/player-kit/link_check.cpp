// Stands in for the code qilin lift makes from main.dol (empty tables), so
// the player kit can be linked without it: CI builds this to show that
// libbilly_kit.a and its system libraries are complete (kit.cmake), and
// billyhatcher_runtime_check that the runtime links without game data.
#include "qilin/rt/system.hpp"

namespace qilin::gen {
extern const char kDolSha256[] = "";
extern const ::qilin::rt::FunctionEntry kFunctions[] = {{0, nullptr}};
extern const unsigned kFunctionCount = 0;
extern const ::qilin::rt::ReplacedEntry kReplaced[] = {{0, nullptr, false}};
extern const unsigned kReplacedCount = 0;
extern const ::qilin::rt::FunctionEntry kWrapped[] = {{0, nullptr}};
extern const unsigned kWrappedCount = 0;
}  // namespace qilin::gen
