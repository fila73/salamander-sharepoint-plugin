// SPDX-FileCopyrightText: 2026 fila73
// SPDX-License-Identifier: GPL-2.0-or-later

// Plugin help: the plugin picks and opens its own CHM instead of the host's OpenHtmlHelp().
//
// The host looks only in <Salamander>\help\<HELPDIR of salamand.slg>\ (Czech Samandarin uses
// "ENGLISH" there), opens salamand.chm first and shows its own error box when the file is missing.
// Here the language comes from the language module this plugin loaded (lang\czech.slg -> czech,
// anything else -> english) and the first existing file wins:
//   1. <plugin dir>\help\<lang>\sharepoint.chm
//   2. <plugin dir>\help\english\sharepoint.chm
//   3. <Salamander dir>\help\<lang>\sharepoint.chm
//   4. <Salamander dir>\help\english\sharepoint.chm
// The CHM is opened in its own "main" window type, so its Contents pane shows sharepoint.hhc.

#include "precomp.h"
#include "help.h"

namespace
{

const wchar_t* kChmName = L"sharepoint.chm";
const UINT kHH_DISPLAY_TOC = 0x0001;
const UINT kHH_HELP_CONTEXT = 0x000F;

typedef HWND(WINAPI* FHtmlHelpW)(HWND hwndCaller, LPCWSTR pszFile, UINT uCommand, DWORD_PTR dwData);

std::wstring ModuleDir(HMODULE module)
{
    std::vector<wchar_t> buf(32768);
    DWORD len = GetModuleFileNameW(module, buf.data(), (DWORD)buf.size());
    if (len == 0 || len >= buf.size())
        return L"";
    std::wstring path(buf.data(), len);
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : path.substr(0, slash);
}

// "czech" when the loaded language module is czech.slg, otherwise "english"
std::wstring HelpLanguage()
{
    if (HLanguage == NULL || HLanguage == DLLInstance)
        return L"english";
    std::vector<wchar_t> buf(32768);
    DWORD len = GetModuleFileNameW(HLanguage, buf.data(), (DWORD)buf.size());
    if (len == 0 || len >= buf.size())
        return L"english";
    const wchar_t* name = PathFindFileNameW(buf.data());
    return _wcsicmp(name, L"czech.slg") == 0 ? L"czech" : L"english";
}

bool FileExistsW(const std::wstring& path)
{
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

std::string WideToAnsi(const std::wstring& s)
{
    if (s.empty())
        return "";
    int n = WideCharToMultiByte(CP_ACP, 0, s.c_str(), (int)s.size(), NULL, 0, NULL, NULL);
    std::string out(n > 0 ? n : 0, '\0');
    if (n > 0)
        WideCharToMultiByte(CP_ACP, 0, s.c_str(), (int)s.size(), &out[0], n, NULL, NULL);
    return out;
}

FHtmlHelpW GetHtmlHelpW()
{
    static HMODULE hhctrl = NULL;
    static FHtmlHelpW fn = NULL;
    if (fn == NULL)
    {
        if (hhctrl == NULL)
            hhctrl = LoadLibraryW(L"hhctrl.ocx");
        if (hhctrl != NULL)
            fn = (FHtmlHelpW)GetProcAddress(hhctrl, "HtmlHelpW");
    }
    return fn;
}

} // namespace

void OpenPluginHelp(HWND parent, UINT helpID)
{
    std::wstring lang = HelpLanguage();
    std::wstring pluginDir = ModuleDir(DLLInstance);
    std::wstring salDir = ModuleDir(NULL);

    std::vector<std::wstring> candidates;
    if (!pluginDir.empty())
    {
        candidates.push_back(pluginDir + L"\\help\\" + lang + L"\\" + kChmName);
        candidates.push_back(pluginDir + L"\\help\\english\\" + kChmName);
    }
    if (!salDir.empty())
    {
        candidates.push_back(salDir + L"\\help\\" + lang + L"\\" + kChmName);
        candidates.push_back(salDir + L"\\help\\english\\" + kChmName);
    }

    std::wstring chm;
    for (const std::wstring& c : candidates)
    {
        if (FileExistsW(c))
        {
            chm = c;
            break;
        }
    }

    HWND owner = SalamanderGeneral->GetMainWindowHWND();
    if (chm.empty())
    {
        std::string folder = WideToAnsi(pluginDir + L"\\help\\" + lang);
        char msg[2048];
        _snprintf_s(msg, _TRUNCATE, LoadStr(IDS_HELP_NOT_FOUND_FMT), "sharepoint.chm", folder.c_str());
        SalamanderGeneral->SalMessageBox(parent, msg, LoadStr(IDS_PLUGINNAME), MB_OK | MB_ICONEXCLAMATION);
        return;
    }

    FHtmlHelpW htmlHelp = GetHtmlHelpW();
    if (htmlHelp == NULL)
    {
        SalamanderGeneral->SalMessageBox(parent, LoadStr(IDS_HELP_NO_HHCTRL), LoadStr(IDS_PLUGINNAME),
                                         MB_OK | MB_ICONEXCLAMATION);
        return;
    }

    // ">main": the plugin's own window type (own TOC), not the host's $global_ssdefault
    std::wstring target = chm + L">main";
    HWND hh = NULL;
    if (helpID != 0)
        hh = htmlHelp(owner, target.c_str(), kHH_HELP_CONTEXT, (DWORD_PTR)helpID);
    if (hh == NULL)
        hh = htmlHelp(owner, target.c_str(), kHH_DISPLAY_TOC, 0);
}
