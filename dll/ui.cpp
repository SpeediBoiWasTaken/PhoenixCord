#include "core.h"

#include <commctrl.h>

#include <map>
#include <thread>
#include "plugins/message_logger.h"

namespace pc {
namespace {
HWND g_wnd = nullptr, g_list = nullptr;
HFONT g_font = nullptr, g_bold = nullptr, g_title = nullptr;
std::vector<HWND> g_panel;
HWND g_logView = nullptr;

enum : int {
    ID_LIST = 100,
    ID_ENABLE = 101,
    ID_LOG_REFRESH = 102,
    ID_LOG_CLEAR_SEL = 103,
    ID_LOG_CLEAR_ALL = 104,
    ID_OPT_BASE = 1000,
    ID_HOTKEY = 1,
};
constexpr int kLeftW = 210, kPad = 16;

std::wstring W(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string U(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring textOf(HWND h) {
    std::wstring w(GetWindowTextLengthW(h), 0);
    GetWindowTextW(h, w.data(), (int)w.size() + 1);
    return w;
}

HWND add(const wchar_t* cls, const std::wstring& text, DWORD style, int x, int y, int w, int h, int id = 0,
         HFONT font = nullptr) {
    HWND c = CreateWindowExW(0, cls, text.c_str(), WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_wnd,
                             (HMENU)(intptr_t)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)(font ? font : g_font), TRUE);
    g_panel.push_back(c);
    return c;
}

void clearPanel() {
    for (HWND h : g_panel) DestroyWindow(h);
    g_panel.clear();
    g_logView = nullptr;
}

int panelWidth() {
    RECT r;
    GetClientRect(g_wnd, &r);
    return r.right - kLeftW - kPad * 2;
}

Plugin* selectedPlugin() {
    int i = (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0);
    return (i >= 0 && i < (int)plugins().size()) ? plugins()[i] : nullptr;
}

void showPlugin(Plugin* p) {
    clearPanel();
    const int x = kLeftW + kPad, w = panelWidth();
    int y = kPad;
    add(L"STATIC", W(p->name()), 0, x, y, w, 30, 0, g_title);
    y += 34;
    add(L"STATIC", W(p->description()), 0, x, y, w, 20);
    y += 22;
    if (*p->authors()) {
        add(L"STATIC", L"Authors: " + W(p->authors()), 0, x, y, w, 20);
        y += 22;
    }
    y += 8;
    HWND en = add(L"BUTTON", L"Enabled", BS_AUTOCHECKBOX, x, y, w, 22, ID_ENABLE, g_bold);
    SendMessageW(en, BM_SETCHECK, p->running ? BST_CHECKED : BST_UNCHECKED, 0);
    y += 34;

    auto opts = p->options();
    if (!opts.empty()) {
        add(L"STATIC", L"SETTINGS", 0, x, y, w, 18, 0, g_bold);
        y += 24;
    }
    for (size_t i = 0; i < opts.size(); i++) {
        auto& o = opts[i];
        const int id = ID_OPT_BASE + (int)i;
        std::wstring desc = W(o.description) + (o.restartNeeded ? L"  (restart Discord to apply)" : L"");
        json v = p->opt(o.key);
        switch (o.type) {
        case OptionType::Boolean: {
            HWND c = add(L"BUTTON", desc, BS_AUTOCHECKBOX | BS_MULTILINE, x, y, w, 22, id);
            SendMessageW(c, BM_SETCHECK, v.get<bool>() ? BST_CHECKED : BST_UNCHECKED, 0);
            y += 28;
            break;
        }
        case OptionType::String: {
            add(L"STATIC", desc, 0, x, y, w, 18);
            y += 20;
            int h = o.multiline ? 48 : 24;
            DWORD st = WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL | (o.multiline ? ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL : 0);
            add(L"EDIT", W(v.get<std::string>()), st, x, y, w, h, id);
            y += h + 10;
            break;
        }
        case OptionType::Select: {
            add(L"STATIC", desc, 0, x, y, w, 18);
            y += 20;
            HWND c = add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, x, y, 220, 200, id);
            for (size_t k = 0; k < o.choices.size(); k++) {
                SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)W(o.choices[k].label).c_str());
                if (o.choices[k].value == v.get<std::string>()) SendMessageW(c, CB_SETCURSEL, k, 0);
            }
            y += 34;
            break;
        }
        }
    }
    if (!gatewayHookInstalled())
        add(L"STATIC",
            L"Note: this Phoenix build isn't hooked yet, so plugins that need Discord's events are inactive.",
            0, x, y + 6, w, 36);
}

