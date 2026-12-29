#include <windows.h>
#include <shellapi.h>
#include <wchar.h>
#include <array>
#include <string>

#if !defined(DEDICATED)

#define DLL_EXPORT extern "C" __declspec(dllexport)

DLL_EXPORT DWORD NvOptimusEnablement = 1;
DLL_EXPORT int AmdPowerXpressRequestHighPerformance = 1;

DLL_EXPORT bool BSecureAllowed(unsigned char *, int, int)
{
    return true;
}

DLL_EXPORT int CountFilesCompletedTrustCheck()
{
    return 0;
}

DLL_EXPORT int CountFilesNeedTrustCheck()
{
    return 0;
}

DLL_EXPORT int GetTotalFilesLoaded()
{
    return 0;
}

DLL_EXPORT int RuntimeCheck(int, int)
{
    return 0;
}

#endif

#if defined(DEDICATED)
#define LAUNCHER_LIB "dedicated"
#define SYMBOL_NAME "DedicatedMain"
#else
#define LAUNCHER_LIB "launcher"
#define SYMBOL_NAME "LauncherMain"
#endif

typedef int (*OldLauncherMain_t)(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd);
typedef int (*NewLauncherMain_t)(bool bSecure, HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd);

// FIXME: is this reliable enough? necroed code from ages ago, not sure how well it was tested
static bool UseNewLauncherMain(const void *prologue)
{
#if defined(DEDICATED) || !defined(_M_IX86)
    return false;
#else
    const uint8_t *p = static_cast<const uint8_t *>(prologue);

    return (p[0] == 0x55 // push ebp
        && p[1] == 0x8B && p[2] == 0xEC // mov ebp, esp
        && p[6] == 0x8B && p[7] == 0x45 && p[8] == 0x0C); // mov eax, [ebp+0x0C]
#endif
}

// csgo_gc/main.cpp
void InstallGC(bool dedicated);

static void ErrorMessageBox(const wchar_t *format, ...)
{
    va_list ap;
    wchar_t buffer[4096];

    va_start(ap, format);
    _vsnwprintf_s(buffer, std::size(buffer), format, ap);
    va_end(ap);

    MessageBoxW(nullptr, buffer, L"csgo_gc", MB_OK | MB_ICONERROR);
}

static const wchar_t *LastErrorString()
{
    static wchar_t buffer[4096];

    buffer[0] = '\0';

    int error = GetLastError();

    int result = FormatMessageW(
        FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS
            | FORMAT_MESSAGE_MAX_WIDTH_MASK,
        nullptr,
        error,
        0,
        buffer,
        std::size(buffer),
        nullptr);

    if (!result)
    {
        _snwprintf_s(buffer, std::size(buffer), L"Unknown error (%d)", error);
    }

    return buffer;
}

static void *LoadModuleAndFindSymbol(const wchar_t *abosoluteModulePath, const char *symbol)
{
    HMODULE module = LoadLibraryExW(abosoluteModulePath, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
        ErrorMessageBox(L"Could not load '%s':\n%s", abosoluteModulePath, LastErrorString());
        return nullptr;
    }

    void *function = GetProcAddress(module, symbol);
    if (!function)
    {
        ErrorMessageBox(L"Could not find '%S' from '%s':\n%s", symbol, abosoluteModulePath, LastErrorString());
        return nullptr;
    }

    return function;
}

// every launch has to carry these, however the exe was started
#if defined(DEDICATED)
static const wchar_t *const RequiredArgs[] = { L"-insecure" };
#else
static const wchar_t *const RequiredArgs[] = { L"-steam", L"-insecure", L"-legacyscaleformui" };
#endif

// returns false if nothing was missing. otherwise runs this exe again with the
// missing options added, waits for it and passes on its exit code
static bool RelaunchWithRequiredArgs(int &exitCode)
{
    // never carry on without the options, even if something below fails
    exitCode = 1;

    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv)
    {
        ErrorMessageBox(L"Could not read the command line:\n%ls", LastErrorString());
        return true;
    }

    std::wstring missing;
    for (const wchar_t *required : RequiredArgs)
    {
        bool present = false;
        for (int i = 1; i < argc; i++)
        {
            present |= !_wcsicmp(argv[i], required);
        }

        if (!present)
        {
            missing.append(L" ").append(required);
        }
    }

    LocalFree(argv);

    if (missing.empty())
    {
        return false;
    }

    wchar_t exePath[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, exePath, std::size(exePath));
    if (!length || length == std::size(exePath))
    {
        ErrorMessageBox(L"GetModuleFileName failed:\n%ls", LastErrorString());
        return true;
    }

    // skip past the exe name in the original command line
    const wchar_t *rest = GetCommandLineW();
    for (bool quoted = false; *rest && (quoted || (*rest != L' ' && *rest != L'\t')); rest++)
    {
        quoted ^= (*rest == L'"');
    }

    // missing options go first, so nothing typed after them can swallow them
    std::wstring commandLine = L"\"";
    commandLine.append(exePath).append(L"\"").append(missing).append(rest);

    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION process{};

    if (!CreateProcessW(exePath, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startupInfo, &process))
    {
        ErrorMessageBox(L"Could not restart with%ls:\n%ls", missing.c_str(), LastErrorString());
        return true;
    }

    WaitForSingleObject(process.hProcess, INFINITE);

    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    exitCode = static_cast<int>(code);

    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd)
{
    int exitCode;
    if (RelaunchWithRequiredArgs(exitCode))
    {
        return exitCode;
    }

    wchar_t baseDir[MAX_PATH];
    wchar_t modulePath[MAX_PATH];

    DWORD baseDirLength = GetModuleFileNameW(nullptr, baseDir, std::size(baseDir));
    if (!baseDirLength || baseDirLength == std::size(baseDir))
    {
        ErrorMessageBox(L"GetModuleFileName failed:\n%ls", LastErrorString());
        return 1;
    }

    // rip off exe from the path
    wchar_t *slash = wcsrchr(baseDir, '\\');
    if (!slash)
    {
        slash = baseDir; // what the fuck
    }

    *slash = '\0';

    // add bin dir to PATH
    {
        // allocate this on the heap
        std::wstring replacePath;
        replacePath.reserve(2048);

        replacePath.append(baseDir);
        replacePath.append(L"\\bin\\" GC_LIB_DIR "\\;");

        const wchar_t *currentPath = _wgetenv(L"PATH");
        if (currentPath)
        {
            replacePath.append(currentPath);
        }

        _wputenv_s(L"PATH", replacePath.c_str());
    }

    _snwprintf_s(modulePath, std::size(modulePath), L"%ls\\bin\\" GC_LIB_DIR "\\" LAUNCHER_LIB GC_LIB_SUFFIX GC_LIB_EXTENSION, baseDir);
    void *LauncherMain = LoadModuleAndFindSymbol(modulePath, SYMBOL_NAME);
    if (!LauncherMain)
    {
        // LoadModuleAndFindSymbol told us why
        return 1;
    }

#if defined(DEDICATED)
    InstallGC(true);
#else
    InstallGC(false);
#endif

    if (UseNewLauncherMain(LauncherMain))
    {
        return static_cast<NewLauncherMain_t>(LauncherMain)(true, hInstance, hPrevInstance, lpCmdLine, nShowCmd);
    }
    else
    {
        return static_cast<OldLauncherMain_t>(LauncherMain)(hInstance, hPrevInstance, lpCmdLine, nShowCmd);
    }
}
