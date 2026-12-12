// hibernate.cpp - two tweaks about tabs you've stopped using:
//
//   * Hibernate idle tabs (tabHibernation): a tab you haven't been on for the chosen time fades in the
//     sidebar (its row's composition visual, so it multiplies with whatever Opacity Dia or other tweaks
//     give it, and turning the tweak off leaves nothing behind). Being on the tab again brings it back.
//     The active tab, pinned tabs (and favorites, above Dia's TabSeparatorRow), tabs playing sound and
//     tabs in a split are never faded.
//   * Close old tabs on startup (staleTabs): when Dia opens, loose tabs (below the separator, not in a
//     group or folder) you haven't been on for the chosen number of hours are closed with their own close
//     button, so they land in Dia's closed-tab archive (Recently Closed, Ctrl+Shift+T) as usual. A note at
//     the bottom left says how many were closed.
//
// Dia keeps its tabs in encrypted files, so when a tab was last used isn't something an add-on can read.
// This file keeps its own record instead: tab-ages.txt next to tweaks.conf, with a hash of each tab's title
// (never the title itself) and when you were last on it. A tab this record doesn't know yet (right after
// installing, or after its title changed in the background) counts as used when first seen, so nothing
// is ever closed on a guess.

#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Provider.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxcp = winrt::Microsoft::UI::Xaml::Controls::Primitives;
namespace muxh = winrt::Microsoft::UI::Xaml::Hosting;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;