std::wstring fmtStatus(const ml::Entry& e) {
    std::wstring s;
    if (e.deleted) s += L"deleted ";
    if (!e.edits.empty()) s += L"edited x" + std::to_wstring(e.edits.size()) + L" ";
    if (!e.deletedAttachments.empty()) s += L"attachments removed";
    return s;
}

void fillLog() {
    if (!g_logView) return;
    ListView_DeleteAllItems(g_logView);
    auto hist = ml::history();
    int row = 0;
    for (auto it = hist.rbegin(); it != hist.rend(); ++it, ++row) {
        auto& e = *it;
        std::wstring content = W(e.content);
        for (auto ed = e.edits.rbegin(); ed != e.edits.rend(); ++ed) content += L"   ← " + W(ed->content);
        for (auto& a : e.deletedAttachments) content += L"   [attachment] " + W(a);
        std::wstring cols[] = {W(e.timestamp.substr(0, 19)), W(e.authorName), W(e.channelId), fmtStatus(e), content};
        LVITEMW li{LVIF_TEXT | LVIF_PARAM};
        li.iItem = row;
        li.pszText = cols[0].data();
        li.lParam = (LPARAM) new std::string(e.id);
        ListView_InsertItem(g_logView, &li);
        for (int c = 1; c < 5; c++) ListView_SetItemText(g_logView, row, c, cols[c].data());
    }
}

