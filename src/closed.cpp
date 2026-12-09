// closed.cpp - the Recently Closed tweak: a button at the bottom left of the sidebar (beside the space
// dots) that opens a menu of the tabs you closed last. Picking one opens its address in a new tab; the
// last item opens Dia's history.
//
// Dia keeps closed (and auto-archived) tabs in StorableAutoArchive.json, which it rewrites as tabs close:
// containers[].archivedTabs[] with title, url, archiveDate (seconds since 2001) and variant.webContent
// for web pages. The file is read only when the menu opens. Titles and addresses are never logged: the
// archive holds addresses with sign-in tokens in them.
//
// Dia for Windows has no "reopen this closed tab" an add-on can call (only Ctrl+Shift+T for the last
// one), so a pick opens the address afresh: the page loads again, without its back history.

#include <unknwn.h>
#undef GetCurrentTime
#include <appmodel.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace wdj = winrt::Windows::Data::Json;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;

namespace {

constexpr wchar_t kName[] = L"diatweaksRecentlyClosed";
constexpr size_t kMax = 10;

struct Closed {
    std::wstring title, url;
    double at = 0;
};

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

std::wstring Env(const wchar_t* name) {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(name, buf, MAX_PATH);
    return n && n < MAX_PATH ? std::wstring(buf, n) : L"";
}

// Dia is a packaged app: its files live in the package's LocalCache, which Dia itself sees as
// %LOCALAPPDATA% (redirected). Both are tried, the package path first.
std::vector<std::wstring> ArchivePaths() {
    std::vector<std::wstring> out;
    auto local = Env(L"LOCALAPPDATA");
    if (local.empty()) return out;
    wchar_t pfn[PACKAGE_FAMILY_NAME_MAX_LENGTH + 1];
    UINT32 len = ARRAYSIZE(pfn);
    if (GetCurrentPackageFamilyName(&len, pfn) == ERROR_SUCCESS)
        out.push_back(local + L"\\Packages\\" + pfn + L"\\LocalCache\\Local\\Dia\\StorableAutoArchive.json");
    out.push_back(local + L"\\Dia\\StorableAutoArchive.json");
    return out;
}

bool ReadFileText(const std::wstring& path, std::string& out) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size();
    }
    CloseHandle(f);
    return ok;
}

// The newest closed web pages, one per address. Empty when the file can't be read; `ok` says which.
std::vector<Closed> ReadClosed(bool& ok) {
    ok = false;
    std::vector<Closed> all;
    std::string text;
    for (auto& p : ArchivePaths())
        if (ReadFileText(p, text)) break;
    if (text.empty()) return all;
    wdj::JsonObject root{nullptr};
    if (!wdj::JsonObject::TryParse(winrt::to_hstring(text), root)) return all;  // (mid-write: caller keeps the last list)
    ok = true;
    auto str = [](const wdj::JsonObject& o, const wchar_t* k) {
        return o.HasKey(k) && o.GetNamedValue(k).ValueType() == wdj::JsonValueType::String ? std::wstring(o.GetNamedString(k)) : L"";
    };
    if (!root.HasKey(L"containers")) return all;
    for (auto const& cv : root.GetNamedArray(L"containers")) {
        if (cv.ValueType() != wdj::JsonValueType::Object) continue;
        auto c = cv.GetObject();
        if (!c.HasKey(L"archivedTabs")) continue;
        for (auto const& tv : c.GetNamedArray(L"archivedTabs")) {
            if (tv.ValueType() != wdj::JsonValueType::Object) continue;
            auto t = tv.GetObject();
            if (!t.HasKey(L"variant") || t.GetNamedValue(L"variant").ValueType() != wdj::JsonValueType::Object) continue;
            if (!t.GetNamedObject(L"variant").HasKey(L"webContent")) continue;  // web pages only
            Closed e{str(t, L"title"), str(t, L"url"), t.HasKey(L"archiveDate") ? t.GetNamedNumber(L"archiveDate", 0) : 0};
            if (e.url.empty()) continue;
            if (e.title.empty()) e.title = e.url;
            all.push_back(std::move(e));
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Closed& a, const Closed& b) { return a.at > b.at; });
    std::vector<Closed> out;
    std::set<std::wstring> seen;
    for (auto& e : all)
        if (seen.insert(e.url).second && (out.push_back(std::move(e)), out.size() == kMax)) break;
    return out;
}

thread_local std::vector<Closed> t_last;  // the last list read, kept if a read lands mid-write

void AddItem(const muxc::MenuFlyout& menu, const std::wstring& text, const wchar_t* glyph, std::wstring url) {
    muxc::MenuFlyoutItem item;
    item.Text(text);
    muxc::FontIcon icon;
    icon.Glyph(glyph);
    item.Icon(icon);
    if (!url.empty())
        item.Click([url](auto&&, auto&&) { Ui_OpenInNewTab(url); });
    menu.Items().Append(item);
}

