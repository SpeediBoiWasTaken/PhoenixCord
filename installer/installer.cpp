#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <gdiplus.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace gp = Gdiplus;

[[noreturn]] void fail(const char* msg) { throw std::runtime_error(msg); }

#include "pe_patch.h"

static const wchar_t kInstallerVersion[] = L"1.1.1";
static const wchar_t kPhoenixCordVersion[] = L"1.1.1";
static const wchar_t kGithubUrl[] = L"https://github.com/SpeediBoiWasTaken/PhoenixCord";
static const wchar_t kBackupSuffix[] = L".phoenixcord.bak";

enum { kResIcon = 1, kResLogo = 101, kResDll = 102 };

enum class State { None, Installed, Outdated };

struct Install {
    fs::path exe;
    std::wstring title, path;
    State state = State::None;
};

struct Rect {
    float x, y, w, h;
    bool contains(float px, float py) const { return px >= x && px < x + w && py >= y && py < y + h; }
};

enum class Hit { None, Refresh, Row, Custom, Install, Reinstall, Uninstall, Github };

static std::vector<uint8_t> g_dll;

static HWND g_wnd;
static float g_scale = 1.0f;
static gp::Bitmap* g_logo;
static std::vector<Install> g_installs;
static int g_selected = -1;
static fs::path g_customExe;
static State g_customState = State::None;
static Hit g_hover = Hit::None;
static int g_hoverRow = -1;
static Hit g_pressed = Hit::None;

static Rect g_refresh, g_custom, g_install, g_reinstall, g_uninstall, g_github;
static std::vector<Rect> g_rows;
static float g_contentHeight = 400;

static std::vector<uint8_t> resource(int id) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    if (!r) return {};
    HGLOBAL h = LoadResource(nullptr, r);
    auto* p = (const uint8_t*)LockResource(h);
    return std::vector<uint8_t>(p, p + SizeofResource(nullptr, r));
}

static std::vector<uint8_t> readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) fail("Could not open Discord.exe for reading.");
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static void writeFile(const fs::path& p, const std::vector<uint8_t>& buf) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) fail("Could not write a file in the Discord folder.");
    f.write((const char*)buf.data(), (std::streamsize)buf.size());
    if (!f) fail("Write failed (disk full?).");
}

static fs::path discordRoot() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return fs::path(buf) / L"Discord";
}

static std::wstring currentPhoenix(const fs::path& root) {
    std::ifstream f(root / L"install-state" / L"phoenix.toml");
    std::string line, ver;
    while (std::getline(f, line)) {
        auto q1 = line.find('"');
        auto q2 = line.rfind('"');
        if (line.rfind("next", 0) == 0 && q1 != std::string::npos && q2 > q1) ver = line.substr(q1 + 1, q2 - q1 - 1);
    }
    return ver.empty() ? std::wstring() : L"phoenix-" + fs::path(ver).wstring();
}

static bool isPatched(const fs::path& exe) {
    try {
        std::ifstream f(exe, std::ios::binary);
        std::vector<uint8_t> b(0x10000);
        f.read((char*)b.data(), (std::streamsize)b.size());
        b.resize((size_t)f.gcount());
        return Pe(b).isPatched();
    } catch (...) {
        return false;
    }
}

static State stateOf(const fs::path& exe) {
    if (exe.empty() || !isPatched(exe)) return State::None;
    std::error_code ec;
    fs::path dll = exe.parent_path() / kDllName;
    if (!fs::exists(dll, ec) || fs::file_size(dll, ec) != g_dll.size()) return State::Outdated;
    try {
        return readFile(dll) == g_dll ? State::Installed : State::Outdated;
    } catch (...) {
        return State::Outdated;
    }
}

