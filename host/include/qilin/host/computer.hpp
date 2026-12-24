// What a report needs to know of the computer the game runs on, and how long that has slept.
#pragma once

#include <cstdint>
#include <string>

namespace qilin::host {

// The system, the processor, its threads, the memory, and whether it runs on battery: a line for the log.
std::string computer_line();
// How long the computer has slept (or hibernated) since it was started, in milliseconds: only its
// growth means anything. 0 throughout where the system doesn't tell.
uint64_t slept_ms();

}  // namespace qilin::host
