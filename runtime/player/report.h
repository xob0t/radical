// The run report: icall binding and call counts, exceptions, how far the game got.
#pragma once

#include <string>

namespace radical::profile {
struct Counter;
}

namespace radical::report {

struct MessageSlot;

// Pre-allocates a stable report slot for a message name (without marking it as run yet).
MessageSlot* message_slot(const std::string& what);
const char* message_slot_name(const MessageSlot* slot);
// Lazily creates and caches the per-script profile counter ("script: <Class>.<Message>").
// Only call when profile::enabled() is true so profiling-off runs allocate nothing.
profile::Counter* message_profile_counter(MessageSlot* slot);
void note_message_begin(MessageSlot* slot);
void note_message(MessageSlot* slot, bool ok);

// A script message (or constructor) is about to run; fixes its place in first-run order.
void note_message_begin(const std::string& what);
void note_message(const std::string& what, bool ok);
void note_frame(int frame);
void note_crash(const std::string& text);
// Notes how far the run got (the active scene, the scenes loaded) as a progress line.
void probe(const std::string& when);
// A line of --probe output, for the report's Probes section.
void note_probe(const std::string& line);
bool write(const std::string& path);

}  // namespace radical::report
