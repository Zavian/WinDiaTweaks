// downloads.cpp - the Downloads button tweak: Dia's own downloads button (its progress ring, its list)
// moves out of the toolbar to the top of the sidebar, right after the Dia logo.
//
// The button itself is moved, not copied: the sidebar header is one of Dia's window-drag areas, where
// only Dia's own buttons take clicks (see the sidebar toggle in ui.cpp), and Dia's downloads list opens
// against its button, so it now opens under the logo. Dia shows the button once the session has a
// download, as before. Turning the tweak off puts it back where it was.

#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>

#include <cmath>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;

namespace {

constexpr wchar_t kName[] = L"diatweaksDownloads";

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

struct Moved {
    winrt::weak_ref<mux::FrameworkElement> el;
    winrt::weak_ref<muxc::Panel> from;  // Dia's toolbar panel
    uint32_t index = 0;
};
thread_local std::vector<Moved> t_moved;
thread_local std::vector<winrt::weak_ref<muxc::StackPanel>> t_panels;
thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_logos, t_hosts;
thread_local unsigned long long t_revision = ~0ull;

void Detach(const mux::FrameworkElement& el) {
    if (auto p = muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>()) {
        uint32_t i;
        if (p.Children().IndexOf(el, i)) p.Children().RemoveAt(i);
    }
}

// Our panel in the logo's header, right after the logo (and after anything another tweak put there).
muxc::StackPanel PanelFor(const mux::FrameworkElement& logo) {
    auto header = muxm::VisualTreeHelper::GetParent(logo).try_as<muxc::Grid>();
    if (!header || logo.ActualWidth() <= 0) return nullptr;
    muxc::StackPanel panel{nullptr};
    double x = logo.TransformToVisual(header).TransformPoint({0, 0}).X + logo.ActualWidth();
    for (auto const& c : header.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        if (fe.Name() == kName) panel = fe.as<muxc::StackPanel>();
        else if (fe.Name() == L"diatweaksArcWinHeaderLeft" && fe.Visibility() == mux::Visibility::Visible)
            x += fe.ActualWidth();  // (Arc for Windows: the sidebar toggle sits there)
    }
    if (!panel) {
        panel = muxc::StackPanel();
        panel.Name(kName);
        panel.Orientation(muxc::Orientation::Horizontal);
        panel.HorizontalAlignment(mux::HorizontalAlignment::Left);
        panel.VerticalAlignment(mux::VerticalAlignment::Center);
        muxc::Grid::SetColumnSpan(panel, (std::max)(1, (int)header.ColumnDefinitions().Size()));
        muxc::Grid::SetRow(panel, muxc::Grid::GetRow(logo));
        header.Children().Append(panel);
        t_panels.push_back(winrt::make_weak(panel));
        Log("downloads: sidebar spot added");
    }
    if (std::abs(panel.Margin().Left - x) > 0.5) panel.Margin({x, 0, 0, 0});
    return panel;
}

void PutBack() {
    for (auto& m : t_moved) {
        auto el = m.el.get();
        auto from = m.from.get();
        if (!el) continue;
        Detach(el);
        if (from) from.Children().InsertAt((std::min)(m.index, from.Children().Size()), el);
    }
    t_moved.clear();
    for (auto& w : t_panels)
        if (auto p = w.get()) Detach(p);
    t_panels.clear();
    Log("downloads: button put back in the toolbar");
}

}  // namespace

void Downloads_Tick() {
    try {
        if (!Engine_TweakOn(L"downloadsButton")) {
            if (!t_panels.empty() || !t_moved.empty()) PutBack();
            return;
        }
        if (auto rev = Engine_TreeRevision(); rev != t_revision) {
            t_revision = rev;
            t_logos.clear();
            t_hosts.clear();
            Engine_ForEachNode([](const NodeRef& n) {
                if (n.name != L"AppMenuButton" && n.name != L"DownloadsHost") return;
                if (auto fe = Obj<mux::FrameworkElement>(n.handle))
                    (n.name == L"DownloadsHost" ? t_hosts : t_logos).push_back(winrt::make_weak(fe));
            });
        }
        // Moved buttons whose toolbar is gone (Dia rebuilt it): drop them, Dia made a new one.
        std::erase_if(t_moved, [](Moved& m) {
            auto el = m.el.get();
            auto from = m.from.get();
            if (el && from && from.IsLoaded()) return false;
            if (el) Detach(el);
            return true;
        });
        for (auto& lref : t_logos) {
            auto logo = lref.get();
            if (!logo || !logo.IsLoaded() || !logo.XamlRoot()) continue;
            auto panel = PanelFor(logo);
            if (!panel) continue;
            for (auto& href : t_hosts) {
                auto host = href.get();
                if (!host || host.XamlRoot() != logo.XamlRoot()) continue;
                auto parent = muxm::VisualTreeHelper::GetParent(host).try_as<muxc::Panel>();
                if (!parent || parent == panel) continue;
                // One button per window: Peek's preview brings a second toolbar, with its own downloads
                // button, into the same window. The one already moved stays; another takes its place only
                // once its toolbar is gone (dropped above).
                bool holdsOne = false;
                for (auto const& c : panel.Children())
                    if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"DownloadsHost") holdsOne = true;
                if (holdsOne) continue;
                uint32_t i = 0;
                if (!parent.Children().IndexOf(host, i)) continue;
                parent.Children().RemoveAt(i);
                panel.Children().Append(host);
                t_moved.push_back({winrt::make_weak(host), winrt::make_weak(parent), i});
                static thread_local bool logged = false;  // (Dia rebuilds the toolbar for each new tab)
                if (!logged) logged = true, Log("downloads: button moved next to the logo");
            }
        }
    } catch (winrt::hresult_error const& e) {
        Log("downloads: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("downloads: tick failed");
    }
}
