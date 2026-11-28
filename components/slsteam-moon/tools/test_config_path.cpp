// Standalone regression test for the canonical SLSsteam XDG directories.
//
// The runtime config reader, cache lock, and default logger must follow the
// XDG Base Directory Specification consistently.

#include "../src/config_path.hpp"

#include <cstdio>

static int g_failures = 0;

static void check(bool condition, const char* message)
{
    if (!condition)
    {
        std::printf("FAIL: %s\n", message);
        ++g_failures;
    }
    else
    {
        std::printf("ok:   %s\n", message);
    }
}

int main()
{
    using ConfigPath::slsteamConfigDir;
    using ConfigPath::slsteamLogPath;
    using ConfigPath::slsteamStateDir;

    check(slsteamConfigDir(nullptr, "/home/tester") ==
              "/home/tester/.config/SLSsteam",
          "unset XDG_CONFIG_HOME uses the HOME config directory");
    check(slsteamConfigDir("", "/home/tester") ==
              "/home/tester/.config/SLSsteam",
          "empty XDG_CONFIG_HOME uses the HOME config directory");
    check(slsteamConfigDir("/tmp/xdg", "/home/tester") ==
              "/tmp/xdg/SLSsteam",
          "nonempty XDG_CONFIG_HOME is used as the config directory base");

    check(slsteamStateDir(nullptr, "/home/tester") ==
              "/home/tester/.local/state/SLSsteam",
          "unset XDG_STATE_HOME uses $HOME/.local/state/SLSsteam");
    check(slsteamStateDir("", "/home/tester") ==
              "/home/tester/.local/state/SLSsteam",
          "empty XDG_STATE_HOME uses $HOME/.local/state/SLSsteam");
    check(slsteamStateDir("relative/state", "/home/tester") ==
              "/home/tester/.local/state/SLSsteam",
          "relative XDG_STATE_HOME is ignored per XDG spec");
    check(slsteamStateDir("/tmp/xdg-state/", "/home/tester") ==
              "/tmp/xdg-state/SLSsteam",
          "absolute XDG_STATE_HOME is used as state base without double slash");
    check(slsteamLogPath(nullptr, "/home/tester") ==
              "/home/tester/.local/state/SLSsteam/SLSsteam.log",
          "unset XDG_STATE_HOME puts SLSsteam.log under ~/.local/state/SLSsteam");
    check(slsteamLogPath("/tmp/xdg-state", "/home/tester") ==
              "/tmp/xdg-state/SLSsteam/SLSsteam.log",
          "absolute XDG_STATE_HOME puts SLSsteam.log under $XDG_STATE_HOME/SLSsteam");
    check(slsteamLogPath(nullptr, nullptr).empty(),
          "missing both XDG_STATE_HOME and HOME returns empty log path");

    if (g_failures == 0) std::puts("all config-path checks passed");
    else                 std::printf("%d config-path check(s) FAILED\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
