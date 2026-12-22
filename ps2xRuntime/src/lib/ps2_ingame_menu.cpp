// LOCAL PATCH: the in-game menu (see runtime/ps2_ingame_menu.h). A WebView2 child of the game window showing the launcher
// page with window.__launcherInit.ingame = true. The page's messages are the launcher's (see launcher_webview.cpp):
//   resume | save | restart | quit | openfolder | close  (+ key=value lines for save/restart)
// and it gets back: saved:live | saved:restart | error:<text>.
#include "runtime/ps2_ingame_menu.h"

#include "runtime/ps2_settings.h"
#include "../launcher/launcher_settings_map.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl.h>

#include "WebView2.h"
#include "../launcher/webview_job.h"
// WebView2EnvironmentOptions.h does not compile with clang-cl; the default options (nullptr) are what the menu uses.
#endif

namespace fs = std::filesystem;

namespace ps2x::ingame
{
#if defined(_WIN32)
    namespace
    {
        using Microsoft::WRL::Callback;
        using Microsoft::WRL::ComPtr;

        enum class State
        {
            Idle,     // nothing created yet
            Creating, // environment / controller on the way
            Ready,
            Failed,
        };

        // The environment this program was started with. ps2x::settings::load() puts the options in PS2X_* variables, and a
        // variable wins over settings.ini: a restarted game that inherited them would keep the old options and never save
        // the new ones.
        const std::wstring g_startEnvironment = []()
        {
            std::wstring out;
            if (wchar_t *block = GetEnvironmentStringsW())
            {
                const wchar_t *end = block;
                while (*end)
                    end += wcslen(end) + 1;
                out.assign(static_cast<const wchar_t *>(block), end + 1);
                FreeEnvironmentStringsW(block);
            }
            return out;
        }();

        State g_state = State::Idle;
        bool g_open = false;
        bool g_wantOpen = false; // asked to open while still creating
        // The compact panel (bottom left, the game in view, live settings) or the full page (centred, the game dimmed and
        // paused). The page switches with "layout\nmode=full|compact"; every opening starts compact.
        bool g_full = false;
        HWND g_parent = nullptr;
        ComPtr<ICoreWebView2Controller> g_controller;
        ComPtr<ICoreWebView2> g_view;
        std::wstring g_scriptId;
        Request g_request = Request::None;
        RECT g_lastBounds{};

        std::wstring widen(const std::string &text)
        {
            const int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
            std::wstring out(static_cast<size_t>(n > 0 ? n : 1), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), n);
            out.resize(wcslen(out.c_str()));
            return out;
        }

        std::string narrow(const std::wstring &text)
        {
            const int n = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string out(static_cast<size_t>(n > 0 ? n : 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), n, nullptr, nullptr);
            out.resize(std::strlen(out.c_str()));
            return out;
        }

        // The page: PS2X_MENU_PAGE, else launcher_assets/launcher.html in this folder or the one above (the game runs in game/).
        fs::path pagePath()
        {
            if (const char *e = std::getenv("PS2X_MENU_PAGE"))
                return fs::path(e);
            std::error_code ec;
            for (const char *candidate : {"launcher_assets/launcher.html", "../launcher_assets/launcher.html"})
                if (fs::exists(candidate, ec))
                    return fs::absolute(candidate, ec);
            // Next to the game program (a build folder or a release's bin), or one folder above it.
            wchar_t exe[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exe, MAX_PATH);
            for (const fs::path &dir : {fs::path(exe).parent_path(), fs::path(exe).parent_path().parent_path()})
                if (fs::exists(dir / "launcher_assets" / "launcher.html", ec))
                    return dir / "launcher_assets" / "launcher.html";
            return fs::path();
        }

        std::wstring fileUrl(const fs::path &path)
        {
            std::wstring p = path.wstring();
            std::wstring out = L"file:///";
            for (wchar_t c : p)
                out += c == L'\\' ? std::wstring(L"/") : c == L' ' ? std::wstring(L"%20") : std::wstring(1, c);
            return out;
        }

