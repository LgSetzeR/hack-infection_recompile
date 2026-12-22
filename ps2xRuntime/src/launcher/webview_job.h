#pragma once
// The browser of a WebView2 view is a process of its own. When the program that owns the view was ended by force, the
// browser stayed alive for a while and the next start, which shares its data folder, got an empty window. In this job it
// ends with the program, however that happens. Include after windows.h and WebView2.h.

inline void endBrowserWithProgram(ICoreWebView2 *view)
{
    UINT32 pid = 0;
    if (!view || FAILED(view->get_BrowserProcessId(&pid)) || !pid)
        return;
    static HANDLE s_job = nullptr; // never closed: Windows closes it when the program ends, and that ends the browser
    if (!s_job)
    {
        s_job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!s_job || !SetInformationJobObject(s_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
            return;
    }
    if (HANDLE browser = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, pid))
    {
        AssignProcessToJobObject(s_job, browser);
        CloseHandle(browser);
    }
}
