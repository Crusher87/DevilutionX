/**
 * @file poe2/crow_standin.hpp
 *
 * STAND-IN CROWS, for testing the crows' code before the real crow is made: plain dark bird shapes painted by code,
 * in the same sheets the real art comes in (crows.hpp, crows::art). They are off unless the Atmosphere table's town
 * row crow_standin is 1. Curtis 2026-11-29: keep them easy to take out. To remove them for good: delete
 * crow_standin.hpp and crow_standin.cpp, their line in Source/CMakeLists.txt, and the one call marked STAND-IN in
 * hd.cpp.
 */
#pragma once

#include <cstdint>
#include <vector>

#include "poe2/crows.hpp"

namespace devilution::crows::standin {

/** @brief A stand-in sheet for a thing crows do: frames across, crows::Ways down; false when stand-ins are off. */
bool Sheet(Anim anim, int &frames, std::vector<uint8_t> &rgba);

} // namespace devilution::crows::standin