void showLog() {
    clearPanel();
    const int x = kLeftW + kPad, w = panelWidth();
    RECT r;
    GetClientRect(g_wnd, &r);
    add(L"STATIC", L"Message Log", 0, x, kPad, w, 30, 0, g_title);
    add(L"STATIC", L"Deleted and edited messages recorded by MessageLogger this session.", 0, x, kPad + 34, w, 20);
    add(L"BUTTON", L"Refresh", BS_PUSHBUTTON, x, kPad + 62, 90, 28, ID_LOG_REFRESH);
    add(L"BUTTON", L"Clear selected", BS_PUSHBUTTON, x + 100, kPad + 62, 120, 28, ID_LOG_CLEAR_SEL);
    add(L"BUTTON", L"Clear all", BS_PUSHBUTTON, x + 230, kPad + 62, 90, 28, ID_LOG_CLEAR_ALL);
    int top = kPad + 100;
    g_logView = add(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SHOWSELALWAYS | WS_BORDER, x, top, w, r.bottom - top - kPad);
    ListView_SetExtendedListViewStyle(g_logView, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
    const wchar_t* names[] = {L"Time", L"Author", L"Channel", L"Status", L"Content"};
    int widths[] = {140, 120, 150, 150, 600};
    for (int c = 0; c < 5; c++) {
        LVCOLUMNW col{LVCF_TEXT | LVCF_WIDTH};
        col.pszText = (wchar_t*)names[c];
        col.cx = widths[c];
        ListView_InsertColumn(g_logView, c, &col);
    }
    fillLog();
}

void onSelect() {
    int i = (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0);
    if (i < 0) return;
    if (i < (int)plugins().size()) showPlugin(plugins()[i]);
    else showLog();
}

void refreshListLabels() {
    int sel = (int)SendMessageW(g_list, LB_GETCURSEL, 0, 0);
    SendMessageW(g_list, LB_RESETCONTENT, 0, 0);
    for (auto* p : plugins())
        SendMessageW(g_list, LB_ADDSTRING, 0, (LPARAM)((p->running ? L"●  " : L"○  ") + W(p->name())).c_str());
    SendMessageW(g_list, LB_ADDSTRING, 0, (LPARAM)L"\U0001F4DC  Message Log");
    SendMessageW(g_list, LB_SETCURSEL, sel < 0 ? 0 : sel, 0);
}

void onOption(Plugin* p, int idx, int code, HWND ctl) {
    auto opts = p->options();
    if (idx < 0 || idx >= (int)opts.size()) return;
    auto& o = opts[idx];
    if (o.type == OptionType::Boolean && code == BN_CLICKED)
        settings::set(p->name(), o.key, SendMessageW(ctl, BM_GETCHECK, 0, 0) == BST_CHECKED);
    else if (o.type == OptionType::String && code == EN_KILLFOCUS)
        settings::set(p->name(), o.key, U(textOf(ctl)));
    else if (o.type == OptionType::Select && code == CBN_SELCHANGE) {
        int k = (int)SendMessageW(ctl, CB_GETCURSEL, 0, 0);
        if (k >= 0 && k < (int)o.choices.size()) settings::set(p->name(), o.key, o.choices[k].value);
    }
}

LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_HOTKEY:
        if (wp == ID_HOTKEY) openSettings();
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == ID_LIST && code == LBN_SELCHANGE) onSelect();
        else if (id == ID_ENABLE && code == BN_CLICKED) {
            if (Plugin* p = selectedPlugin()) {
                setPluginEnabled(p, SendMessageW((HWND)lp, BM_GETCHECK, 0, 0) == BST_CHECKED);
                refreshListLabels();
            }
        } else if (id >= ID_OPT_BASE) {
            if (Plugin* p = selectedPlugin()) onOption(p, id - ID_OPT_BASE, code, (HWND)lp);
        } else if (id == ID_LOG_REFRESH) fillLog();
        else if (id == ID_LOG_CLEAR_ALL) { ml::clearHistory(""); fillLog(); }
        else if (id == ID_LOG_CLEAR_SEL && g_logView) {
            for (int i = -1; (i = ListView_GetNextItem(g_logView, i, LVNI_SELECTED)) != -1;) {
                LVITEMW li{LVIF_PARAM};
                li.iItem = i;
                ListView_GetItem(g_logView, &li);
                ml::clearHistory(*(std::string*)li.lParam);
            }
            fillLog();
        }
        return 0;
    }
    case WM_NOTIFY: {
        auto nm = (NMHDR*)lp;
        if (nm->hwndFrom == g_logView && nm->code == LVN_DELETEITEM)
            delete (std::string*)((NMLISTVIEW*)lp)->lParam;
        return 0;
    }
    case WM_SIZE:
        if (g_list) MoveWindow(g_list, 0, 0, kLeftW, HIWORD(lp), TRUE);
        onSelect();
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_CLOSE:
        ShowWindow(h, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

void uiThread() {
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    g_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_bold = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_title = CreateFontW(-22, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"PhoenixCordSettings";
    RegisterClassW(&wc);

    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"PhoenixCord", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                            980, 640, nullptr, nullptr, wc.hInstance, nullptr);
    g_list = CreateWindowExW(0, L"LISTBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
                             0, 0, kLeftW, 600, g_wnd, (HMENU)ID_LIST, wc.hInstance, nullptr);
    SendMessageW(g_list, WM_SETFONT, (WPARAM)g_bold, TRUE);
    SendMessageW(g_list, LB_SETITEMHEIGHT, 0, 30);
    refreshListLabels();
    onSelect();

    if (!RegisterHotKey(g_wnd, ID_HOTKEY, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, 'P'))
        logf("ui: Ctrl+Shift+P is taken by another app");

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(g_wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}
}

void startUi() { std::thread(uiThread).detach(); }

void openSettings() {
    if (!g_wnd) return;
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    ShowWindow(g_wnd, SW_SHOW);
    ShowWindow(g_wnd, SW_RESTORE);
    SetForegroundWindow(g_wnd);
    refreshListLabels();
}
}
