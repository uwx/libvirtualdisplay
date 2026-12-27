#pragma once

#include <cstdint>
#include <string>

// Opens a real Windows remote session through VibepolloRdsProvider, saves its first frame
// as a BMP and presses Shift once. Must run as LocalSystem. Returns a process exit code.
int run_rds_smoke(std::uint32_t width, std::uint32_t height, const std::string &bmp_path);
