// .hack//INFECTION launcher: a borderless window that shows launcher_assets/launcher.html (the ALTIMIT-styled page) in
// Microsoft Edge WebView2 and does what its buttons ask. The window code started from the Shinobi launcher's
// (launcher_webview.cpp in that project); the page, the settings bridge and the game handling are this port's own.
//
// Settings are the game's own list (ps2x::settings::definitions(), see launcher_settings_map.h), read from and written to
// settings.ini next to the game's ELF; launcher.ini (next to this program) keeps the launcher's own choices.
//
// Page -> host messages: one string, first line the command, then key=value lines (the page's send()):
//   save | play | stop | mute | minimize | maximize | close | opensaves | openfolder | browseiso | installiso
// ("save" and "play" carry only the settings the player changed.)
// Host -> page: values:<json, settings.ini again after the game ran> | saved | starting | running | exited | error:<text> | iso:ok|<path>|<text> | iso:bad|<path>|<text> |
//   install:<percent>|<file> | installed | install-error:<text> | max:0|1

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl.h>

#include "WebView2.h"

#include "launcher_ini.h"
#include "launcher_iso.h"
#include "launcher_settings_map.h"
#include "webview_job.h"
#include "runtime/ps2_settings.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace
{
    // ------------------------------------------------------------------ paths and files

    fs::path g_root;      // folder of the launcher
    fs::path g_gameDir;   // the game's files (SLUS_202.67, DATA/...) and settings.ini
    fs::path g_runner;    // the game program
    fs::path g_page;      // launcher_assets/launcher.html
    fs::path g_assets;    // launcher_assets
    launcher::Ini g_game; // settings.ini
    launcher::Ini g_mine; // launcher.ini

    HWND g_hwnd = nullptr;
    ComPtr<ICoreWebView2Controller> g_controller;
    ComPtr<ICoreWebView2> g_view;
    HANDLE g_gameProcess = nullptr;
    DWORD g_gamePid = 0;
    HANDLE g_gameJob = nullptr;     // the game and what it starts: a restart from the F1 menu is a new process
    ULONGLONG g_stopDeadline = 0;   // LOG OUT: when to give up waiting for the game to close by itself
    bool g_reportedRunning = false;
    std::wstring g_shotPath; // HACK_LAUNCHER_SHOT test hook

    constexpr UINT kPageMessage = WM_APP + 1; // a worker thread hands the page a message (lParam: new std::wstring)
    constexpr const char *kIncomplete = "instalacao_incompleta.txt"; // in the game folder while the disc is being copied
    constexpr const char *kBootFile = "SLUS_202.67"; // .hack//INFECTION (USA)
    constexpr const wchar_t *kTitle = L".hack//INFECTION";
    constexpr UINT_PTR kWatchTimer = 1;
    constexpr UINT_PTR kShotTimer = 2;
    constexpr int kPageWidth = 1120;
    constexpr int kPageHeight = 700;

    std::wstring widen(const std::string &text)
    {
        if (text.empty())
            return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        std::wstring out(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
        out.resize(static_cast<size_t>(n > 0 ? n - 1 : 0));
        return out;
    }

    std::string narrow(const std::wstring &text)
    {
        if (text.empty())
            return {};
        const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), n, nullptr, nullptr);
        out.resize(static_cast<size_t>(n > 0 ? n - 1 : 0));
        return out;
    }

    void post(const std::wstring &message)
    {
        if (g_view)
            g_view->PostWebMessageAsString(message.c_str());
    }

    // From any thread: the page gets the message on the window's own thread.
    void postFromThread(const std::wstring &message)
    {
        if (g_hwnd)
            PostMessageW(g_hwnd, kPageMessage, 0, reinterpret_cast<LPARAM>(new std::wstring(message)));
    }

    std::wstring fileUrl(const fs::path &path)
    {
        std::wstring p = path.wstring();
        std::replace(p.begin(), p.end(), L'\\', L'/');
        std::wstring out = L"file:///";
        for (wchar_t c : p)
            out += c == L' ' ? std::wstring(L"%20") : c == L'#' ? std::wstring(L"%23") : c == L'%' ? std::wstring(L"%25") : std::wstring(1, c);
        return out;
    }

    // Text for the player, in the language of the launcher ([interface] language: pt, en).
    std::string tr(const char *pt, const char *en)
    {
        return g_game.get("interface", "language", "pt") == "en" ? en : pt;
    }

    // The game's files are in the game folder (extracted from the user's disc image), all of them.
    bool gameInstalled()
    {
        std::error_code ec;
        return fs::exists(g_gameDir / kBootFile, ec) && fs::is_directory(g_gameDir / "DATA", ec) && !fs::exists(g_gameDir / kIncomplete, ec);
    }

    // Where the saves are: [saves] memcard_folder (relative to the game folder), one level up for both cards.
    fs::path savesFolder()
    {
        const fs::path card = fs::path(widen(g_game.get("saves", "memcard_folder", "../saves/mc0")));
        const fs::path full = card.is_absolute() ? card : g_gameDir / card;
        return full.parent_path().lexically_normal();
    }

    bool isoFileExists()
    {
        const std::string saved = g_mine.get("game", "iso", "");
        std::error_code ec;
        return !saved.empty() && fs::exists(fs::path(widen(saved)), ec);
    }

    // ------------------------------------------------------------------ the user's own disc image

    std::atomic<bool> g_installing{false};
    std::atomic<bool> g_cancelInstall{false};
    std::thread g_installThread;

    fs::path browseForImage()
    {
        ComPtr<IFileOpenDialog> dialog;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
            return {};
        const COMDLG_FILTERSPEC filters[] = {{L"Imagens de disco de PS2 (*.iso, *.bin, *.img)", L"*.iso;*.bin;*.img"},
                                             {L"Todos os arquivos", L"*.*"}};
        dialog->SetFileTypes(2, filters);
        dialog->SetTitle(L"Escolha a imagem do disco de .hack//INFECTION (USA)");
        DWORD options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
        const std::string last = g_mine.get("game", "iso", "");
        if (!last.empty())
        {
            ComPtr<IShellItem> folder;
            const std::wstring parent = fs::path(widen(last)).parent_path().wstring();
            if (SUCCEEDED(SHCreateItemFromParsingName(parent.c_str(), nullptr, IID_PPV_ARGS(&folder))))
                dialog->SetFolder(folder.Get());
        }
        if (FAILED(dialog->Show(g_hwnd)))
            return {};
        ComPtr<IShellItem> item;
        if (FAILED(dialog->GetResult(&item)))
            return {};
        PWSTR name = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) || !name)
            return {};
        fs::path path(name);
        CoTaskMemFree(name);
        return path;
    }

    void browseGameFile()
    {
        const fs::path path = browseForImage();
        if (path.empty())
            return;
        const launcher::iso::Check check = launcher::iso::check(path, kBootFile);
        if (check.ok)
        {
            g_mine.set("game", "iso", narrow(path.wstring()));
            g_mine.save((g_root / "launcher.ini").string());
        }
        post(widen(std::string(check.ok ? "iso:ok|" : "iso:bad|") + narrow(path.wstring()) + "|" + check.message));
    }

    void installFromImage()
    {
        if (g_installing.exchange(true))
            return;
        const fs::path image = fs::path(widen(g_mine.get("game", "iso", "")));
        if (image.empty() || !fs::exists(image))
        {
            g_installing = false;
            post(L"install-error:Escolha primeiro a imagem do disco (Procurar...).");
            return;
        }
        if (g_installThread.joinable())
            g_installThread.join();
        const fs::path destination = g_gameDir;
        g_cancelInstall = false;
        g_installThread = std::thread([image, destination]() {
            postFromThread(L"install:0|Lendo o disco...");
            const launcher::iso::Check check = launcher::iso::check(image, kBootFile);
            if (!check.ok)
            {
                postFromThread(widen("install-error:" + check.message));
                g_installing = false;
                return;
            }
            // Until every file is there the game does not count as installed, whatever interrupts the copy.
            std::error_code ec;
            fs::create_directories(destination, ec);
            std::ofstream(destination / kIncomplete) << "A copia do disco ainda nao terminou: abra o launcher e toque em Instalar para continuar.\n";
            int lastPercent = -1;
            const std::string error = launcher::iso::extractAll(image, destination, [&](int percent, const std::string &file) {
                if (percent != lastPercent)
                {
                    lastPercent = percent;
                    postFromThread(widen("install:" + std::to_string(percent) + "|" + file));
                }
                return !g_cancelInstall.load();
            });
            if (error.empty())
                fs::remove(destination / kIncomplete, ec);
            postFromThread(error.empty() ? std::wstring(L"installed") : widen("install-error:" + error));
            g_installing = false;
        });
    }

    // ------------------------------------------------------------------ settings <-> page

    using launcher::jsonString;
    using launcher::truthy;

    // The launcher's background music as a file:// URL, or empty when there is none.
    std::wstring musicUrl()
    {
        const std::string configured = g_mine.get("launcher", "music", "");
        if (!configured.empty())
        {
            const fs::path path = fs::path(widen(configured)).is_absolute() ? fs::path(widen(configured)) : g_root / widen(configured);
            return fs::exists(path) ? fileUrl(path) : std::wstring();
        }
        for (const char *ext : {".mp3", ".ogg", ".m4a", ".wav", ".flac", ".opus", ".webm"})
        {
            const fs::path path = g_assets / (std::string("music") + ext);
            if (fs::exists(path))
                return fileUrl(path);
        }
        return std::wstring();
    }

    // The comparison pictures in launcher_assets/comparar (<setting id>.<value>.jpg|png, see the page), by file name.
    std::string comparisonFiles()
    {
        std::string out = "[";
        std::error_code ec;
        bool first = true;
        for (const auto &entry : fs::directory_iterator(g_assets / "comparar", ec))
        {
            const std::string ext = narrow(entry.path().extension().wstring());
            if (ext != ".jpg" && ext != ".png" && ext != ".webp")
                continue;
            out += (first ? "" : ",") + jsonString(narrow(entry.path().filename().wstring()));
            first = false;
        }
        return out + "]";
    }

    std::string initScript()
    {
        const launcher::SettingGet get = [](const char *section, const char *key, const char *fallback)
        { return g_game.get(section, key, fallback); };
        std::ostringstream js;
        js << "window.__launcherInit={" << launcher::pageValues(get);
        const std::wstring music = musicUrl();
        js << ",music:" << (music.empty() ? std::string("null") : jsonString(narrow(music)))
           << ",muted:" << (truthy(g_mine.get("launcher", "music_muted", "false")) ? "true" : "false")
           << ",mode:" << jsonString(g_mine.get("launcher", "mode", "simple"))
           << ",iso:" << jsonString(g_mine.get("game", "iso", ""))
           << ",savesDir:" << jsonString(narrow(savesFolder().wstring()))
           << ",gameDir:" << jsonString(narrow(g_gameDir.wstring()))
           << ",isoFound:" << (isoFileExists() ? "true" : "false")
           << ",installed:" << (gameInstalled() ? "true" : "false")
           << ",runnerFound:" << (fs::exists(g_runner) ? "true" : "false")
           << ",compare:" << comparisonFiles() << ",ingame:false};";
        return js.str();
    }

    bool applyAndSave(const std::map<std::string, std::string> &values, std::string &error)
    {
        // The page sends what the player changed here; everything else stays as the file has it (the game's F1 menu writes to
        // it too), and a setting the file lacks is written with its default.
        g_game.load((g_gameDir / "settings.ini").string());
        const launcher::SettingSet set = [](const char *section, const char *key, const std::string &value)
        { g_game.set(section, key, value); };
        for (const ps2x::settings::Definition &d : ps2x::settings::definitions())
            if (g_game.get(d.section, d.key, "\x01") == "\x01")
                g_game.set(d.section, d.key, d.defaultValue ? d.defaultValue : "");
        launcher::applyPageValues(values, set);
        std::error_code ec;
        fs::create_directories(g_gameDir, ec);
        if (!g_game.save((g_gameDir / "settings.ini").string()))
        {
            error = "Não foi possível gravar " + narrow((g_gameDir / "settings.ini").wstring());
            return false;
        }
        return true;
    }

    // The page gets what settings.ini says now (the game's F1 menu may have changed it).
    void reloadSettings()
    {
        g_game.load((g_gameDir / "settings.ini").string());
        const launcher::SettingGet get = [](const char *section, const char *key, const char *fallback)
        { return g_game.get(section, key, fallback); };
        post(widen("values:" + launcher::valuesJson(get)));
    }

    // ------------------------------------------------------------------ the game process

    // logs/ultimo_jogo.log of the run before becomes logs/jogo_<date>.log; the 8 newest stay.
    void keepOldLog(const fs::path &logs)
    {
        std::error_code ec;
        const fs::path last = logs / "ultimo_jogo.log";
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (GetFileAttributesExW(last.wstring().c_str(), GetFileExInfoStandard, &info))
        {
            FILETIME local{};
            SYSTEMTIME t{};
            FileTimeToLocalFileTime(&info.ftLastWriteTime, &local);
            FileTimeToSystemTime(&local, &t);
            wchar_t name[64];
            swprintf(name, 64, L"jogo_%04u%02u%02u_%02u%02u%02u.log", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            fs::rename(last, logs / name, ec);
        }
        std::vector<fs::path> old;
        for (const auto &entry : fs::directory_iterator(logs, ec))
        {
            const std::wstring name = entry.path().filename().wstring();
            if (name.rfind(L"jogo_", 0) == 0 && entry.path().extension() == L".log")
                old.push_back(entry.path());
        }
        std::sort(old.begin(), old.end());
        for (size_t i = 0; i + 8 < old.size(); ++i)
            fs::remove(old[i], ec);
    }

    // The game program again, started by the one that just ended (F1, "restart the game"); 0 when there is none.
    DWORD restartedGame()
    {
        if (!g_gameJob)
            return 0;
        std::vector<uint8_t> buffer(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 256 * sizeof(ULONG_PTR));
        auto *list = reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST *>(buffer.data());
        if (!QueryInformationJobObject(g_gameJob, JobObjectBasicProcessIdList, list, static_cast<DWORD>(buffer.size()), nullptr))
            return 0;
        for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i)
        {
            const DWORD pid = static_cast<DWORD>(list->ProcessIdList[i]);
            HANDLE process = pid != g_gamePid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
            if (!process)
                continue;
            wchar_t path[1024] = {};
            DWORD length = 1024;
            const bool named = QueryFullProcessImageNameW(process, 0, path, &length) != 0;
            CloseHandle(process);
            if (named && _wcsicmp(fs::path(path).filename().wstring().c_str(), g_runner.filename().wstring().c_str()) == 0)
                return pid;
        }
        return 0;
    }

    void tellAboutCrash(DWORD code)
    {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(code));
        const fs::path log = g_root / "logs" / "ultimo_jogo.log";
        const std::string text = tr("O jogo fechou por causa de um erro (código ", "The game closed because of an error (code ") + hex + ").\n\n" +
                                 tr("O que aconteceu está neste arquivo; envie-o ao relatar o problema:\n", "What happened is in this file; send it when you report the problem:\n") +
                                 narrow(log.wstring()) + "\n\n" + tr("Abrir a pasta do arquivo?", "Open the file's folder?");
        if (MessageBoxW(g_hwnd, widen(text).c_str(), kTitle, MB_ICONERROR | MB_YESNO | MB_SETFOREGROUND) == IDYES)
            ShellExecuteW(nullptr, L"open", L"explorer.exe", (L"/select,\"" + log.wstring() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
    }

    bool startGame(std::string &error)
    {
        if (!gameInstalled())
        {
            error = "Os arquivos do jogo ainda não estão prontos: em Disco, escolha a imagem de .hack//INFECTION (USA) e "
                    "toque em Instalar.";
            return false;
        }
        if (!fs::exists(g_runner))
        {
            error = "Programa do jogo não encontrado: " + narrow(g_runner.wstring());
            return false;
        }
        std::error_code ec;
        fs::create_directories(g_root / "logs", ec);
        keepOldLog(g_root / "logs");
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        HANDLE log = CreateFileW((g_root / "logs" / "ultimo_jogo.log").wstring().c_str(), GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = log != INVALID_HANDLE_VALUE ? log : nullptr;
        si.hStdError = log != INVALID_HANDLE_VALUE ? log : nullptr;
        PROCESS_INFORMATION pi{};
        std::wstring command = L"\"" + g_runner.wstring() + L"\" \"" + (g_gameDir / kBootFile).wstring() + L"\"";
        const BOOL ok = CreateProcessW(g_runner.wstring().c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                                       nullptr, g_gameDir.wstring().c_str(), &si, &pi);
        if (log != INVALID_HANDLE_VALUE)
            CloseHandle(log);
        if (!ok)
        {
            error = "Não foi possível iniciar o jogo (erro do Windows " + std::to_string(GetLastError()) + ")";
            return false;
        }
        if (g_gameJob)
            CloseHandle(g_gameJob);
        g_gameJob = CreateJobObjectW(nullptr, nullptr);
        if (g_gameJob && !AssignProcessToJobObject(g_gameJob, pi.hProcess))
        {
            CloseHandle(g_gameJob);
            g_gameJob = nullptr;
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        g_stopDeadline = 0;
        g_gameProcess = pi.hProcess;
        g_gamePid = pi.dwProcessId;
        g_reportedRunning = false;
        SetTimer(g_hwnd, kWatchTimer, 400, nullptr);
        return true;
    }

    BOOL CALLBACK findGameWindow(HWND hwnd, LPARAM found)
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == g_gamePid && IsWindowVisible(hwnd))
        {
            *reinterpret_cast<bool *>(found) = true;
            return FALSE;
        }
        return TRUE;
    }

    void watchGame()
    {
        if (!g_gameProcess)
        {
            KillTimer(g_hwnd, kWatchTimer);
            return;
        }
        if (WaitForSingleObject(g_gameProcess, 0) == WAIT_OBJECT_0)
        {
            DWORD code = 0;
            GetExitCodeProcess(g_gameProcess, &code);
            CloseHandle(g_gameProcess);
            g_gameProcess = nullptr;
            if (const DWORD next = code == 0 && !g_stopDeadline ? restartedGame() : 0)
            {
                g_gameProcess = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, next);
                if (g_gameProcess)
                {
                    g_gamePid = next;
                    reloadSettings();
                    return;
                }
            }
            g_stopDeadline = 0;
            KillTimer(g_hwnd, kWatchTimer);
            ShowWindow(g_hwnd, SW_RESTORE);
            reloadSettings();
            post(L"exited");
            if (code != 0)
                tellAboutCrash(code);
            return;
        }
        if (g_stopDeadline && GetTickCount64() > g_stopDeadline)
        {
            TerminateProcess(g_gameProcess, 0);
            return;
        }
        if (!g_reportedRunning)
        {
            bool found = false;
            EnumWindows(findGameWindow, reinterpret_cast<LPARAM>(&found));
            if (found)
            {
                g_reportedRunning = true;
                post(L"running");
                if (truthy(g_mine.get("launcher", "minimize_while_playing", "true")))
                    ShowWindow(g_hwnd, SW_MINIMIZE);
            }
        }
    }

    void stopGame()
    {
        if (!g_gameProcess)
            return;
        // A normal close; watchGame() forces it only if the game does not answer for a long time (it may be saving).
        bool closed = false;
        EnumWindows(
            [](HWND hwnd, LPARAM closedFlag) -> BOOL {
                DWORD pid = 0;
                GetWindowThreadProcessId(hwnd, &pid);
                if (pid == g_gamePid && IsWindowVisible(hwnd))
                {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    *reinterpret_cast<bool *>(closedFlag) = true;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&closed));
        g_stopDeadline = GetTickCount64() + (closed ? 15000 : 1000);
    }

    // ------------------------------------------------------------------ messages from the page

    void onMessage(const std::string &message)
    {
        std::istringstream in(message);
        std::string command, line;
        std::getline(in, command);
        std::map<std::string, std::string> values;
        while (std::getline(in, line))
        {
            const size_t eq = line.find('=');
            if (eq != std::string::npos)
                values[line.substr(0, eq)] = line.substr(eq + 1);
        }
        std::string error;
        if (command == "save")
            post(applyAndSave(values, error) ? L"saved" : widen("error:" + error));
        else if (command == "play")
        {
            if (g_gameProcess)
                return;
            if (!applyAndSave(values, error) || !startGame(error))
                post(widen("error:" + error));
            else
                post(L"starting");
        }
        else if (command == "stop")
            stopGame();
        else if (command == "mute")
        {
            g_mine.set("launcher", "music_muted", values["muted"] == "1" ? "true" : "false");
            g_mine.save((g_root / "launcher.ini").string());
        }
        else if (command == "pref")
        {
            // The page's look (simple / advanced), kept in launcher.ini.
            const std::string mode = values["mode"];
            if (mode == "simple" || mode == "advanced")
            {
                g_mine.set("launcher", "mode", mode);
                g_mine.save((g_root / "launcher.ini").string());
            }
        }
        else if (command == "minimize")
            ShowWindow(g_hwnd, SW_MINIMIZE);
        else if (command == "maximize")
            ShowWindow(g_hwnd, IsZoomed(g_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
        else if (command == "close")
            PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        else if (command == "browseiso")
            browseGameFile();
        else if (command == "installiso")
            installFromImage();
        else if (command == "opensaves")
        {
            std::error_code ec;
            fs::create_directories(savesFolder(), ec);
            ShellExecuteW(nullptr, L"open", savesFolder().wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        else if (command == "openfolder")
            ShellExecuteW(nullptr, L"open", g_gameDir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    // ------------------------------------------------------------------ WebView2

    // The page is a fixed kPageWidth x kPageHeight design: fill the web view and scale the page to fit it.
    void fitPage()
    {
        if (!g_controller)
            return;
        RECT bounds;
        GetClientRect(g_hwnd, &bounds);
        g_controller->put_Bounds(bounds);
        const double scale = GetDpiForWindow(g_hwnd) / 96.0;
        const double w = (bounds.right - bounds.left) / scale;
        const double h = (bounds.bottom - bounds.top) / scale;
        if (w < 1.0 || h < 1.0)
            return; // minimised
        g_controller->put_ZoomFactor(std::max(std::min(w / kPageWidth, h / kPageHeight), 0.25));
        static int s_lastMax = -1;
        const int maxed = IsZoomed(g_hwnd) ? 1 : 0;
        if (maxed != s_lastMax && g_view)
        {
            s_lastMax = maxed;
            post(maxed ? L"max:1" : L"max:0");
        }
    }

    void saveShotAndQuit()
    {
        if (!g_view)
            return;
        ComPtr<IStream> stream;
        if (FAILED(SHCreateStreamOnFileEx(g_shotPath.c_str(), STGM_CREATE | STGM_WRITE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr,
                                          &stream)))
        {
            PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
            return;
        }
        g_view->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.Get(),
                               Callback<ICoreWebView2CapturePreviewCompletedHandler>([stream](HRESULT) -> HRESULT {
                                   stream->Commit(STGC_DEFAULT);
                                   PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
                                   return S_OK;
                               }).Get());
    }

    void createWebView()
    {
        wchar_t local[MAX_PATH] = {};
        SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local);
        const std::wstring dataDir = std::wstring(local) + L"\\DotHackLauncher\\WebView2";
        const std::string init = initScript();
        // The launcher music may start on its own (no click first). (The options class of WebView2EnvironmentOptions.h
        // does not build with clang-cl; the environment variable does the same.)
        SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", L"--autoplay-policy=no-user-gesture-required");
        CreateCoreWebView2EnvironmentWithOptions(
            nullptr, dataDir.c_str(), nullptr,
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [init](HRESULT result, ICoreWebView2Environment *env) -> HRESULT {
                    if (FAILED(result) || !env)
                    {
                        MessageBoxW(g_hwnd,
                                    L"O launcher precisa do Microsoft Edge WebView2 Runtime.\n"
                                    L"Ele vem com o Windows 11; no Windows 10, instale pelo site da Microsoft.",
                                    kTitle, MB_ICONERROR);
                        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
                        return S_OK;
                    }
                    return env->CreateCoreWebView2Controller(
                        g_hwnd, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                    [init](HRESULT result, ICoreWebView2Controller *controller) -> HRESULT {
                                        if (FAILED(result) || !controller)
                                            return S_OK;
                                        g_controller = controller;
                                        g_controller->get_CoreWebView2(&g_view);
                                        endBrowserWithProgram(g_view.Get());
                                        ComPtr<ICoreWebView2Controller2> controller2;
                                        if (SUCCEEDED(g_controller.As(&controller2)))
                                            controller2->put_DefaultBackgroundColor({255, 0x05, 0x0c, 0x16});
                                        ComPtr<ICoreWebView2Settings> settings;
                                        g_view->get_Settings(&settings);
                                        settings->put_AreDefaultContextMenusEnabled(FALSE);
                                        settings->put_IsStatusBarEnabled(FALSE);
                                        settings->put_IsZoomControlEnabled(FALSE);
                                        settings->put_AreDevToolsEnabled(std::getenv("HACK_LAUNCHER_DEVTOOLS") ? TRUE : FALSE);
                                        // The page's title bar (CSS app-region: drag) acts as the window's own.
                                        ComPtr<ICoreWebView2Settings9> settings9;
                                        if (SUCCEEDED(settings.As(&settings9)))
                                            settings9->put_IsNonClientRegionSupportEnabled(TRUE);
                                        fitPage();
                                        g_view->AddScriptToExecuteOnDocumentCreated(widen(init).c_str(), nullptr);
                                        EventRegistrationToken token;
                                        g_view->add_WebMessageReceived(
                                            Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                                [](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT {
                                                    LPWSTR text = nullptr;
                                                    if (SUCCEEDED(args->TryGetWebMessageAsString(&text)) && text)
                                                    {
                                                        onMessage(narrow(text));
                                                        CoTaskMemFree(text);
                                                    }
                                                    return S_OK;
                                                })
                                                .Get(),
                                            &token);
                                        g_view->add_NavigationCompleted(
                                            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                                [](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *) -> HRESULT {
                                                    post(IsZoomed(g_hwnd) ? L"max:1" : L"max:0");
                                                    // Test hook: run a script against the page (e.g. open a tab), before the picture when one is asked for.
                                                    if (const char *js = std::getenv("HACK_LAUNCHER_JS"))
                                                        g_view->ExecuteScript(widen("setTimeout(()=>{" + std::string(js) + "},900);").c_str(),
                                                                              nullptr);
                                                    if (!g_shotPath.empty())
                                                        SetTimer(g_hwnd, kShotTimer, 2600, nullptr);
                                                    return S_OK;
                                                })
                                                .Get(),
                                            &token);
                                        g_view->Navigate(fileUrl(g_page).c_str());
                                        return S_OK;
                                    })
                                    .Get());
                })
                .Get());
    }

    LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_SIZE:
            fitPage();
            return 0;
        case WM_GETMINMAXINFO:
        {
            // A window with no frame would cover the taskbar when maximised: keep it to the monitor's work area.
            auto *info = reinterpret_cast<MINMAXINFO *>(lp);
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
            {
                info->ptMaxPosition = {mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top};
                info->ptMaxSize = {mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top};
            }
            return 0;
        }
        case WM_DPICHANGED:
        {
            const RECT *suggested = reinterpret_cast<const RECT *>(lp);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case kPageMessage:
        {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring *>(lp));
            if (text)
                post(*text);
            return 0;
        }
        case WM_TIMER:
            if (wp == kWatchTimer)
                watchGame();
            else if (wp == kShotTimer)
            {
                KillTimer(hwnd, kShotTimer);
                saveShotAndQuit();
            }
            return 0;
        case WM_CLOSE:
            if (g_installing && g_shotPath.empty())
            {
                const std::string text = tr("O jogo ainda está sendo instalado.\n\nFechar agora? Depois é só tocar em Instalar: a cópia continua de onde parou.",
                                            "The game is still being installed.\n\nClose now? Press Install later: the copy goes on from where it stopped.");
                if (g_installing && MessageBoxW(hwnd, widen(text).c_str(), kTitle, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES)
                    return 0;
                g_cancelInstall = true;
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (g_controller)
                g_controller->Close();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    // The game folder: launcher.ini [paths] game, else game/ next to the launcher or above it, else (a development
    // build) the first iso/ above the launcher that holds the game's ELF.
    fs::path findGameDir()
    {
        const std::string configured = g_mine.get("paths", "game", "");
        if (!configured.empty())
            return fs::path(widen(configured));
        std::error_code ec;
        for (fs::path dir = g_root; !dir.empty(); dir = dir.parent_path())
        {
            for (const char *name : {"game", "iso"})
                if (fs::exists(dir / name / kBootFile, ec))
                    return dir / name;
            if (dir == dir.parent_path())
                break;
        }
        return g_root / "game";
    }

    // The game program: launcher.ini [paths] runner, else next to the launcher or in its bin folder.
    fs::path findRunner()
    {
        const std::string configured = g_mine.get("paths", "runner", "");
        if (!configured.empty())
            return fs::path(widen(configured));
        std::error_code ec;
        for (const fs::path &candidate : {g_root / "ps2EntryRunner.exe", g_root / "bin" / "ps2EntryRunner.exe",
                                          g_root / "bin" / "dothack.exe"})
            if (fs::exists(candidate, ec))
                return candidate;
        return g_root / "ps2EntryRunner.exe";
    }
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_root = fs::path(exe).parent_path();
    g_mine.load((g_root / "launcher.ini").string());
    g_gameDir = findGameDir();
    g_runner = findRunner();
    g_assets = g_root / "launcher_assets";
    g_page = fs::path(widen(g_mine.get("paths", "page", narrow((g_assets / "launcher.html").wstring()))));
    if (const wchar_t *dir = _wgetenv(L"HACK_LAUNCHER_GAMEDIR")) // test hook: work on a copy of settings.ini
        g_gameDir = fs::path(dir);
    if (const wchar_t *page = _wgetenv(L"HACK_LAUNCHER_PAGE"))
    {
        g_page = fs::path(page);
        g_assets = g_page.parent_path();
    }
    g_game.load((g_gameDir / "settings.ini").string());
    if (const char *shot = std::getenv("HACK_LAUNCHER_SHOT"))
        g_shotPath = widen(shot);

    if (!fs::exists(g_page))
    {
        if (!fs::exists(g_assets))
        {
            MessageBoxW(nullptr,
                        L"O launcher foi aberto de dentro do arquivo .zip baixado.\n\n"
                        L"Extraia o download inteiro primeiro (botão direito no .zip, \"Extrair Tudo...\") e abra o launcher "
                        L"na pasta nova.",
                        kTitle, MB_ICONINFORMATION);
            return 1;
        }
        MessageBoxW(nullptr, (L"A página do launcher não foi encontrada:\n" + g_page.wstring()).c_str(), kTitle, MB_ICONERROR);
        return 1;
    }

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = windowProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0x05, 0x0c, 0x16));
    wc.lpszClassName = L"DotHackLauncher";
    wc.hIcon = static_cast<HICON>(LoadImageW(nullptr, (g_assets / "icon.ico").wstring().c_str(), IMAGE_ICON, 0, 0,
                                             LR_LOADFROMFILE | LR_DEFAULTSIZE));
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    const UINT dpi = GetDpiForSystem();
    const int w = MulDiv(kPageWidth, static_cast<int>(dpi), 96);
    const int h = MulDiv(kPageHeight, static_cast<int>(dpi), 96);
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, kTitle, WS_POPUP | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU,
                             work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h,
                             nullptr, nullptr, instance, nullptr);
    const int corner = 2; // DWMWCP_ROUND (Windows 11)
    DwmSetWindowAttribute(g_hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    ShowWindow(g_hwnd, g_shotPath.empty() ? show : SW_SHOWNOACTIVATE);
    UpdateWindow(g_hwnd);
    createWebView();

    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0))
    {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    if (g_installThread.joinable())
        g_installThread.join(); // a running set-up finishes (the copy is resumable: files already there are skipped)
    if (g_gameProcess)
        CloseHandle(g_gameProcess);
    CoUninitialize();
    return 0;
}
