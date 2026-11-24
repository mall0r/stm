#pragma once
// Private per-user location for SLSsteam's runtime contracts (the API command
// file, the per-process setup and load locks).
//
// No other local user may create or write these files: the API file installs
// apps, and a pre-created, flocked load lock would skip hooking. So they live in
// a 0700 per-user directory, are opened with O_NOFOLLOW and are honoured only as
// private regular files. Everything here is header-only and pure apart from the
// explicitly named filesystem calls, so it can be unit tested.
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace RuntimeDir
{
	// Relative directory used under whichever base is chosen.
	inline const char* kSubdir = "SLSsteam";

	inline bool envFlagTrue(const char* val)
	{
		if (val == nullptr || val[0] == '\0')
		{
			return false;
		}
		return std::strcmp(val, "1") == 0
		    || std::strcmp(val, "true") == 0
		    || std::strcmp(val, "TRUE") == 0
		    || std::strcmp(val, "yes") == 0
		    || std::strcmp(val, "YES") == 0;
	}

	// Detect an isolated-HOME sandbox (such as Twinverse's bwrap instances) where
	// $XDG_RUNTIME_DIR is still bind-mounted from the host and shared across all
	// concurrent instances. Pure overload so tests can exercise every signal.
	inline bool isSandboxedEnv(const char* stmSandbox,
	                           const char* twinverseKwin,
	                           const char* twinverseUinputDir,
	                           const char* twinverseVirtualUinput,
	                           const char* bashEnv)
	{
		if (envFlagTrue(stmSandbox))
		{
			return true;
		}
		if (twinverseKwin != nullptr && twinverseKwin[0] != '\0')
		{
			return true;
		}
		if (twinverseUinputDir != nullptr && twinverseUinputDir[0] != '\0')
		{
			return true;
		}
		if (twinverseVirtualUinput != nullptr && twinverseVirtualUinput[0] != '\0')
		{
			return true;
		}
		if (bashEnv != nullptr && std::strstr(bashEnv, "/twinverse") != nullptr)
		{
			return true;
		}
		return false;
	}

	inline bool isSandboxed()
	{
		return isSandboxedEnv(std::getenv("STM_SANDBOX"),
		                      std::getenv("TWINVERSE_KWIN_INSTANCE"),
		                      std::getenv("TWINVERSE_UINPUT_SOCKET_DIR"),
		                      std::getenv("TWINVERSE_VIRTUAL_UINPUT"),
		                      std::getenv("BASH_ENV"));
	}

	// resolveBase(xdgRuntimeDir, home, overrideDir, sandboxed) -> the directory
	// that should hold our private files, or "" when no input is usable.
	//
	// Priority:
	//   1. Explicit absolute SLSSTEAM_RUNTIME_DIR override.
	//   2. On a normal host session, $XDG_RUNTIME_DIR/SLSsteam.
	//   3. Inside a sandbox (where $XDG_RUNTIME_DIR is shared with the host and
	//      sibling instances) or without $XDG_RUNTIME_DIR, $HOME/.cache/SLSsteam.
	// Never /tmp: it is shared with every other local user.
	inline std::string resolveBase(const char* xdgRuntimeDir,
	                               const char* home,
	                               const char* overrideDir,
	                               bool sandboxed)
	{
		if (overrideDir != nullptr && overrideDir[0] == '/')
		{
			return std::string(overrideDir);
		}
		if (!sandboxed && xdgRuntimeDir != nullptr && xdgRuntimeDir[0] == '/')
		{
			return std::string(xdgRuntimeDir) + "/" + kSubdir;
		}
		if (home != nullptr && home[0] == '/')
		{
			return std::string(home) + "/.cache/" + kSubdir;
		}
		return std::string();
	}

	// Two-argument overload kept for existing callers and tests.
	inline std::string resolveBase(const char* xdgRuntimeDir, const char* home)
	{
		return resolveBase(xdgRuntimeDir, home, nullptr, false);
	}

	// Resolve directly from the current process environment (sandbox-aware).
	inline std::string resolveFromEnv()
	{
		return resolveBase(std::getenv("XDG_RUNTIME_DIR"),
		                   std::getenv("HOME"),
		                   std::getenv("SLSSTEAM_RUNTIME_DIR"),
		                   isSandboxed());
	}

	// isPrivateDir(mode, uid, euid) -> true when a directory with this stat data
	// is one we own and nobody else can enter or write.
	inline bool isPrivateDir(mode_t mode, uid_t uid, uid_t euid)
	{
		if (!S_ISDIR(mode))
		{
			return false;
		}
		if (uid != euid)
		{
			return false;
		}
		return (mode & (S_IRWXG | S_IRWXO)) == 0;
	}

	// isPrivateFile(mode, uid, euid) -> true when a regular file with this stat
	// data is one we own and nobody else can read or write.
	inline bool isPrivateFile(mode_t mode, uid_t uid, uid_t euid)
	{
		if (!S_ISREG(mode))
		{
			return false;
		}
		if (uid != euid)
		{
			return false;
		}
		return (mode & (S_IRWXG | S_IRWXO)) == 0;
	}

	// ensureDir(path) -> true when `path` is, after this call, a private
	// directory we own. An existing directory that is a symlink, owned by someone
	// else, or accessible to group/others is REFUSED rather than reused: anything
	// already inside it may not be ours.
	inline bool ensureDir(const std::string& path)
	{
		if (path.empty())
		{
			return false;
		}
		struct stat st{};
		if (lstat(path.c_str(), &st) == 0)
		{
			return isPrivateDir(st.st_mode, st.st_uid, geteuid());
		}
		if (errno != ENOENT)
		{
			return false;
		}
		// Create the parent chain best-effort (only ~/.cache needs it; a
		// $XDG_RUNTIME_DIR always exists), then the private directory itself.
		const std::size_t slash = path.rfind('/');
		if (slash != std::string::npos && slash > 0)
		{
			mkdir(path.substr(0, slash).c_str(), 0700);
		}
		if (mkdir(path.c_str(), 0700) != 0)
		{
			return false;
		}
		// mkdir intersects the requested mode with the umask, so ask again.
		if (chmod(path.c_str(), 0700) != 0)
		{
			return false;
		}
		struct stat verify{};
		if (lstat(path.c_str(), &verify) != 0)
		{
			return false;
		}
		return isPrivateDir(verify.st_mode, verify.st_uid, geteuid());
	}

	// descriptorIsPrivate(fd) -> true when the open descriptor refers to a
	// regular file we own that nobody else can read or write.
	inline bool descriptorIsPrivate(int fd)
	{
		if (fd < 0)
		{
			return false;
		}
		struct stat st{};
		if (fstat(fd, &st) != 0)
		{
			return false;
		}
		return isPrivateFile(st.st_mode, st.st_uid, geteuid());
	}
}
