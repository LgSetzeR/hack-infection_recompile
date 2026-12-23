#include "ps2_runtime.h"
#include "games_database.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_sysstats.h"

namespace ps2x
{
    int runVu1Bench(const char *prefix); // ps2_vu1_bench.cpp
}
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#include "ps2_settings_menu.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <fstream>
#include <exception>
#include <algorithm>
#include <cstdlib>

#if defined(_WIN32)
extern "C" __declspec(dllimport) int __stdcall TerminateProcess(void *process, unsigned int code);
extern "C" __declspec(dllimport) void *__stdcall GetCurrentProcess(void);
extern "C" __declspec(dllimport) int __stdcall MessageBoxW(void *window, const wchar_t *text, const wchar_t *title, unsigned int type);
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#include <android/native_activity.h>
#include <android/window.h>
#include <android_native_app_glue.h>
#include <unistd.h>
extern "C" struct android_app *GetAndroidApp(void); // raylib (rcore_android.c)
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
    // Files can be made in this folder (or it can be made): nothing is left behind.
    bool saveFolderWorks(const std::filesystem::path &folder)
    {
        std::error_code ec;
        std::filesystem::path place = folder;
        while (!std::filesystem::is_directory(place, ec))
        {
            // The nearest folder above that exists: the rest is made later.
            if (!place.has_parent_path() || place.parent_path() == place)
                return false;
            place = place.parent_path();
        }
        const std::filesystem::path probe = place / "dothack_save_test.tmp";
        bool ok = false;
        {
            std::ofstream out(probe, std::ios::binary | std::ios::trunc);
            out << "test";
            out.flush();
            ok = out.good();
        }
        std::filesystem::remove(probe, ec);
        return ok;
    }

    void warnSaveFolder(const std::filesystem::path &chosen, const std::filesystem::path &used)
    {
#if defined(_WIN32)
        if (std::getenv("PS2X_NO_DIALOGS"))
            return;
        const bool english = ps2x::settings::get("interface", "language") == "en";
        std::wstring text;
        if (used.empty())
            text = (english ? L"The game cannot write to the saves folder, so nothing you save will be kept:\n\n"
                            : L"O jogo não consegue gravar na pasta dos saves, então nada do que você salvar será guardado:\n\n") +
                   chosen.wstring() +
                   (english ? L"\n\nChoose another folder in the launcher (Saves)." : L"\n\nEscolha outra pasta no launcher (Saves).");
        else
            text = (english ? L"The saves folder was not found or cannot be written to:\n\n"
                            : L"A pasta dos saves não foi encontrada ou não aceita gravação:\n\n") +
                   chosen.wstring() +
                   (english ? L"\n\nThis time the game uses this one:\n\n" : L"\n\nDesta vez o jogo usa esta:\n\n") + used.wstring() +
                   (english ? L"\n\nIf your saves are on a USB or external drive, close the game, connect it and open the game again."
                            : L"\n\nSe os seus saves estão num pendrive ou disco externo, feche o jogo, conecte-o e abra o jogo de novo.");
        MessageBoxW(nullptr, text.c_str(), L".hack//INFECTION", 0x30u | 0x10000u | 0x40000u); // warning, in front
#else
        (void)chosen;
        (void)used;
#endif
    }
}

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    // stderr goes to logcat (tag ps2x) and to logFile; stdout, where RUNTIME_LOG writes a line
    // for nearly every DMA and disc request, is dropped unless PS2X_STDOUT=1 sends it along.
    void redirectStdioToLogcat(const std::filesystem::path &logFile)
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        const char *keepStdout = std::getenv("PS2X_STDOUT");
        if (keepStdout && keepStdout[0] == '1')
            dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        else if (FILE *null = std::fopen("/dev/null", "w"))
            dup2(fileno(null), STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        FILE *log = logFile.empty() ? nullptr : std::fopen(logFile.string().c_str(), "w");
        g_logcatThread = std::thread([log]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             if (log)
                                             {
                                                 std::fputs(line, log);
                                                 std::fflush(log);
                                             }
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         if (log)
                                             std::fclose(log);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }

    // An app has no command line to set PS2X_* variables on: ps2x.env next to the game's ELF
    // holds NAME=value lines (# starts a comment); a variable already set is left alone.
    void loadEnvironmentFile(const std::filesystem::path &file)
    {
        std::ifstream in(file);
        std::string text;
        while (std::getline(in, text))
        {
            while (!text.empty() && (text.back() == '\r' || text.back() == ' '))
                text.pop_back();
            const size_t equals = text.find('=');
            if (text.empty() || text[0] == '#' || equals == std::string::npos || equals == 0)
                continue;
            setenv(text.substr(0, equals).c_str(), text.substr(equals + 1).c_str(), 0);
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
#if defined(_WIN32)
                               ps2x::sysstats::crashNow(); // LOCAL PATCH: the call stack and a minidump, like any other crash
#endif
                               std::abort(); });
    }

    std::string normalizeGameId(const std::string &folderName)
    {
        std::string result = folderName;

        size_t underscore = result.find('_');
        if (underscore != std::string::npos)
            result[underscore] = '-';

        size_t dot = result.find('.');
        if (dot != std::string::npos)
            result.erase(dot, 1);

        std::ranges::transform(result, result.begin(), [](unsigned char character)
                               { return static_cast<char>(std::toupper(character)); });

        return result;
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }
}