static void scanInstalls() {
    bool keepCustom = g_selected == -2;
    fs::path keep = g_selected >= 0 && g_selected < (int)g_installs.size() ? g_installs[g_selected].exe : fs::path();
    g_installs.clear();
    fs::path root = discordRoot();
    std::error_code ec;
    if (!root.empty() && fs::exists(root, ec)) {
        std::wstring current = currentPhoenix(root);
        for (auto& e : fs::directory_iterator(root, ec)) {
            std::wstring name = e.path().filename().wstring();
            if (!e.is_directory() || name.rfind(L"phoenix-", 0) != 0) continue;
            fs::path exe = e.path() / L"Discord.exe";
            if (!fs::exists(exe, ec)) continue;
            Install in{exe, name + (name == current ? L" (current)" : L""), e.path().wstring(), stateOf(exe)};
            g_installs.push_back(in);
        }
        std::sort(g_installs.begin(), g_installs.end(),
                  [](const Install& a, const Install& b) { return a.exe.wstring() > b.exe.wstring(); });
        for (size_t i = 0; i < g_installs.size(); i++)
            if (g_installs[i].title.find(L"(current)") != std::wstring::npos)
                std::rotate(g_installs.begin(), g_installs.begin() + i, g_installs.begin() + i + 1);
    }
    g_selected = g_installs.empty() ? (g_customExe.empty() ? -1 : -2) : 0;
    for (size_t i = 0; i < g_installs.size(); i++)
        if (!keep.empty() && g_installs[i].exe == keep) g_selected = (int)i;
    if (keepCustom) g_selected = -2;
    g_customState = stateOf(g_customExe);
}

static fs::path targetExe() {
    if (g_selected >= 0 && g_selected < (int)g_installs.size()) return g_installs[g_selected].exe;
    if (g_selected == -2) return g_customExe;
    return {};
}

static State targetState() {
    if (g_selected >= 0 && g_selected < (int)g_installs.size()) return g_installs[g_selected].state;
    if (g_selected == -2) return g_customState;
    return State::None;
}

static bool enabled(Hit h) {
    if (targetExe().empty()) return false;
    State st = targetState();
    if (h == Hit::Install) return st != State::Installed;
    if (h == Hit::Reinstall || h == Hit::Uninstall) return st != State::None;
    return true;
}

static std::vector<DWORD> processesIn(const fs::path& dir) {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    std::wstring prefix = dir.wstring();
    PROCESSENTRY32W pe{sizeof(pe)};
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
        if (!h) continue;
        wchar_t path[MAX_PATH * 2];
        DWORD n = MAX_PATH * 2;
        if (QueryFullProcessImageNameW(h, 0, path, &n) && n > prefix.size() &&
            _wcsnicmp(path, prefix.c_str(), prefix.size()) == 0 && (path[prefix.size()] == L'\\'))
            pids.push_back(pe.th32ProcessID);
        CloseHandle(h);
    }
    CloseHandle(snap);
    return pids;
}

static bool closeDiscord(const fs::path& dir) {
    auto pids = processesIn(dir);
    if (pids.empty()) return true;
    int r = MessageBoxW(g_wnd, L"Discord (Phoenix) is running. Close it now and continue?", L"PhoenixCord Installer",
                        MB_YESNO | MB_ICONQUESTION);
    if (r != IDYES) return false;
    for (DWORD pid : pids) {
        HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!h) continue;
        TerminateProcess(h, 0);
        WaitForSingleObject(h, 5000);
        CloseHandle(h);
    }
    Sleep(300);
    if (!processesIn(dir).empty()) fail("Could not close Discord (Phoenix).");
    return true;
}

static void doUninstall(const fs::path& exe) {
    fs::path backup = exe.wstring() + kBackupSuffix;
    if (!fs::exists(backup)) fail("PhoenixCord is not installed here (no backup of Discord.exe found).");
    fs::copy_file(backup, exe, fs::copy_options::overwrite_existing);
    fs::remove(backup);
    std::error_code ec;
    fs::remove(exe.parent_path() / kDllName, ec);
}

static void doUpdate(const fs::path& exe) {
    if (g_dll.empty()) fail("This installer has no phoenixcord.dll inside it.");
    writeFile(exe.parent_path() / kDllName, g_dll);
}

static void doInstall(const fs::path& exe) {
    const auto& dll = g_dll;
    if (dll.empty()) fail("This installer has no phoenixcord.dll inside it.");
    fs::path backup = exe.wstring() + kBackupSuffix;
    auto cur = readFile(exe);
    std::vector<uint8_t> original;
    if (Pe(cur).isPatched()) {
        if (!fs::exists(backup)) fail("Discord.exe is patched but its backup is missing.");
        original = readFile(backup);
    } else {
        fs::copy_file(exe, backup, fs::copy_options::overwrite_existing);
        original = std::move(cur);
    }
    auto patched = patchImage(std::move(original));
    fs::path tmp = exe.wstring() + L".pcord.tmp";
    writeFile(tmp, patched);
    writeFile(exe.parent_path() / kDllName, dll);
    if (!MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ec;
        fs::remove(tmp, ec);
        fail("Could not replace Discord.exe (is it still running?).");
    }
}