namespace {

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

void Walk(const mux::DependencyObject& d, const std::function<bool(const mux::DependencyObject&)>& fn) {
    if (!d || !fn(d)) return;
    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
    for (int i = 0; i < n; i++) Walk(muxm::VisualTreeHelper::GetChild(d, i), fn);
}

int Choice(const wchar_t* key, int fallback) {
    std::wstring v = Engine_TweakValue(key);
    if (v.empty()) return fallback;
    try {
        return std::stoi(v);
    } catch (...) {
        return fallback;
    }
}

long long WallNow() { return (long long)std::time(nullptr); }

// ---------------------------------------------------------------- the record of when tabs were last used

// The title without a leading notification count ("(3) Inbox"), lower case, hashed (FNV-1a).
unsigned long long TitleKey(std::wstring t) {
    if (t.size() > 3 && t[0] == L'(') {
        size_t close = t.find(L") ");
        if (close != std::wstring::npos && close < 8) t = t.substr(close + 2);
    }
    unsigned long long h = 1469598103934665603ull;
    for (wchar_t c : t) {
        h ^= (unsigned long long)towlower(c);
        h *= 1099511628211ull;
    }
    return h;
}

struct Ages {
    std::mutex m;
    std::map<unsigned long long, long long> used;  // title key -> when last used (seconds since 1970)
    bool loaded = false, dirty = false;
    ULONGLONG savedAt = 0;
};
Ages g_ages;

std::wstring AgesPath() { return Engine_Dir() + L"\\tab-ages.txt"; }

void LoadAges() {  // (with g_ages.m held)
    if (g_ages.loaded) return;
    g_ages.loaded = true;
    std::ifstream f(AgesPath());
    unsigned long long k;
    long long t;
    while (f >> std::hex >> k >> std::dec >> t) g_ages.used[k] = t;
    Log("hibernate: %zu tab ages read", g_ages.used.size());
}

void SaveAges(bool force) {
    std::lock_guard<std::mutex> lock(g_ages.m);
    ULONGLONG now = GetTickCount64();
    if (!g_ages.dirty || (!force && now - g_ages.savedAt < 30000)) return;
    long long cutoff = WallNow() - 30ll * 24 * 3600;  // a month without the tab: forgotten
    std::erase_if(g_ages.used, [&](auto& e) { return e.second < cutoff; });
    std::wstring path = AgesPath(), tmp = path + L".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        for (auto& [k, t] : g_ages.used) f << std::hex << k << ' ' << std::dec << t << '\n';
        if (!f) return Log("hibernate: couldn't write tab ages");
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return Log("hibernate: couldn't save tab ages");
    g_ages.dirty = false;
    g_ages.savedAt = now;
}

// When this tab was last used, or -1 if the record doesn't know it.
long long LastUsed(unsigned long long key) {
    std::lock_guard<std::mutex> lock(g_ages.m);
    LoadAges();
    auto it = g_ages.used.find(key);
    return it == g_ages.used.end() ? -1 : it->second;
}

void MarkUsed(unsigned long long key, long long at) {
    std::lock_guard<std::mutex> lock(g_ages.m);
    LoadAges();
    auto& v = g_ages.used[key];
    if (at > v) v = at, g_ages.dirty = true;
}

// ---------------------------------------------------------------- Dia's tab rows

// Dia's tab row: a UserControl whose grid has five columns (1 favicon, 2 speaker, 3 title, 4 close).
struct RowInfo {
    muxc::UserControl uc{nullptr};
    muxc::Button close{nullptr};
    std::wstring title;
    bool active = false, audible = false, pinned = false, grouped = false, split = false;
};

bool ReadRow(const muxc::UserControl& uc, RowInfo& r) {
    auto g = uc.Content().try_as<muxc::Grid>();
    if (!g || g.ColumnDefinitions().Size() != 5) return false;
    r.uc = uc;
    if (auto b = uc.Background().try_as<muxm::SolidColorBrush>()) r.active = b.Color().A == 255;  // the selected tab
    int favicons = 0;
    for (auto const& c : g.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        int col = muxc::Grid::GetColumn(fe);
        if (col == 1) {
            Walk(fe, [&](const mux::DependencyObject& d) {
                auto u = d.try_as<mux::UIElement>();
                if (u && u.Visibility() == mux::Visibility::Collapsed) return false;
                if (auto img = d.try_as<muxc::Image>(); img && img.Source()) favicons++;
                return true;
            });
        } else if (col == 2) {
            if (auto b = fe.try_as<muxc::Button>()) r.audible = b.Visibility() == mux::Visibility::Visible;
        } else if (col == 3 && r.title.empty()) {
            Walk(fe, [&](const mux::DependencyObject& d) {
                if (auto tb = d.try_as<muxc::TextBlock>(); tb && !tb.Text().empty()) return r.title = tb.Text(), false;
                return true;
            });
        } else if (col == 4 && !r.close) {
            r.close = fe.try_as<muxc::Button>();
            if (!r.close)
                Walk(fe, [&](const mux::DependencyObject& d) {
                    if (r.close) return false;
                    return !(r.close = d.try_as<muxc::Button>());
                });
        }
    }
    r.split = favicons > 1;  // a split shows one row with each side's icon
    return true;
}

// Every tab row of each sidebar tab list on this thread, with where it sits: above the separator
// (pinned, favorites), or below it, loose or inside a group / folder (another RowsPanel between the row
// and the list).
std::vector<RowInfo> ScanRows() {
    std::vector<RowInfo> out;
    std::vector<InstanceHandle> seps;
    Engine_ForEachNode([&](const NodeRef& n) {
        if (n.name == L"TabSeparatorRow") seps.push_back(n.handle);
    });
    for (auto h : seps) {
        auto sep = Obj<mux::FrameworkElement>(h);
        auto list = sep ? muxm::VisualTreeHelper::GetParent(sep).try_as<muxc::Panel>() : nullptr;
        if (!list || list.ActualHeight() <= 0) continue;
        bool below = false;
        for (auto const& child : list.Children()) {
            if (child == sep) {
                below = true;
                continue;
            }
            Walk(child, [&](const mux::DependencyObject& d) {
                auto uc = d.try_as<muxc::UserControl>();
                if (!uc) return true;
                RowInfo r;
                if (!ReadRow(uc, r)) return true;
                r.pinned = !below;
                for (auto p = muxm::VisualTreeHelper::GetParent(uc); p && p != list; p = muxm::VisualTreeHelper::GetParent(p))
                    if (auto pe = p.try_as<mux::FrameworkElement>(); pe && pe.Name() == L"RowsPanel") r.grouped = true;
                out.push_back(std::move(r));
                return false;
            });
        }
    }
    return out;
}

// ---------------------------------------------------------------- hibernation (the fade)

struct Tracked {
    winrt::weak_ref<muxc::UserControl> row;
    ULONGLONG lastActive = 0;  // GetTickCount64 when last the active tab, its title changed, or first seen
    float applied = -1.0f;     // the opacity last set on its visual (-1: unknown, set it whatever it is)
    std::wstring title;        // its title when last seen
};
thread_local std::vector<Tracked> t_tracked;
thread_local ULONGLONG t_lastScan = 0;

void FadeTo(Tracked& t, const mux::UIElement& el, float to) {
    if (std::abs(t.applied - to) < 0.001f) return;
    t.applied = to;
    try {
        auto v = muxh::ElementCompositionPreview::GetElementVisual(el);
        auto c = v.Compositor();
        auto a = c.CreateScalarKeyFrameAnimation();
        a.InsertKeyFrame(1.0f, to, c.CreateCubicBezierEasingFunction({0.25f, 0.1f}, {0.25f, 1.0f}));
        a.Duration(std::chrono::milliseconds(to < 1.0f ? 600 : 150));
        v.StartAnimation(L"Opacity", a);
    } catch (...) {
    }
}

double Uptime();

Tracked& TrackedFor(const muxc::UserControl& uc, const RowInfo& r, ULONGLONG now) {
    for (auto& t : t_tracked)
        if (auto u = t.row.get(); u && u == uc) return t;
    Tracked t{winrt::make_weak(uc), now};
    t.title = r.title;
    // Seen for the first time. A tab Dia restored as it opened is as idle as the record says (left alone
    // before Dia restarted); any other is new (just opened, or a row Dia made again for a tab, which
    // can carry the title of a tab closed long ago): used now.
    long long used = Uptime() < 180 ? LastUsed(TitleKey(r.title)) : -1;
    if (used > 0) {
        long long ago = (std::max)(0ll, WallNow() - used);
        ULONGLONG agoMs = (ULONGLONG)(std::min)(ago, 365ll * 24 * 3600) * 1000;
        t.lastActive = agoMs < now ? now - agoMs : 1;
    } else {
        MarkUsed(TitleKey(r.title), WallNow());
    }
    t_tracked.push_back(t);
    return t_tracked.back();
}

void UnfadeAll() {
    for (auto& t : t_tracked)
        if (auto u = t.row.get()) FadeTo(t, u, 1.0f);
    t_tracked.clear();
}

// ---------------------------------------------------------------- closing old tabs on startup

struct Cleanup {
    int phase = 0;  // 0 waiting for Dia's tabs to settle, 1 closing, 2 done
    ULONGLONG firstRows = 0, stableSince = 0, startedAt = 0;
    size_t lastCount = 0;
    int closed = 0;
    std::vector<winrt::weak_ref<muxc::UserControl>> queue;
};
thread_local Cleanup t_cleanup;

// How long Dia's process has been running, in seconds.
double Uptime() {
    FILETIME created, exited, kernel, user, now;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return 1e9;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER c{created.dwLowDateTime, created.dwHighDateTime}, n{now.dwLowDateTime, now.dwHighDateTime};
    return (double)(n.QuadPart - c.QuadPart) / 1e7;
}

bool PressClose(const muxc::Button& b) {
    if (!b) return false;
    mux::UIElement hidden{nullptr};  // Dia keeps a tab's ✕ collapsed until hover: shown (invisibly) for one pass
    for (mux::DependencyObject d = b; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Visibility() == mux::Visibility::Collapsed) {
            hidden = fe;
            break;
        }
    double op = hidden ? hidden.Opacity() : 1;
    bool ok = false;
    try {
        if (hidden) hidden.Opacity(0), hidden.Visibility(mux::Visibility::Visible), hidden.UpdateLayout();
        winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
        ok = true;
    } catch (winrt::hresult_error const& e) {
        Log("staleTabs: close 0x%08lx", (unsigned long)e.code());
    }
    if (hidden) hidden.Visibility(mux::Visibility::Collapsed), hidden.Opacity(op);
    return ok;
}

// The note at the bottom left of the window: "Closed N old tabs", for a few seconds (a click hides it).
void ShowNote(const mux::XamlRoot& root, int n) {
    try {
        muxc::TextBlock text;
        text.Text(n == 1 ? L"Closed 1 old tab" : L"Closed " + winrt::to_hstring(n) + L" old tabs");
        text.FontSize(13);
        text.Foreground(muxm::SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(255, 255, 255, 255)));
        muxc::Border box;
        box.Child(text);
        box.Padding({14, 9, 14, 9});
        box.CornerRadius({8, 8, 8, 8});
        box.Background(muxm::SolidColorBrush(winrt::Windows::UI::ColorHelper::FromArgb(230, 32, 32, 36)));
        muxcp::Popup pop;
        pop.XamlRoot(root);
        pop.Child(box);
        pop.IsLightDismissEnabled(false);
        box.Measure({10000, 10000});
        auto size = root.Size();
        pop.HorizontalOffset(16);
        pop.VerticalOffset((std::max)(0.0, (double)size.Height - box.DesiredSize().Height - 64));  // (above the sidebar's bottom row)
        auto weak = winrt::make_weak(pop);
        box.Tapped([weak](auto&&, auto&&) {
            if (auto p = weak.get()) p.IsOpen(false);
        });
        pop.IsOpen(true);
        auto timer = mux::DispatcherTimer();
        timer.Interval(std::chrono::seconds(6));
        timer.Tick([weak, timer](auto&&, auto&&) mutable {
            timer.Stop();
            if (auto p = weak.get()) p.IsOpen(false);
        });
        timer.Start();
    } catch (...) {
        Log("staleTabs: note failed");
    }
}

