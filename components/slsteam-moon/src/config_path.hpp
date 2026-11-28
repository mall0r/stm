#pragma once

#include <string>

namespace ConfigPath
{

// Resolve the directory shared by runtime configuration and cache artifacts.
// XDG_CONFIG_HOME follows the XDG convention: an unset or empty value falls
// back to HOME/.config rather than producing a root-level /SLSsteam path.
inline std::string slsteamConfigDir(const char* xdgConfigHome,
                                    const char* home)
{
	if (xdgConfigHome != nullptr && *xdgConfigHome != '\0')
		return std::string(xdgConfigHome) + "/SLSsteam";
	return std::string(home != nullptr ? home : "") + "/.config/SLSsteam";
}

// Resolve the XDG state directory for persistent logs and runtime state.
// Per the XDG Base Directory Specification, XDG_STATE_HOME is honoured only
// when set to an absolute path; an unset, empty, or relative value falls back
// to $HOME/.local/state. Returns an empty string if neither base is usable.
inline std::string slsteamStateDir(const char* xdgStateHome,
                                   const char* home)
{
	if (xdgStateHome != nullptr && xdgStateHome[0] == '/')
	{
		std::string base(xdgStateHome);
		while (base.size() > 1 && base.back() == '/')
			base.pop_back();
		return base == "/" ? "/SLSsteam" : base + "/SLSsteam";
	}
	if (home != nullptr && home[0] != '\0')
	{
		std::string base(home);
		while (base.size() > 1 && base.back() == '/')
			base.pop_back();
		return base == "/" ? "/.local/state/SLSsteam"
		                   : base + "/.local/state/SLSsteam";
	}
	return {};
}

// Resolve the default SLSsteam logfile path under the XDG state directory.
inline std::string slsteamLogPath(const char* xdgStateHome,
                                  const char* home)
{
	const std::string dir = slsteamStateDir(xdgStateHome, home);
	if (dir.empty())
		return {};
	return dir + "/SLSsteam.log";
}

} // namespace ConfigPath
