#pragma once
// The switches that are for the person working on the emulator and never for the guest: traces, dumps,
// statistics, and a few ways to run a part differently for an experiment. All of them are named in one table
// (debug.cpp) and set in one place:
//
//   VIRTUAL_WII_U_DEBUG="pad.state pad.mmio=f0001200-f00019ff"     in the environment, names separated by spaces
//   --debug pad.state --debug jit.off                    on the command line
//   --debug-list                                         prints every switch with what it does
//
// A name that is not in the table is refused at the start, so a misspelt switch is not silently off.
#include <cstdio>

namespace debug {

// The value of a switch: null when it is not set, "" when it is set without a value.
const char* Value(const char* name);
inline bool On(const char* name) { return Value(name) != nullptr; }

// Sets switches from text ("name name=value ..."). For the command line; before the machine is built.
// False, with a message on stderr, when a name is unknown.
bool Set(const char* text);
// Prints the table.
void List(FILE* to);

} // namespace debug
