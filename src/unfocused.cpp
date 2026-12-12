// unfocused.cpp - the Dim when unfocused tweak: while a Dia window isn't the one in front, its chrome
// (sidebar, toolbar, and a Ctrl+T / Ctrl+L bar left open) fades by the chosen amount, as in Zen.
// Web pages are separate windows and are never touched.
//
// The fade is set on each element's composition visual, not on its XAML Opacity, so it multiplies with
// whatever Opacity Dia or another tweak (Translucent sidebar, match rules) gives the element instead of
// overwriting it, and turning the tweak off leaves nothing behind.
//
// Focus is read from GetForegroundWindow on each tick, not from Window.Activated / WM_ACTIVATE: the Ctrl+T
// bar keeps Dia active (it swallows WA_INACTIVE) while it's open, and Dia's own popups (menus, the
// downloads list, Peek) are separate windows of the same process that must not count as "unfocused".

#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <string>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxh = winrt::Microsoft::UI::Xaml::Hosting;

namespace {

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

struct Faded {
    winrt::weak_ref<mux::UIElement> el;
    float applied = 1.0f;  // the opacity last set (or animated to) on its visual
};
thread_local std::vector<Faded> t_faded;
thread_local unsigned long long t_revision = ~0ull;

// The chrome that fades: the sidebar, each tab's toolbar strip, the Arc (Windows) strip, and the Ctrl+T /
// Ctrl+L box while it's a popover (not the New Tab page's box, which is part of the page).
bool IsTarget(const NodeRef& n) {
    if (n.name == L"SidebarBorder" || n.name == L"NavigationBarHost" || n.name == L"diatweaksArcWinStrip")
        return true;
    if (n.name != L"CommandBarCard") return false;
    for (InstanceHandle p = Engine_Parent(n.handle); p; p = Engine_Parent(p))
        if (Engine_Name(p) == L"DynamicPopoverRoot") return true;
    return false;
}

void Rescan() {
    std::vector<InstanceHandle> found;
    Engine_ForEachNode([&](const NodeRef& n) {
        if (IsTarget(n)) found.push_back(n.handle);
    });
    // Leave out an element inside another one that fades (the fades would multiply).
    std::set<InstanceHandle> all(found.begin(), found.end());
    std::vector<Faded> next;
    for (auto h : found) {
        bool nested = false;
        for (InstanceHandle p = Engine_Parent(h); p && !nested; p = Engine_Parent(p)) nested = all.count(p) > 0;
        if (nested) continue;
        auto el = Obj<mux::UIElement>(h);
        if (!el) continue;
        Faded f{winrt::make_weak(el)};
        for (auto& old : t_faded)  // keep what was applied to elements already known
            if (auto o = old.el.get(); o && o == el) f.applied = old.applied;
        next.push_back(f);
    }
    t_faded = std::move(next);
}

HWND TopOf(const mux::UIElement& el) {
    auto root = el.XamlRoot();
    if (!root) return nullptr;
    auto env = root.ContentIslandEnvironment();
    return env ? GetAncestor((HWND)(uintptr_t)env.AppWindowId().Value, GA_ROOT) : nullptr;
}

// Is window `top` the one in front? Any window of Dia's (a menu, a popup) owned by it counts; another
// browser window of Dia's in front, or another app, doesn't.
bool Focused(HWND top, HWND fg, const std::set<HWND>& tops) {
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != GetCurrentProcessId()) return false;
    HWND owner = GetAncestor(fg, GA_ROOTOWNER);
    if (owner == top || fg == top) return true;
    if (HWND peek = Ui_PeekWindow(); peek && (fg == peek || owner == peek)) return true;  // Peek's card
    return !tops.count(owner);  // one of Dia's popups not tied to another browser window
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

void FadeTo(Faded& f, const mux::UIElement& el, float to, int ms) {
    if (std::abs(f.applied - to) < 0.001f) return;
    f.applied = to;
    try {
        auto v = muxh::ElementCompositionPreview::GetElementVisual(el);
        if (ms <= 0) {
            v.StopAnimation(L"Opacity");
            v.Opacity(to);
            return;
        }
        auto c = v.Compositor();
        auto a = c.CreateScalarKeyFrameAnimation();
        a.InsertKeyFrame(1.0f, to, c.CreateCubicBezierEasingFunction({0.25f, 0.1f}, {0.25f, 1.0f}));
        a.Duration(std::chrono::milliseconds(ms));
        v.StartAnimation(L"Opacity", a);
    } catch (...) {
    }
}

}  // namespace

void Unfocused_Tick() {
    try {
        bool on = Engine_TweakOn(L"unfocusedDim");
        if (!on && t_faded.empty()) return;
        if (auto rev = Engine_TreeRevision(); on && rev != t_revision) t_revision = rev, Rescan();
        std::erase_if(t_faded, [](Faded& f) { return !f.el.get(); });

        int pct = std::clamp(Choice(L"unfocusedDim", 20), 0, 90);
        int ms = std::clamp(Choice(L"unfocusedDimSpeed", 150), 0, 2000);
        HWND fg = GetForegroundWindow();

        std::vector<std::pair<Faded*, HWND>> items;
        std::set<HWND> tops;
        for (auto& f : t_faded) {
            auto el = f.el.get();
            HWND top = el ? TopOf(el) : nullptr;
            items.push_back({&f, top});
            if (top) tops.insert(top);
        }
        for (auto& [f, top] : items) {
            auto el = f->el.get();
            if (!el) continue;
            float want = (on && top && !Focused(top, fg, tops)) ? 1.0f - pct / 100.0f : 1.0f;
            FadeTo(*f, el, want, ms);
        }
        if (!on) {  // everything is back at full opacity (animating there): forget it
            t_faded.clear();
            t_revision = ~0ull;
        }
    } catch (winrt::hresult_error const& e) {
        Log("unfocused: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("unfocused: tick failed");
    }
}
