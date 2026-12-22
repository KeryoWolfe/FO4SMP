#pragma once

#include <filesystem>
#include <string>

struct btContactSolverInfo;

namespace FO4SMP
{
	// Replays a physics capture file through a fresh solver with the given settings; returns a one-line summary.
	std::string ReplayCapture(const std::filesystem::path& a_path, const btContactSolverInfo& a_info);
}
