// dlanim.cpp - the Download animation tweak, after Zen and Arc: when a download starts, a small chip
// with a down arrow, in the profile's color, flies in an arc from where the pointer is (the link or
// button that was clicked) to Dia's downloads button, shrinking as it lands; the button then bounces.
// With the pointer outside the window (a save dialog, a download started from elsewhere) it flies from
// the middle of the window. Skipped when Windows' "Animation effects" is off.
//
// A download starting is read from Dia's own downloads button (DownloadsHost): its DownloadProgress ring
// turns active. The ring's IsActive is watched as it changes (a quick download can be over within one
// tick), and a ring that appears already active (the session's first download) counts too.

#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include <algorithm>
#include <cmath>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxp = winrt::Microsoft::UI::Xaml::Controls::Primitives;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
using winrt::Windows::UI::Color;
using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;

HWND Ui_TopWindowFor(const mux::XamlRoot& root);  // (ui.cpp)

namespace {

constexpr double kFlyMs = 600, kBounceMs = 260, kChip = 28;

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

double NowMs() { return (double)GetTickCount64(); }

mux::DependencyObject TopOf(mux::DependencyObject d) {
    for (int i = 0; d && i < 200; i++) {
        auto p = muxm::VisualTreeHelper::GetParent(d);
        if (!p) break;
        d = p;
    }
    return d;
}

mux::FrameworkElement FindNamed(const mux::DependencyObject& d, const wchar_t* name, int depth = 0) {
    if (!d || depth > 30) return nullptr;
    if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == name) return fe;
    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
    for (int i = 0; i < n; i++)
        if (auto r = FindNamed(muxm::VisualTreeHelper::GetChild(d, i), name, depth + 1)) return r;
    return nullptr;
}

// The profile's color: Dia tints the floating sidebar with it (SidebarFloatingTint, a gradient; see
// media.cpp). Its most colorful stop, from the tint in the same window; else the Windows accent color.
Color ProfileColor(const mux::DependencyObject& top) {
    Color best{};
    int bestSat = -1;
    Engine_ForEachNode([&](const NodeRef& n) {
        if (n.name != L"SidebarFloatingTint") return;
        auto border = Obj<muxc::Border>(n.handle);
        if (!border || TopOf(border) != top) return;
        auto bg = border.Background();
        std::vector<Color> cs;
        if (auto sb = bg.try_as<muxm::SolidColorBrush>()) cs.push_back(sb.Color());
        if (auto gb = bg.try_as<muxm::GradientBrush>())
            for (auto const& st : gb.GradientStops()) cs.push_back(st.Color());
        for (auto c : cs) {
            int sat = c.A < 0x40 ? -1 : (std::max)({c.R, c.G, c.B}) - (std::min)({c.R, c.G, c.B});
            if (sat > bestSat) bestSat = sat, best = c;
        }
    });
    if (bestSat < 0) {
        best = winrt::Windows::UI::ViewManagement::UISettings().GetColorValue(winrt::Windows::UI::ViewManagement::UIColorType::Accent);
    }
    best.A = 0xFF;
    return best;
}

struct Flight {
    muxp::Popup popup{nullptr};
    muxc::Border chip{nullptr};
    winrt::weak_ref<mux::FrameworkElement> host;
    wf::Point from{}, ctrl{}, to{};
    double start = 0;
    bool landed = false;
};
thread_local std::vector<Flight> t_flights;
thread_local winrt::event_token t_frames{};

double EaseInOut(double t) { return t < 0.5 ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3) / 2; }

void SetHostScale(const mux::FrameworkElement& host, float s) {
    auto v = ElementCompositionPreview::GetElementVisual(host);
    v.CenterPoint({(float)host.ActualWidth() / 2, (float)host.ActualHeight() / 2, 0});
    v.Scale({s, s, 1});
}

// One frame of every flight: along a quadratic curve, shrinking and fading in its last third; then the
// button's bounce (up to 1.25x and back). Unsubscribes when nothing is left.
void OnFrame() {
    double now = NowMs();
    for (auto& f : t_flights) {
        double t = (now - f.start) / kFlyMs;
        if (t < 1) {
            double e = EaseInOut(t), u = 1 - e;
            double x = u * u * f.from.X + 2 * u * e * f.ctrl.X + e * e * f.to.X;
            double y = u * u * f.from.Y + 2 * u * e * f.ctrl.Y + e * e * f.to.Y;
            double s = 1 - 0.55 * (std::max)(0.0, (t - 0.6) / 0.4);
            f.popup.HorizontalOffset(x - kChip / 2);
            f.popup.VerticalOffset(y - kChip / 2);
            auto v = ElementCompositionPreview::GetElementVisual(f.chip);
            v.CenterPoint({(float)kChip / 2, (float)kChip / 2, 0});
            v.Scale({(float)s, (float)s, 1});
            f.chip.Opacity(t < 0.85 ? 1 : 1 - (t - 0.85) / 0.15 * 0.6);
            continue;
        }
        if (!f.landed) f.landed = true, f.popup.IsOpen(false);
        double b = (now - f.start - kFlyMs) / kBounceMs;
        if (auto host = f.host.get()) SetHostScale(host, b < 1 ? (float)(1 + 0.25 * std::sin(b * 3.14159265)) : 1.0f);
    }
    std::erase_if(t_flights, [now](const Flight& f) { return now - f.start >= kFlyMs + kBounceMs; });
    if (t_flights.empty() && t_frames) {
        muxm::CompositionTarget::Rendering(t_frames);
        t_frames = {};
    }
}

