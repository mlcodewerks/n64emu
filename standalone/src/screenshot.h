#pragma once
#include "common.h"

// Pixels are top-down 32-bit BGR with an unused fourth byte.
void write_screenshot(const fs::path &path, BYTE *pixels, unsigned width, unsigned height, unsigned stride);
