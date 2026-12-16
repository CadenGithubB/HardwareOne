// Default application choices for HW_BOARD=feather_esp32_v2.
// Board/deployment/config headers are read in the same order by CMake and C++.
#pragma once

// HTTPS does not fit this board's default image: with it the link overflows
// IRAM (iram0_2_seg) by ~9.8 KB; without it the image links with ~310 KB of
// flash to spare (measured 2026-12-15). A saved configuration that turns
// other features off may set ENABLE_HTTPS 1 again.
#undef ENABLE_HTTPS
#define ENABLE_HTTPS 0
