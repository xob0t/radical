// The run report: icall binding and call counts, exceptions, how far the game got.
#pragma once

#include <string>

namespace radical::report {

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