// Where the flight starts, in the window's XAML coordinates: the pointer, or the window's middle when the
// pointer is outside it (or the window isn't in front).
wf::Point StartPoint(const mux::XamlRoot& root) {
    auto size = root.Size();
    wf::Point mid{size.Width / 2, size.Height / 2};
    HWND top = Ui_TopWindowFor(root);
    POINT p{}, origin{};
    if (!top || GetForegroundWindow() != top || !GetCursorPos(&p) || !ClientToScreen(top, &origin)) return mid;
    double scale = root.RasterizationScale();
    if (scale <= 0) scale = 1;
    float x = (float)((p.x - origin.x) / scale), y = (float)((p.y - origin.y) / scale);
    if (x < 0 || y < 0 || x > size.Width || y > size.Height) return mid;
    return {x, y};
}

// False when the button isn't laid out yet (Dia shows it as the session's first download starts): the
// caller tries again on the next ticks.
bool Launch(const mux::FrameworkElement& host) {
    if (!host.XamlRoot() || host.ActualWidth() <= 0 || host.Visibility() != mux::Visibility::Visible) return false;
    if (!winrt::Windows::UI::ViewManagement::UISettings().AnimationsEnabled()) {
        Log("download animation: skipped (Windows animation effects are off)");
        return true;
    }
    auto root = host.XamlRoot();
    auto c = host.TransformToVisual(nullptr).TransformPoint({(float)host.ActualWidth() / 2, (float)host.ActualHeight() / 2});
    Flight f;
    f.host = winrt::make_weak(host);
    f.from = StartPoint(root);
    f.to = c;
    // The arc's peak: above both ends, higher for longer flights.
    double dist = std::hypot(f.to.X - f.from.X, f.to.Y - f.from.Y);
    f.ctrl = {(f.from.X + f.to.X) / 2, (float)((std::min)(f.from.Y, f.to.Y) - (std::min)(160.0, dist * 0.35))};
    if (f.ctrl.Y < 0) f.ctrl.Y = 0;

    muxc::FontIcon icon;
    icon.Glyph(L"\xE896");
    icon.FontSize(13);
    icon.Foreground(muxm::SolidColorBrush(Color{0xFF, 0xFF, 0xFF, 0xFF}));
    f.chip = muxc::Border();
    f.chip.Width(kChip);
    f.chip.Height(kChip);
    f.chip.CornerRadius({kChip / 2, kChip / 2, kChip / 2, kChip / 2});
    f.chip.Background(muxm::SolidColorBrush(ProfileColor(TopOf(host))));
    f.chip.Child(icon);
    f.chip.IsHitTestVisible(false);
    f.popup = muxp::Popup();
    f.popup.XamlRoot(root);
    f.popup.IsHitTestVisible(false);
    f.popup.Child(f.chip);
    f.popup.HorizontalOffset(f.from.X - kChip / 2);
    f.popup.VerticalOffset(f.from.Y - kChip / 2);
    f.popup.IsOpen(true);
    f.start = NowMs();
    t_flights.push_back(f);
    if (!t_frames)
        t_frames = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
            try {
                OnFrame();
            } catch (...) {
                for (auto& x : t_flights)
                    try { x.popup.IsOpen(false); } catch (...) {}
                t_flights.clear();
                muxm::CompositionTarget::Rendering(t_frames);
                t_frames = {};
                Log("download animation: frame failed");
            }
        });
    Log("download animation: launched");
    return true;
}

struct Watched {
    winrt::weak_ref<muxc::ProgressRing> ring;
    winrt::weak_ref<mux::FrameworkElement> host;
    int64_t activeToken = 0, visibleToken = 0;
    bool running = false;
};
thread_local std::vector<Watched> t_watched;
thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_hosts;
thread_local unsigned long long t_revision = ~0ull;
thread_local double t_lastLaunch = 0;
thread_local bool t_primed = false;  // (rings found at the first scan are downloads already running)
// A start seen while the button wasn't laid out yet: retried each tick for a while.
thread_local winrt::weak_ref<mux::FrameworkElement> t_pending;
thread_local double t_pendingSince = 0;
// Each button's visibility at the last tick: Dia shows the button as the session's first download starts.
struct HostSeen {
    winrt::weak_ref<mux::FrameworkElement> host;
    bool visible = false;
};
thread_local std::vector<HostSeen> t_hostSeen;
thread_local size_t t_loggedHosts = ~(size_t)0;
thread_local double t_firstTick = 0;

