// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "selenis/emote_surface.hpp"
#include "serica/emote_surface_producer.hpp"

namespace selenis {
std::unique_ptr<EmoteSurfaceProducer> bind_serica_producer(std::unique_ptr<serica::EmoteSurfaceProducer>);
}