#if defined(PS2X_HAVE_PGS) // LOCAL PATCH: the PCSX2 GS bridge is only built with paraLLEl-GS
namespace ps2x::pcsx2gs
{
    int replayMain();
}
#endif

extern std::atomic<int> g_ps2ExitCode; // ps2_runtime.cpp: 2 when the game stopped because of an error (the launcher tells)

int main(int argc, char *argv[])
{
    // PS2X_PCSX2_REPLAY=<recording>: replay a recorded GS stream through the PCSX2 bridge and exit (no game is run).
#if defined(PS2X_HAVE_PGS)
    if (const int replayed = ps2x::pcsx2gs::replayMain(); replayed >= 0)
        return replayed;
#endif
    // LOCAL PATCH: 1 ms timers and non-blocking log writes, before anything else runs.
    ps2x::sysstats::startAsyncStderr();
    ps2x::sysstats::installCrashReporter();
    ps2x::sysstats::initHostTiming();
#if defined(__ANDROID__)
    {
        std::filesystem::path bootElf;
        try
        {
            bootElf = getExecutablePath(argc, argv);
        }
        catch (const std::exception &)
        {
        }
        if (!bootElf.empty())
        {
            // An app starts in "/"; the runtime's default paths (the IOP's cdrom0: among them)
            // come from the current folder, which the Windows launcher sets to the game's.
            std::error_code error;
            std::filesystem::current_path(bootElf.parent_path(), error);
            loadEnvironmentFile(bootElf.parent_path() / "ps2x.env");
        }
        redirectStdioToLogcat(bootElf.empty() ? std::filesystem::path() : bootElf.parent_path() / "ultima-sessao.log");
        // Keep the screen on while the game runs: once it sleeps, Android moves the app to
        // the background, where it only gets the slow cores.
        if (android_app *app = GetAndroidApp())
            ANativeActivity_setWindowFlags(app->activity, AWINDOW_FLAG_KEEP_SCREEN_ON, 0);
    }
#endif
    setupTerminateLogger();

    // LOCAL PATCH: PS2X_VU1_BENCH=<capture prefix> runs the headless VU1 benchmark (ps2_vu1_bench.cpp) and exits.
    if (const char *bench = std::getenv("PS2X_VU1_BENCH"))
        return ps2x::runVu1Bench(bench);

    try
    {
        std::filesystem::path pathObj = getExecutablePath(argc, argv);

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        std::string normalizedId = normalizeGameId(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

        // settings.ini next to the ELF, before anything reads the PS2X_* variables it sets.
        ps2x::settings::load(pathObj);

        // LOCAL PATCH: branded window title for this port.
        {
            const char *kind = std::getenv("PS2X_RENDERER");
            windowTitle = std::string(".hack//INFECTION PC Port [") +
                          (kind && std::strcmp(kind, "pcsx2") == 0 ? "PCSX2 GS" : kind && std::strcmp(kind, "vulkan") == 0 ? "paraLLEl-GS Vulkan" : "CPU renderer") +
                          "]";
        }

        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        // This hook is to prevent leak rlimgui deps to recompiler etc
        struct UiHost
        {
            PS2DebugPanel debugPanel;   // F2
            PS2SettingsMenu settingsMenu; // F1
        } ui;
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                auto *host = static_cast<UiHost *>(userData);
                host->debugPanel.initialize();
                host->settingsMenu.initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                auto *host = static_cast<UiHost *>(userData);
                host->debugPanel.draw(rt);
                host->settingsMenu.draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<UiHost *>(userData)->debugPanel.shutdown();
            },
            &ui);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        // Memory card folder from the settings (relative to the ELF's folder).
        const std::string memcardFolder = ps2x::settings::get("saves", "memcard_folder");
        if (!memcardFolder.empty())
        {
            PS2Runtime::IoPaths paths = PS2Runtime::getIoPaths();
            std::filesystem::path folder(memcardFolder);
            if (folder.is_relative())
                folder = paths.elfDirectory / folder;
            folder = folder.lexically_normal();
            // LOCAL PATCH: the chosen folder cannot be used (a USB drive that is not there, a folder without permission): the
            // game would run and lose every save. It uses saves/ next to the game this time, and says so.
            if (!saveFolderWorks(folder))
            {
                const std::filesystem::path chosen = folder;
                folder = (paths.elfDirectory / ".." / "saves" / "mc0").lexically_normal();
                const bool works = folder != chosen && saveFolderWorks(folder);
                std::cerr << "[saves] cannot write to " << chosen.string() << (works ? "; using " + folder.string() : "") << std::endl;
                warnSaveFolder(chosen, works ? folder : std::filesystem::path());
                if (!works)
                    folder = chosen;
            }
            // LOCAL PATCH: saves moved out of the game folder (game/mc0, game/mc1) into saves/ next to the launcher. A player
            // who already has saves in the old place gets them copied over once (the old ones stay as they are).
            {
                std::error_code ec;
                const std::filesystem::path oldCard0 = paths.elfDirectory / "mc0";
                const std::filesystem::path oldCard1 = paths.elfDirectory / "mc1";
                const std::filesystem::path newCard1 = folder.parent_path() / "mc1";
                if (!std::filesystem::exists(folder, ec) && std::filesystem::is_directory(oldCard0, ec) && oldCard0 != folder)
                {
                    std::filesystem::create_directories(folder.parent_path(), ec);
                    std::filesystem::copy(oldCard0, folder, std::filesystem::copy_options::recursive, ec);
                    const std::error_code copyError = ec;
                    if (std::filesystem::is_directory(oldCard1, ec) && oldCard1 != newCard1)
                        std::filesystem::copy(oldCard1, newCard1, std::filesystem::copy_options::recursive, ec);
                    std::cerr << (copyError ? "[saves] could not copy the saves from " : "[saves] copied the saves from ")
                              << oldCard0.parent_path().string() << " to " << folder.parent_path().string() << std::endl;
                }
                std::filesystem::create_directories(folder, ec);
                std::filesystem::create_directories(newCard1, ec);
            }
            paths.mcRoot = folder;
            PS2Runtime::setIoPaths(paths);
        }
        // LOCAL PATCH: a backup that fails (a file another program holds, a folder that went away) never stops the game.
        try
        {
            ps2x::settings::backupMemoryCards(PS2Runtime::getIoPaths().mcRoot,
                                              ps2x::settings::getNumber("saves", "backups"));
        }
        catch (const std::exception &e)
        {
            std::cerr << "[saves] backup failed: " << e.what() << std::endl;
        }

        runtime.run();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        std::cout.flush();
        std::cerr.flush();
#if defined(_WIN32)
        // LOCAL PATCH: leave without running the DLLs' exit code. The graphics DLL's cleanup (the renderer's and the texture
        // cache's destructors) crashed at every exit and wrote a crash dump. Everything is saved and flushed by now.
        TerminateProcess(GetCurrentProcess(), static_cast<unsigned int>(g_ps2ExitCode.load()));
#endif
        std::_Exit(g_ps2ExitCode.load());
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