        launcher::SettingGet settingGet()
        {
            return [](const char *section, const char *key, const char *fallback)
            {
                const std::string value = ps2x::settings::get(section, key);
                return value.empty() ? std::string(fallback) : value;
            };
        }

        // The with/without pictures next to the page (launcher_assets/comparar), by file name, as a JSON list.
        std::string comparisonFiles(const fs::path &page)
        {
            std::string out = "[";
            std::error_code ec;
            for (const auto &entry : fs::directory_iterator(page.parent_path() / "comparar", ec))
            {
                const std::string name = entry.path().filename().string();
                const std::string ext = entry.path().extension().string();
                if ((ext != ".jpg" && ext != ".png" && ext != ".webp") || name.find_first_of("\"\\") != std::string::npos)
                    continue;
                out += (out.size() > 1 ? ",\"" : "\"") + name + "\"";
            }
            return out + "]";
        }

        std::string initScript()
        {
            std::ostringstream js;
            js << "window.__launcherInit={" << launcher::pageValues(settingGet())
               << ",music:null,muted:true,ingame:true,layout:\"" << (g_full ? "full" : "compact") << "\""
               << ",compare:" << comparisonFiles(pagePath())
               << ",restart:" << (ps2x::settings::restartNeeded() ? "true" : "false") << "};";
            return js.str();
        }

        void post(const wchar_t *message)
        {
            if (g_view)
                g_view->PostWebMessageAsString(message);
        }

        // The page's values into the live settings, then the file. True when a restart is needed for some of them.
        bool applyAndSave(const std::map<std::string, std::string> &values)
        {
            const launcher::SettingSet set = [](const char *section, const char *key, const std::string &value)
            { ps2x::settings::set(section, key, value); };
            launcher::applyPageValues(values, set);
            ps2x::settings::save();
            return ps2x::settings::restartNeeded();
        }

        void layout();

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
            if (command == "resume" || command == "close")
                close();
            else if (command == "save")
                post(applyAndSave(values) ? L"saved:restart" : L"saved:live");
            else if (command == "restart")
            {
                applyAndSave(values);
                g_request = Request::Restart;
            }
            else if (command == "quit")
                g_request = Request::Quit;
            else if (command == "layout")
            {
                g_full = values["mode"] == "full";
                g_lastBounds = RECT{};
                layout();
            }
            else if (command == "openfolder")
            {
                std::error_code ec;
                ShellExecuteW(nullptr, L"open", fs::current_path(ec).wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        }

        // Full: the page's 1120 x 700 layout, as large as 90% of the window allows, centred. Compact: a 380-pixel-wide
        // column in the bottom-left corner, scaled with the window's height, so the game stays in view.
        void layout()
        {
            if (!g_controller || !g_parent)
                return;
            RECT client{};
            GetClientRect(g_parent, &client);
            const double cw = client.right - client.left, ch = client.bottom - client.top;
            if (cw < 50 || ch < 50)
                return;
            double scale = 1.0;
            RECT bounds{};
            if (g_full)
            {
                scale = std::min(cw * 0.9 / 1120.0, ch * 0.9 / 700.0);
                const int w = static_cast<int>(1120.0 * scale), h = static_cast<int>(700.0 * scale);
                bounds = RECT{static_cast<LONG>((cw - w) / 2), static_cast<LONG>((ch - h) / 2), 0, 0};
                bounds.right = bounds.left + w;
                bounds.bottom = bounds.top + h;
            }
            else
            {
                scale = std::clamp(ch / 1000.0, 0.62, 1.6);
                const double margin = 14.0 * scale;
                const int w = static_cast<int>(std::min(380.0 * scale, cw * 0.45));
                const int h = static_cast<int>(std::min(640.0 * scale, ch - 2.0 * margin));
                bounds = RECT{static_cast<LONG>(margin), static_cast<LONG>(ch - margin - h), 0, 0};
                bounds.right = bounds.left + w;
                bounds.bottom = bounds.top + h;
            }
            if (std::memcmp(&bounds, &g_lastBounds, sizeof(RECT)) == 0)
                return;
            g_lastBounds = bounds;
            g_controller->put_Bounds(bounds);
            const double dpi = GetDpiForWindow(g_parent) / 96.0;
            g_controller->put_ZoomFactor(scale / (dpi > 0.0 ? dpi : 1.0));
        }

        // Fresh values every time the menu opens: the init script is replaced, then the page reloaded.
        void showPage()
        {
            if (!g_view)
                return;
            const fs::path page = pagePath();
            if (page.empty())
            {
                std::fprintf(stderr, "[menu] launcher_assets/launcher.html not found (PS2X_MENU_PAGE sets it)\n");
                close();
                return;
            }
            if (!g_scriptId.empty())
                g_view->RemoveScriptToExecuteOnDocumentCreated(g_scriptId.c_str());
            const std::wstring url = fileUrl(page);
            g_view->AddScriptToExecuteOnDocumentCreated(
                widen(initScript()).c_str(),
                Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                    [url](HRESULT, LPCWSTR id) -> HRESULT
                    {
                        g_scriptId = id ? id : L"";
                        if (g_view)
                            g_view->Navigate(url.c_str());
                        return S_OK;
                    })
                    .Get());
            g_lastBounds = RECT{};
            layout();
            g_controller->put_IsVisible(TRUE);
            g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        }

