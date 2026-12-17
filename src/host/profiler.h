// A sampling profiler for the machine's scheduling thread that needs no outside tool (prof=<file>). A helper
// thread signals the scheduling thread a thousand times a second; the handler records the interrupted address
// and the return addresses up the frame-pointer chain. Finish() writes the samples as text: a first line with
// the executable's load address, then per sample the host time in ms and the addresses, innermost first.
#pragma once
namespace prof {
void Start(const char* path);   // call on the thread to be sampled
void Finish();
}