void Started(const mux::FrameworkElement& host, const char* why) {
    double now = NowMs();
    if (now - t_lastLaunch < 800) return;  // (one flight for a burst)
    t_lastLaunch = now;
    Log("download animation: start seen (%s)", why);
    if (!Launch(host)) {
        t_pending = winrt::make_weak(host);
        t_pendingSince = now;
    }
}

// Dia shows the ring (Visibility is bound) and/or activates it while a download runs: either flips.
bool Running(const muxc::ProgressRing& r) { return r.IsActive() && r.Visibility() == mux::Visibility::Visible; }

// Fires on the edge from idle to running.
void Check(const muxc::ProgressRing& r) {
    for (auto& w : t_watched) {
        if (w.ring.get() != r) continue;
        bool now = Running(r);
        if (now != w.running)
            Log("download animation: ring active=%d visible=%d", (int)r.IsActive(),
                (int)(r.Visibility() == mux::Visibility::Visible));
        if (now && !w.running)
            if (auto h = w.host.get()) Started(h, "ring");
        w.running = now;
    }
}

void Unwatch() {
    for (auto& w : t_watched)
        if (auto r = w.ring.get())
            try {
                r.UnregisterPropertyChangedCallback(muxc::ProgressRing::IsActiveProperty(), w.activeToken);
                r.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), w.visibleToken);
            } catch (...) {}
    t_watched.clear();
}

}  // namespace

void DownloadAnim_Tick() {
    try {
        if (!Engine_TweakOn(L"downloadAnimation")) {
            if (!t_watched.empty()) Unwatch();
            t_primed = false;
            return;
        }
        if (auto rev = Engine_TreeRevision(); rev != t_revision) {
            t_revision = rev;
            t_hosts.clear();
            Engine_ForEachNode([](const NodeRef& n) {
                if (n.name == L"DownloadsHost")
                    if (auto fe = Obj<mux::FrameworkElement>(n.handle)) t_hosts.push_back(winrt::make_weak(fe));
            });
        }
        std::erase_if(t_watched, [](const Watched& w) { return !w.ring.get() || !w.host.get(); });
        for (auto& href : t_hosts) {
            auto host = href.get();
            if (!host) continue;
            auto ring = FindNamed(host, L"DownloadProgress").try_as<muxc::ProgressRing>();
            if (!ring) continue;
            bool known = false;
            for (auto& w : t_watched)
                if (w.ring.get() == ring) known = true;
            if (known) continue;
            auto cb = [](mux::DependencyObject const& d, auto&&) {
                try {
                    Check(d.as<muxc::ProgressRing>());
                } catch (...) {
                }
            };
            Watched w{winrt::make_weak(ring), winrt::make_weak(host)};
            w.activeToken = ring.RegisterPropertyChangedCallback(muxc::ProgressRing::IsActiveProperty(), cb);
            w.visibleToken = ring.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), cb);
            // A ring found running at the first scan is a download already going; a new ring found running
            // later is the session's first download.
            w.running = !t_primed && Running(ring);
            t_watched.push_back(w);
            Log("download animation: watching a progress ring (active=%d visible=%d)", (int)ring.IsActive(),
                (int)(ring.Visibility() == mux::Visibility::Visible));
            Check(ring);
        }
        // The button appearing (collapsed until the session's first download) is a start too.
        std::erase_if(t_hostSeen, [](const HostSeen& h) { return !h.host.get(); });
        for (auto& href : t_hosts) {
            auto host = href.get();
            if (!host) continue;
            bool vis = host.Visibility() == mux::Visibility::Visible;
            HostSeen* seen = nullptr;
            for (auto& h : t_hostSeen)
                if (h.host.get() == host) seen = &h;
            if (!seen) {
                t_hostSeen.push_back({href, vis});
                continue;
            }
            // (not in the first seconds: the Downloads button tweak moves and re-shows the button then)
            if (vis && !seen->visible && t_primed && NowMs() - t_firstTick > 5000) Started(host, "button shown");
            seen->visible = vis;
        }
        if (auto p = t_pending.get()) {
            if (Launch(p) || NowMs() - t_pendingSince > 2000) t_pending = nullptr;
        }
        if (t_hosts.size() != t_loggedHosts) {
            t_loggedHosts = t_hosts.size();
            Log("download animation: %d downloads button(s) found", (int)t_loggedHosts);
        }
        if (!t_primed) t_firstTick = NowMs();
        t_primed = true;
    } catch (winrt::hresult_error const& e) {
        Log("download animation: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("download animation: tick failed");
    }
}