        void create()
        {
            g_state = State::Creating;
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (com == RPC_E_CHANGED_MODE)
                std::fprintf(stderr, "[menu] the window thread is not single-threaded COM; the menu may not open\n");
            wchar_t local[MAX_PATH] = {};
            SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, local);
            const std::wstring dataDir = std::wstring(local) + L"\\DotHackLauncher\\WebView2Game";
            const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
                nullptr, dataDir.c_str(), nullptr,
                Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                    [](HRESULT result, ICoreWebView2Environment *env) -> HRESULT
                    {
                        if (FAILED(result) || !env)
                        {
                            std::fprintf(stderr, "[menu] WebView2 is not available (0x%08lx)\n", static_cast<unsigned long>(result));
                            g_state = State::Failed;
                            close();
                            return S_OK;
                        }
                        return env->CreateCoreWebView2Controller(
                            g_parent, Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                                          [](HRESULT result, ICoreWebView2Controller *controller) -> HRESULT
                                          {
                                              if (FAILED(result) || !controller)
                                              {
                                                  g_state = State::Failed;
                                                  close();
                                                  return S_OK;
                                              }
                                              g_controller = controller;
                                              g_controller->get_CoreWebView2(&g_view);
                                              endBrowserWithProgram(g_view.Get());
                                              g_controller->put_IsVisible(FALSE);
                                              ComPtr<ICoreWebView2Controller2> controller2;
                                              if (SUCCEEDED(g_controller.As(&controller2)))
                                                  controller2->put_DefaultBackgroundColor({255, 0x05, 0x0c, 0x16});
                                              ComPtr<ICoreWebView2Settings> settings;
                                              g_view->get_Settings(&settings);
                                              settings->put_AreDefaultContextMenusEnabled(FALSE);
                                              settings->put_IsStatusBarEnabled(FALSE);
                                              settings->put_IsZoomControlEnabled(FALSE);
                                              settings->put_AreDevToolsEnabled(std::getenv("HACK_LAUNCHER_DEVTOOLS") ? TRUE : FALSE);
                                              EventRegistrationToken token;
                                              g_view->add_WebMessageReceived(
                                                  Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                                                      [](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *args) -> HRESULT
                                                      {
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
                                              // Test aid: PS2X_MENU_SHOT=<file.png> saves a picture of the page 2.5 s after
                                              // each load (it runs on its own window thread, so a timer queue thread posts it).
                                              g_view->add_NavigationCompleted(
                                                  Callback<ICoreWebView2NavigationCompletedEventHandler>(
                                                      [](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *) -> HRESULT
                                                      {
                                                          if (const char *shot = std::getenv("PS2X_MENU_SHOT"))
                                                          {
                                                              if (const char *js = std::getenv("PS2X_MENU_JS"))
                                                                  g_view->ExecuteScript(widen(js).c_str(), nullptr);
                                                              SetTimer(g_parent, 0x4D53, 2500, [](HWND hwnd, UINT, UINT_PTR id, DWORD) {
                                                                  KillTimer(hwnd, id);
                                                                  if (!g_view)
                                                                      return;
                                                                  ComPtr<IStream> stream;
                                                                  if (FAILED(SHCreateStreamOnFileEx(widen(std::getenv("PS2X_MENU_SHOT")).c_str(),
                                                                                                    STGM_CREATE | STGM_WRITE, FILE_ATTRIBUTE_NORMAL, TRUE,
                                                                                                    nullptr, &stream)))
                                                                      return;
                                                                  g_view->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.Get(),
                                                                                         Callback<ICoreWebView2CapturePreviewCompletedHandler>(
                                                                                             [stream](HRESULT) -> HRESULT
                                                                                             {
                                                                                                 stream->Commit(STGC_DEFAULT);
                                                                                                 std::fprintf(stderr, "[menu] picture saved\n");
                                                                                                 return S_OK;
                                                                                             })
                                                                                             .Get());
                                                              });
                                                          }
                                                          return S_OK;
                                                      })
                                                      .Get(),
                                                  &token);
                                              g_state = State::Ready;
                                              std::fprintf(stderr, "[menu] ready\n");
                                              if (g_wantOpen)
                                                  showPage();
                                              return S_OK;
                                          })
                                          .Get());
                    })
                    .Get());
            if (FAILED(hr))
            {
                std::fprintf(stderr, "[menu] WebView2 could not start (0x%08lx)\n", static_cast<unsigned long>(hr));
                g_state = State::Failed;
            }
        }
    }

    void open(void *window)
    {
        if (g_open)
            return;
        g_parent = static_cast<HWND>(window);
        if (!g_parent || g_state == State::Failed)
            return;
        g_open = true;
        g_wantOpen = true;
        g_full = false;
        ps2x::settings::setInputBlocked(true);
        std::fprintf(stderr, "[menu] open\n");
        if (g_state == State::Idle)
            create();
        else if (g_state == State::Ready)
            showPage();
    }

    void close()
    {
        if (!g_open)
            return;
        g_open = false;
        g_wantOpen = false;
        if (g_controller)
            g_controller->put_IsVisible(FALSE);
        ps2x::settings::setInputBlocked(false);
        if (g_parent)
            SetFocus(g_parent);
        std::fprintf(stderr, "[menu] closed\n");
    }

    bool isOpen()
    {
        return g_open;
    }

    bool pausesGame()
    {
        return g_open && (g_full || ps2x::settings::getBool("video", "menu_pause"));
    }

    float dimAmount()
    {
        if (!g_open)
            return 0.0f;
        return g_full ? 0.6f : ps2x::settings::getBool("video", "menu_dim") ? 0.45f : 0.0f;
    }

    void update(void *window)
    {
        if (!g_open)
            return;
        g_parent = static_cast<HWND>(window);
        layout();
    }

    Request takeRequest()
    {
        const Request request = g_request;
        g_request = Request::None;
        return request;
    }

    bool relaunchGame()
    {
        // The same program, command line and folder, with the environment this one started with; the log goes on in the same
        // file (the launcher's logs/ultimo_jogo.log).
        std::wstring command = GetCommandLineW();
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        for (HANDLE handle : {si.hStdOutput, si.hStdError})
            if (handle && handle != INVALID_HANDLE_VALUE)
                SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        PROCESS_INFORMATION pi{};
        std::wstring environment = g_startEnvironment;
        std::error_code ec;
        const std::wstring folder = fs::current_path(ec).wstring();
        if (!CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT,
                            environment.empty() ? nullptr : environment.data(), folder.c_str(), &si, &pi))
        {
            std::fprintf(stderr, "[menu] restart failed (Windows error %lu)\n", GetLastError());
            return false;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        std::fprintf(stderr, "[menu] restarting the game\n");
        return true;
    }
#else
    void open(void *) {}
    void close() {}
    bool isOpen() { return false; }
    bool pausesGame() { return false; }
    float dimAmount() { return 0.0f; }
    void update(void *) {}
    Request takeRequest() { return Request::None; }
    bool relaunchGame() { return false; }
#endif
}
