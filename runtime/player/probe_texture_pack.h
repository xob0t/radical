// The synthetic texture pack probe (probe_texture_pack.cpp), for `radical --probe
// texture-pack-synthetic` and the Vita engine probe's step.
#pragma once

#include <functional>
#include <string>

namespace radical::player {

using ProbeCheck = std::function<void(bool ok, const std::string& line)>;
using ProbeInfo = std::function<void(const std::string& line)>;

// Writes its packs under `dir` (made if missing) and runs the cases named in `cases` ("all", or a
// comma-separated list: queue, unmapped, independent, edits, samplers, filters, loads, pages,
// budget, abab, unbind, check, close). Needs a device and Hidden/BlitCopy; cases that need
// Sprites/Default say so and are skipped when it has no device programs.
void texture_pack_synthetic(const std::string& dir, const std::string& cases, const ProbeCheck& check, const ProbeInfo& info);

}  // namespace radical::player