void OpenMenu(const muxc::Button& button) {
    bool ok = false;
    auto list = ReadClosed(ok);
    if (ok) t_last = list;
    else list = t_last;
    Log("recently closed: menu with %zu tabs%s", list.size(), ok ? "" : " (archive unreadable, last list)");
    muxc::MenuFlyout menu;
    if (list.empty()) {
        muxc::MenuFlyoutItem none;
        none.Text(L"Nothing closed recently");
        none.IsEnabled(false);
        menu.Items().Append(none);
    }
    for (auto& e : list) {
        auto title = e.title.size() > 60 ? e.title.substr(0, 59) + L"…" : e.title;
        AddItem(menu, title, L"", e.url);  // (globe)
    }
    menu.Items().Append(muxc::MenuFlyoutSeparator());
    AddItem(menu, L"Open history", L"", L"chrome://history");
    muxc::Primitives::FlyoutShowOptions opts;
    opts.Placement(muxc::Primitives::FlyoutPlacementMode::TopEdgeAlignedLeft);
    menu.ShowAt(button, opts);
}

muxc::Button MakeButton() {
    muxc::Button b;
    b.Name(kName);
    muxc::FontIcon icon;
    icon.Glyph(L"");  // History
    icon.FontSize(14);
    b.Content(icon);
    b.Width(32);
    b.Height(32);
    b.Padding({0, 0, 0, 0});
    b.CornerRadius({6, 6, 6, 6});
    b.BorderThickness({0, 0, 0, 0});
    b.Background(muxm::SolidColorBrush(winrt::Windows::UI::Color{0, 0, 0, 0}));
    b.HorizontalAlignment(mux::HorizontalAlignment::Left);
    b.VerticalAlignment(mux::VerticalAlignment::Bottom);
    muxc::ToolTipService::SetToolTip(b, winrt::box_value(L"Recently closed tabs"));
    mux::Automation::AutomationProperties::SetName(b, L"Recently closed tabs");
    b.Click([](wf::IInspectable const& sender, auto&&) {
        try {
            OpenMenu(sender.as<muxc::Button>());
        } catch (...) {
            Log("recently closed: menu failed");
        }
    });
    return b;
}

muxc::Button Find(const muxc::Grid& g) {
    for (auto const& c : g.Children())
        if (auto b = c.try_as<muxc::Button>(); b && b.Name() == kName) return b;
    return nullptr;
}

// In the row of Dia's space dots (the sidebar's last row), at its left edge, centered on the dots.
void Place(const muxc::Grid& g) {
    auto b = Find(g);
    if (!b) {
        b = MakeButton();
        g.Children().Append(b);
        Log("recently closed: button added");
    }
    mux::FrameworkElement sw{nullptr};
    for (auto const& c : g.Children())
        if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"SpaceSwitcherHost") sw = fe;
    int rows = (int)g.RowDefinitions().Size();
    int row = sw ? muxc::Grid::GetRow(sw) : (std::max)(0, rows - 1);
    if (muxc::Grid::GetRow(b) != row) muxc::Grid::SetRow(b, row);
    if (int cols = (int)g.ColumnDefinitions().Size(); cols > 1 && muxc::Grid::GetColumnSpan(b) != cols) muxc::Grid::SetColumnSpan(b, cols);
    double below = 4;
    if (sw && sw.Visibility() == mux::Visibility::Visible && sw.ActualHeight() > 32) below = (sw.ActualHeight() - 32) / 2;
    auto m = b.Margin();
    if (std::abs(m.Bottom - below) > 0.5 || m.Left != 8) b.Margin({8, 0, 0, below});
}

void RemoveButton(const muxc::Grid& g) {
    auto kids = g.Children();
    for (uint32_t i = kids.Size(); i-- > 0;)
        if (auto b = kids.GetAt(i).try_as<muxc::Button>(); b && b.Name() == kName) kids.RemoveAt(i);
}

thread_local std::vector<winrt::weak_ref<muxc::Grid>> t_pagings;
thread_local unsigned long long t_revision = ~0ull;

}  // namespace

void Closed_Tick() {
    static thread_local int tick = 0;
    if (++tick % 5) return;
    try {
        bool on = Engine_TweakOn(L"recentlyClosed");
        if (auto rev = Engine_TreeRevision(); rev != t_revision) {
            t_revision = rev;
            t_pagings.clear();
            Engine_ForEachNode([](const NodeRef& n) {
                if (n.name == L"SpacePagingRoot")
                    if (auto g = Obj<muxc::Grid>(n.handle)) t_pagings.push_back(winrt::make_weak(g));
            });
        }
        for (auto& ref : t_pagings)
            if (auto g = ref.get(); g && g.IsLoaded()) on ? Place(g) : RemoveButton(g);
    } catch (winrt::hresult_error const& e) {
        Log("recently closed: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("recently closed: tick failed");
    }
}
