// The run report: icall binding and call counts, exceptions, how far the game got.
#pragma once

#include <string>

namespace radical::report {

struct MessageSlot {
    std::string name;
    int order = -1;  // assigned on first note_message_begin()
    int calls = 0;
    int threw = 0;
};

// Pre-allocates a stable report slot for a message name (without marking it as run yet).
MessageSlot* message_slot(const std::string& what);
// Cold path: assigns first-run order to a slot whose order is still < 0.
void assign_message_order(MessageSlot* slot);

inline const char* message_slot_name(const MessageSlot* slot) { return slot ? slot->name.c_str() : ""; }
inline void note_message_begin(MessageSlot* slot) {
    if (slot && slot->order < 0) [[unlikely]] assign_message_order(slot);
}
// Fast companion to note_message_begin() when order has already been assigned before the call.
inline void note_message_end(MessageSlot* slot, bool ok) {
    if (!slot) [[unlikely]] return;
    slot->calls++;
    if (!ok) [[unlikely]] slot->threw++;
}
inline void note_message(MessageSlot* slot, bool ok) {
    if (!slot) [[unlikely]] return;
    if (slot->order < 0) [[unlikely]] assign_message_order(slot);
    slot->calls++;
    if (!ok) [[unlikely]] slot->threw++;
}

// A script message (or constructor) is about to run; fixes its place in first-run order.
void note_message_begin(const std::string& what);
void note_message(const std::string& what, bool ok);
void note_frame(int frame);
// Notes how far the run got (the active scene, the scenes loaded) as a progress line.
void probe(const std::string& when);
// A line of --probe output, for the report's Probes section.
void note_probe(const std::string& line);
bool write(const std::string& path);

}  // namespace radical::report
