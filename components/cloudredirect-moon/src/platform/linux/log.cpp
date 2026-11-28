#include "log.h"
#include "xdg.h"
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <pthread.h>
#include <sys/stat.h>

static FILE* g_logFile = nullptr;
// pthread_mutex_t with PTHREAD_MUTEX_INITIALIZER is safe before C++ static
// init completes — needed because we run from an LD_PRELOAD constructor.
static pthread_mutex_t g_logMutex = PTHREAD_MUTEX_INITIALIZER;
static char g_logPathBuf[512] = {};
static constexpr long MAX_LOG_SIZE = 10 * 1024 * 1024;

static void MkdirP(const char* path)
{
    char tmp[512];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char* p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static size_t TrimmedLen(const char* path)
{
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        --len;
    }
    return len;
}

void Log::Init()
{
    // Build paths with stack buffers only — no std::string, no heap, so this
    // is safe inside an LD_PRELOAD constructor before the C++ runtime is up.
    const char* home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    const char* xdg = InFlatpak() ? nullptr : getenv("XDG_STATE_HOME");

    char base[480];
    if (xdg && xdg[0] == '/') {
        size_t len = TrimmedLen(xdg);
        if (len == 1 && xdg[0] == '/')
            snprintf(base, sizeof(base), "/CloudRedirect");
        else
            snprintf(base, sizeof(base), "%.*s/CloudRedirect", (int)len, xdg);
    } else {
        size_t len = TrimmedLen(home);
        if (len == 1 && home[0] == '/')
            snprintf(base, sizeof(base), "/.local/state/CloudRedirect");
        else
            snprintf(base, sizeof(base), "%.*s/.local/state/CloudRedirect", (int)len, home);
    }

    // Ensure full parent hierarchy exists (e.g. ~/.local/state/CloudRedirect)
    MkdirP(base);

    snprintf(g_logPathBuf, sizeof(g_logPathBuf), "%s/cloud_redirect.log", base);

    g_logFile = fopen(g_logPathBuf, "a");
    if (g_logFile) {
        fprintf(g_logFile, "\n--------------------------------------------------------------------------------\n");
        fflush(g_logFile);
        Info("=== CloudRedirect Linux started ===");
    }
}

void Log::Init(const char* /* path */)
{
    // Windows compat - ignore path, use standard location
    Init();
}

void Log::Shutdown()
{
    pthread_mutex_lock(&g_logMutex);
    if (g_logFile) {
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    pthread_mutex_unlock(&g_logMutex);
}

static void TruncateIfNeeded() {
    if (!g_logFile) return;
    long pos = ftell(g_logFile);
    if (pos < 0 || pos < MAX_LOG_SIZE) return;
    fclose(g_logFile);
    if (g_logPathBuf[0]) remove(g_logPathBuf);
    g_logFile = fopen(g_logPathBuf, "a");
    if (g_logFile) {
        fprintf(g_logFile, "=== Log truncated (size limit reached) ===\n");
        fflush(g_logFile);
    }
}

static void LogWrite(const char* level, const char* fmt, va_list args)
{
    pthread_mutex_lock(&g_logMutex);

    TruncateIfNeeded();

    time_t now = time(nullptr);
    struct tm tm;
    localtime_r(&now, &tm);

    char timeBuf[32];
    strftime(timeBuf, sizeof(timeBuf), "%H:%M:%S", &tm);

    FILE* out = g_logFile ? g_logFile : stderr;
    fprintf(out, "[%s][%s] ", timeBuf, level);
    vfprintf(out, fmt, args);
    fprintf(out, "\n");
    fflush(out);

    pthread_mutex_unlock(&g_logMutex);
}

void Log::Write(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogWrite("INFO", fmt, args);
    va_end(args);
}

void Log::Info(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogWrite("INFO", fmt, args);
    va_end(args);
}

void Log::Warn(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogWrite("WARN", fmt, args);
    va_end(args);
}

void Log::Error(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogWrite("ERR ", fmt, args);
    va_end(args);
}

void Log::Debug(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    LogWrite("DBG ", fmt, args);
    va_end(args);
}