static void runAction(Hit action) {
    fs::path exe = targetExe();
    if (exe.empty()) {
        MessageBoxW(g_wnd, L"Select a Discord (Phoenix) install first.", L"PhoenixCord Installer", MB_ICONINFORMATION);
        return;
    }
    try {
        if (!closeDiscord(exe.parent_path())) return;
        const wchar_t* done = L"";
        if (action == Hit::Install && targetState() == State::Installed) {
            return;
        } else if (action == Hit::Install && targetState() == State::Outdated) {
            doUpdate(exe);
            done = L"PhoenixCord was updated. Start Discord to use the new version.";
        } else if (action == Hit::Install) {
            doInstall(exe);
            done = L"PhoenixCord was installed. Start Discord and press Ctrl+Shift+P to open PhoenixCord settings.";
        } else if (action == Hit::Reinstall) {
            if (fs::exists(exe.wstring() + kBackupSuffix)) doUninstall(exe);
            doInstall(exe);
            done = L"PhoenixCord was reinstalled.";
        } else {
            doUninstall(exe);
            done = L"PhoenixCord was uninstalled.";
        }
        scanInstalls();
        InvalidateRect(g_wnd, nullptr, FALSE);
        MessageBoxW(g_wnd, done, L"PhoenixCord Installer", MB_ICONINFORMATION);
    } catch (const std::exception& e) {
        std::wstring msg(e.what(), e.what() + strlen(e.what()));
        MessageBoxW(g_wnd, msg.c_str(), L"PhoenixCord Installer", MB_ICONERROR);
    }
}

static void chooseCustom() {
    wchar_t file[MAX_PATH * 2] = L"Discord.exe";
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = g_wnd;
    ofn.lpstrFilter = L"Discord.exe\0Discord.exe\0Programs (*.exe)\0*.exe\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 2;
    ofn.lpstrTitle = L"Choose Discord (Phoenix)'s Discord.exe";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    g_customExe = file;
    g_selected = -2;
    g_customState = stateOf(g_customExe);
}

static gp::Color rgb(uint32_t c, BYTE a = 255) { return gp::Color(a, (c >> 16) & 0xff, (c >> 8) & 0xff, c & 0xff); }