void CleanupTick(const std::vector<RowInfo>& rows, ULONGLONG now) {
    auto& c = t_cleanup;
    if (c.phase == 2) return;
    if (c.phase == 0) {
        if (!Engine_TweakOn(L"staleTabs") || Uptime() > 180) return void(c.phase = 2);  // only as Dia opens
        if (rows.empty()) return;
        if (!c.firstRows) c.firstRows = now;
        if (rows.size() != c.lastCount) c.lastCount = rows.size(), c.stableSince = now;
        if (now - c.stableSince < 3000 && now - c.firstRows < 15000) return;  // Dia still restoring tabs
        long long hours = std::clamp(Choice(L"staleTabs", 12), 1, 24 * 30);
        long long cutoff = WallNow() - hours * 3600;
        for (auto& r : rows) {
            if (r.pinned || r.grouped || r.active || r.audible || r.split || !r.close) continue;
            long long used = LastUsed(TitleKey(r.title));
            if (used > 0 && used < cutoff) c.queue.push_back(winrt::make_weak(r.uc));
        }
        Log("staleTabs: %zu of %zu tabs unused for %lld h", c.queue.size(), rows.size(), hours);
        if (c.queue.empty()) return void(c.phase = 2);
        c.phase = 1;
        c.startedAt = now;
        return;
    }
    // One tab per tick: each close changes Dia's list.
    mux::XamlRoot root{nullptr};
    while (!c.queue.empty() && now - c.startedAt < 20000) {
        auto uc = c.queue.back().get();
        c.queue.pop_back();
        if (!uc || !uc.IsLoaded()) continue;
        RowInfo r;
        if (!ReadRow(uc, r) || r.active || r.audible) continue;
        root = uc.XamlRoot();
        if (PressClose(r.close)) c.closed++;
        if (!c.queue.empty()) return;
        break;
    }
    c.phase = 2;
    Log("staleTabs: closed %d", c.closed);
    if (c.closed > 0) {
        if (!root)
            for (auto& r : rows)
                if (r.uc && r.uc.XamlRoot()) root = r.uc.XamlRoot();
        if (root) ShowNote(root, c.closed);
    }
}

}  // namespace

