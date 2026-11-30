// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Kerem Kilic (Ellic Studio)
#pragma once
#include "move/speech.h"

// The Move's voice (hooks/voice.cpp): the SPI cycle mixes what it says into the output (Speech::mix(), audio thread).
move::Speech& move_speech();