static void roundRect(gp::GraphicsPath& p, float x, float y, float w, float h, float r) {
    float d = r * 2;
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

struct Fonts {
    gp::FontFamily* bold = nullptr;
    gp::FontFamily* semi = nullptr;
    gp::FontFamily* regular = nullptr;
};
static Fonts g_fonts;
static bool g_boldByStyle = false;

static int faceStyle(gp::FontFamily* fam, int style) {
    return fam == g_fonts.bold && g_boldByStyle ? style | gp::FontStyleBold : style;
}

static gp::FontFamily* family(std::initializer_list<const wchar_t*> names) {
    for (const wchar_t* n : names) {
        auto* f = new gp::FontFamily(n);
        if (f->IsAvailable()) return f;
        delete f;
    }
    return new gp::FontFamily(L"Arial");
}

static void text(gp::Graphics& g, const std::wstring& s, gp::FontFamily* fam, int style, float px, uint32_t color, float x,
                 float y, const gp::StringFormat* fmt = nullptr, float w = 0, float h = 0) {
    gp::Font font(fam, px * g_scale, faceStyle(fam, style), gp::UnitPixel);
    gp::SolidBrush brush(rgb(color));
    if (fmt)
        g.DrawString(s.c_str(), -1, &font, gp::RectF(x * g_scale, y * g_scale, w * g_scale, h * g_scale), fmt, &brush);
    else
        g.DrawString(s.c_str(), -1, &font, gp::PointF(x * g_scale, y * g_scale), &brush);
}

static float textWidth(gp::Graphics& g, const std::wstring& s, gp::FontFamily* fam, int style, float px) {
    gp::Font font(fam, px * g_scale, faceStyle(fam, style), gp::UnitPixel);
    gp::RectF box;
    g.MeasureString(s.c_str(), -1, &font, gp::PointF(0, 0), gp::StringFormat::GenericTypographic(), &box);
    return box.Width / g_scale;
}

static void fillRound(gp::Graphics& g, const Rect& r, float radius, uint32_t color, BYTE alpha = 255) {
    gp::GraphicsPath p;
    roundRect(p, r.x * g_scale, r.y * g_scale, r.w * g_scale, r.h * g_scale, radius * g_scale);
    gp::SolidBrush b(rgb(color, alpha));
    g.FillPath(&b, &p);
}

static const uint32_t kBg = 0x313338, kCard = 0x2b2d31, kCardHover = 0x35373c, kCardSelected = 0x404249,
                      kHeader = 0xf2f3f5, kNormal = 0xdbdee1, kMuted = 0x949ba4, kDivider = 0x3f4147,
                      kBlurple = 0x5865f2, kBlurpleHover = 0x4752c4, kGrey = 0x4e5058, kGreyHover = 0x6d6f78,
                      kRed = 0xda373c, kRedHover = 0xa12828, kGreen = 0x248046, kLink = 0x00a8fc,
                      kYellow = 0xf0b232;

static void button(gp::Graphics& g, const Rect& r, const wchar_t* label, uint32_t fill, uint32_t hover, Hit id,
                   bool on) {
    uint32_t c = on && (g_hover == id || g_pressed == id) ? hover : fill;
    fillRound(g, r, 8, c, on ? 255 : 110);
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    text(g, label, g_fonts.semi, gp::FontStyleRegular, 15, on ? 0xffffff : 0xb5bac1, r.x, r.y, &fmt, r.w, r.h);
}

static void radio(gp::Graphics& g, float x, float y, bool on) {
    float d = 20 * g_scale;
    if (on) {
        gp::SolidBrush ring(rgb(kBlurple));
        g.FillEllipse(&ring, x * g_scale, y * g_scale, d, d);
        gp::SolidBrush dot(rgb(0xffffff));
        float i = 6 * g_scale;
        g.FillEllipse(&dot, x * g_scale + i, y * g_scale + i, d - 2 * i, d - 2 * i);
    } else {
        gp::Pen pen(rgb(0xb5bac1), 2 * g_scale);
        g.DrawEllipse(&pen, x * g_scale + g_scale, y * g_scale + g_scale, d - 2 * g_scale, d - 2 * g_scale);
    }
}

static void badge(gp::Graphics& g, float right, float cy, const wchar_t* label, uint32_t color) {
    float w = textWidth(g, label, g_fonts.bold, gp::FontStyleRegular, 12) + 16;
    Rect r{right - w, cy - 10, w, 20};
    fillRound(g, r, 10, color);
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    text(g, label, g_fonts.bold, gp::FontStyleRegular, 12, 0xffffff, r.x, r.y, &fmt, r.w, r.h);
}

static void card(gp::Graphics& g, const Rect& r, bool selected, bool hover, const std::wstring& title,
                 const std::wstring& sub, State st) {
    fillRound(g, r, 8, selected ? kCardSelected : hover ? kCardHover : kCard);
    radio(g, r.x + 16, r.y + r.h / 2 - 10, selected);
    float right = r.x + r.w - 16;
    if (st == State::Installed) badge(g, right, r.y + r.h / 2, L"Installed", kGreen);
    if (st == State::Outdated) badge(g, right, r.y + r.h / 2, L"Update available", 0xc27c0e);
    float tw = r.w - 52 - (st == State::None ? 16 : 140);
    gp::StringFormat fmt;
    fmt.SetTrimming(gp::StringTrimmingEllipsisPath);
    fmt.SetFormatFlags(gp::StringFormatFlagsNoWrap);
    text(g, title, g_fonts.semi, gp::FontStyleRegular, 15, kHeader, r.x + 48, r.y + 9, &fmt, tw, 22);
    text(g, sub, g_fonts.regular, gp::FontStyleRegular, 13, kMuted, r.x + 48, r.y + 31, &fmt, tw, 20);
}

static const float kW = 627, kPad = 24;

static void layout() {
    g_refresh = {kW - kPad - 84, 110, 84, 32};
    g_rows.clear();
    float y = 170;
    if (g_installs.empty()) y += 32;
    for (size_t i = 0; i < g_installs.size(); i++) {
        g_rows.push_back({kPad, y, kW - 2 * kPad, 60});
        y += 68;
    }
    g_custom = {kPad, y, kW - 2 * kPad, 60};
    y += 60 + 24;
    float bw = (kW - 2 * kPad - 24) / 3;
    g_install = {kPad, y, bw, 44};
    g_reinstall = {kPad + bw + 12, y, bw, 44};
    g_uninstall = {kPad + 2 * (bw + 12), y, bw, 44};
    g_github = {kPad, y + 44 + 46, 50, 20};
    g_contentHeight = g_github.y + g_github.h + 20;
}

static void paint(HDC hdc, const RECT& rc) {
    int w = rc.right - rc.left, h = rc.bottom - rc.top;
    gp::Bitmap back(w, h, PixelFormat32bppPARGB);
    gp::Graphics g(&back);
    g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
    g.SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
    g.Clear(rgb(kBg));

    if (g_logo) g.DrawImage(g_logo, kPad * g_scale, 24 * g_scale, 60 * g_scale, 60 * g_scale);
    text(g, L"PhoenixCord Installer", g_fonts.bold, gp::FontStyleRegular, 26, kHeader, 98, 26);
    text(g, std::wstring(L"Installer v") + kInstallerVersion + L" | Latest PhoenixCord: v" + kPhoenixCordVersion,
         g_fonts.regular, gp::FontStyleRegular, 14, kMuted, 100, 60);

    text(g, L"Select a Discord (Phoenix) Install", g_fonts.bold, gp::FontStyleRegular, 18, kHeader, kPad - 1, 113);
    button(g, g_refresh, L"Refresh", kGrey, kGreyHover, Hit::Refresh, true);

    gp::Pen line(rgb(kDivider), 1 * g_scale);
    g.DrawLine(&line, kPad * g_scale, 154 * g_scale, (kW - kPad) * g_scale, 154 * g_scale);

    if (g_installs.empty())
        text(g, L"No Discord (Phoenix) installs found. You need to install Discord (Phoenix).", g_fonts.regular,
             gp::FontStyleRegular, 14, kNormal, kPad, 168);
    for (size_t i = 0; i < g_rows.size(); i++)
        card(g, g_rows[i], g_selected == (int)i, g_hover == Hit::Row && g_hoverRow == (int)i, g_installs[i].title,
             g_installs[i].path, g_installs[i].state);
    card(g, g_custom, g_selected == -2, g_hover == Hit::Custom, L"Choose a different location for Discord (Phoenix)",
         g_customExe.empty() ? L"Browse for Discord.exe" : g_customExe.wstring(), g_customState);

    State st = targetState();
    const wchar_t* installLabel = st == State::Installed ? L"Installed" : st == State::Outdated ? L"Update" : L"Install";
    bool onInstall = enabled(Hit::Install);
    button(g, g_install, installLabel, st == State::Installed ? kGreen : kBlurple,
           st == State::Installed ? kGreen : kBlurpleHover, Hit::Install, onInstall);
    button(g, g_reinstall, L"Reinstall", kGrey, kGreyHover, Hit::Reinstall, enabled(Hit::Reinstall));
    button(g, g_uninstall, L"Uninstall", kRed, kRedHover, Hit::Uninstall, enabled(Hit::Uninstall));

    std::wstring status;
    uint32_t statusColor = kMuted;
    if (targetExe().empty()) status = L"Select a Discord (Phoenix) install to continue.";
    else if (st == State::Installed)
        status = std::wstring(L"PhoenixCord v") + kPhoenixCordVersion + L" is already installed here.", statusColor = 0x23a55a;
    else if (st == State::Outdated)
        status = L"A different PhoenixCord build is installed here. Click Update to replace it.", statusColor = kYellow;
    else status = L"PhoenixCord is not installed here yet.";
    text(g, status, g_fonts.regular, gp::FontStyleRegular, 13, statusColor, kPad, g_install.y + 44 + 12);

    text(g, L"Github", g_fonts.semi, g_hover == Hit::Github ? gp::FontStyleUnderline : gp::FontStyleRegular, 14,
         kLink, g_github.x, g_github.y);

    gp::Graphics out(hdc);
    out.DrawImage(&back, 0, 0);
}

static Hit hitTest(float x, float y, int* row) {
    x /= g_scale;
    y /= g_scale;
    if (g_refresh.contains(x, y)) return Hit::Refresh;
    for (size_t i = 0; i < g_rows.size(); i++)
        if (g_rows[i].contains(x, y)) {
            *row = (int)i;
            return Hit::Row;
        }
    if (g_custom.contains(x, y)) return Hit::Custom;
    if (g_install.contains(x, y)) return enabled(Hit::Install) ? Hit::Install : Hit::None;
    if (g_reinstall.contains(x, y)) return enabled(Hit::Reinstall) ? Hit::Reinstall : Hit::None;
    if (g_uninstall.contains(x, y)) return enabled(Hit::Uninstall) ? Hit::Uninstall : Hit::None;
    if (g_github.contains(x, y)) return Hit::Github;
    return Hit::None;
}

static void fitWindow() {
    layout();
    RECT r{0, 0, (LONG)(kW * g_scale), (LONG)(g_contentHeight * g_scale)};
    UINT dpi = GetDpiForWindow(g_wnd);
    AdjustWindowRectExForDpi(&r, GetWindowLongW(g_wnd, GWL_STYLE), FALSE, 0, dpi);
    SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(g_wnd, nullptr, FALSE);
}

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        paint(hdc, rc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_MOUSEMOVE: {
        int row = -1;
        Hit h = hitTest((float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp), &row);
        if (h != g_hover || row != g_hoverRow) {
            g_hover = h;
            g_hoverRow = row;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hover = Hit::None;
        g_hoverRow = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, g_hover == Hit::None ? IDC_ARROW : IDC_HAND));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN: {
        int row = -1;
        g_pressed = hitTest((float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp), &row);
        SetCapture(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP: {
        ReleaseCapture();
        int row = -1;
        Hit h = hitTest((float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp), &row);
        Hit pressed = g_pressed;
        g_pressed = Hit::None;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (h != pressed) return 0;
        switch (h) {
        case Hit::Refresh:
            scanInstalls();
            fitWindow();
            break;
        case Hit::Row:
            g_selected = row;
            break;
        case Hit::Custom:
            chooseCustom();
            fitWindow();
            break;
        case Hit::Install:
        case Hit::Reinstall:
        case Hit::Uninstall:
            if (!targetExe().empty()) runAction(h);
            fitWindow();
            break;
        case Hit::Github:
            ShellExecuteW(hwnd, L"open", kGithubUrl, nullptr, nullptr, SW_SHOWNORMAL);
            break;
        default:
            break;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DPICHANGED: {
        g_scale = HIWORD(wp) / 96.0f;
        auto* r = (RECT*)lp;
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
        fitWindow();
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static gp::Bitmap* loadLogo() {
    auto png = resource(kResLogo);
    if (png.empty()) return nullptr;
    IStream* s = SHCreateMemStream(png.data(), (UINT)png.size());
    if (!s) return nullptr;
    auto* src = gp::Bitmap::FromStream(s);
    s->Release();
    if (!src || src->GetLastStatus() != gp::Ok) return nullptr;
    auto* copy = src->Clone(0, 0, src->GetWidth(), src->GetHeight(), PixelFormat32bppPARGB);
    delete src;
    return copy;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    gp::GdiplusStartupInput gsi;
    ULONG_PTR token;
    gp::GdiplusStartup(&token, &gsi, nullptr);
    g_fonts.bold = family({L"gg sans Bold", L"Segoe UI"});
    {
        wchar_t name[LF_FACESIZE] = {};
        g_fonts.bold->GetFamilyName(name);
        g_boldByStyle = wcscmp(name, L"gg sans Bold") != 0;
    }
    g_fonts.semi = family({L"gg sans Semibold", L"Segoe UI Semibold", L"Segoe UI"});
    g_fonts.regular = family({L"gg sans", L"Segoe UI", L"Arial"});
    g_logo = loadLogo();
    g_dll = resource(kResDll);

    HICON icon = LoadIconW(inst, MAKEINTRESOURCEW(kResIcon));
    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hIcon = icon;
    wc.hIconSm = icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PhoenixCordInstaller";
    RegisterClassExW(&wc);

    scanInstalls();
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"PhoenixCord Installer",
                            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT, 640,
                            480, nullptr, nullptr, inst, nullptr);
    g_scale = GetDpiForWindow(g_wnd) / 96.0f;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(g_wnd, 20, &dark, sizeof(dark));
    COLORREF caption = RGB(0x1e, 0x1f, 0x22);
    DwmSetWindowAttribute(g_wnd, 35, &caption, sizeof(caption));
    fitWindow();

    RECT wr;
    GetWindowRect(g_wnd, &wr);
    HMONITOR mon = MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    SetWindowPos(g_wnd, nullptr, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - ww) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - wh) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(g_wnd, show);
    UpdateWindow(g_wnd);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    delete g_logo;
    gp::GdiplusShutdown(token);
    return 0;
}