void Hibernate_Tick() {
    try {
        bool hibernate = Engine_TweakOn(L"tabHibernation");
        // Ages are kept while either tweak is on (Close old tabs needs them from the session before).
        bool track = hibernate || Engine_TweakOn(L"staleTabs") || t_cleanup.phase != 2;
        if (!track) {
            if (!t_tracked.empty()) UnfadeAll();
            SaveAges(false);
            return;
        }
        ULONGLONG now = GetTickCount64();
        if (t_cleanup.phase != 1 && now - t_lastScan < 1000) return;  // once a second (closing: every tick)
        t_lastScan = now;
        auto rows = ScanRows();

        // Who's in use: the active tab (and anything playing) counts as used now.
        long long wall = WallNow();
        for (auto& r : rows) {
            auto& t = TrackedFor(r.uc, r, now);
            if (TitleKey(r.title) != TitleKey(t.title)) {  // navigated, or Dia reused the row for another tab: awake (a count like "(3) " doesn't count)
                t.title = r.title;
                t.lastActive = now;
                MarkUsed(TitleKey(r.title), wall);
            }
            if (r.active || r.audible) {
                t.lastActive = now;
                MarkUsed(TitleKey(r.title), wall);
            }
        }
        if (t_cleanup.phase != 2) CleanupTick(rows, now);

        std::erase_if(t_tracked, [](Tracked& t) {
            auto u = t.row.get();
            return !u || !u.IsLoaded();
        });
        if (hibernate) {
            ULONGLONG idleMs = (ULONGLONG)std::clamp(Choice(L"tabHibernation", 15), 1, 24 * 60) * 60000;
            float faded = std::clamp(Choice(L"tabHibernationOpacity", 50), 10, 100) / 100.0f;
            for (auto& r : rows) {
                auto& t = TrackedFor(r.uc, r, now);
                bool idle = !r.active && !r.audible && !r.pinned && !r.split && now - t.lastActive >= idleMs;
                FadeTo(t, r.uc, idle ? faded : 1.0f);
            }
        } else {
            for (auto& t : t_tracked)
                if (auto u = t.row.get()) FadeTo(t, u, 1.0f);
        }
        SaveAges(false);
    } catch (winrt::hresult_error const& e) {
        Log("hibernate: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("hibernate: tick failed");
    }
}
