// layout.cpp - the Layout tweak: tab sizes, padding and spacing changed live, an editor for them, and
// grain over the window or the sidebar.
//
// What it changes (from `diatweaks dump` of Dia's sidebar):
//   * a tab row is a UserControl whose Content is a Grid with five columns (icon ... title ... close);
//     that UserControl also draws the row's background (the active tab's color, transparent otherwise).
//     Height, CornerRadius, the inner Grid's Padding, and the title TextBlock (column 3) are set there.
//   * the rows sit in StackPanels named RowsPanel (Spacing = Dia's 1px gap; groups have their own).
//   * pinned tiles are Borders (radius 8) inside DockHost.
//   * TabListPresenter gets a left/right margin for the sidebar edge.
// Every value Dia had is kept the first time it's changed and put back when the value is reset or the
// tweak goes off. Values live in tweaks.conf as [layout] value: key=number;key=number.
//
// The editor is a floating panel over a browser window (opened from Settings > Patches, which is its own
// window), so the sidebar it edits changes right beside it. Dragging a value's name scrubs it.
//
// Grain: a noise tile repeated over the window's XAML (the page itself is Dia's web view, not XAML, so it
// stays clean) or over the sidebar only, with [grain] choosing where and the panel's slider how much.

#include <unknwn.h>
#undef GetCurrentTime
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "engine.h"

#define Log Engine_Log

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxcp = winrt::Microsoft::UI::Xaml::Controls::Primitives;
namespace muxi = winrt::Microsoft::UI::Xaml::Input;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
namespace muxmi = winrt::Microsoft::UI::Xaml::Media::Imaging;

namespace {

// ---------------------------------------------------------------- values

enum Prop { TabH, PadX, IconGap, Font, Radius, Gap, SelOp, PinR, Edge, Grain, PanelX, PanelY, kProps };

struct Spec {
    const wchar_t* key;
    const wchar_t* label;
    const wchar_t* section;  // null: not shown (panel position)
    double min, max, step;
    const wchar_t* unit;
    double fallback;  // shown when unset and nothing to read it from
};

const Spec kSpecs[kProps] = {
    {L"tabH", L"Tab height", L"Tabs", 22, 60, 1, L"px", 34},
    {L"padX", L"Side padding", L"Tabs", 0, 24, 1, L"px", 0},
    {L"iconGap", L"Icon to title", L"Tabs", 0, 24, 1, L"px", 0},
    {L"font", L"Title size", L"Tabs", 10, 18, 0.5, L"pt", 14},
    {L"radius", L"Corner radius", L"Tabs", 0, 17, 1, L"px", 6},
    {L"gap", L"Gap between tabs", L"Tabs", 0, 16, 1, L"px", 1},
    {L"selOp", L"Active tab background", L"Tabs", 0, 100, 1, L"%", 100},
    {L"pinR", L"Pinned tile radius", L"Pinned tabs", 0, 20, 1, L"px", 8},
    {L"edge", L"Sidebar edge", L"Sidebar", -8, 24, 1, L"px", 0},
    {L"grain", L"Grain amount", L"Grain", 0, 30, 1, L"%", 8},
    {L"px", nullptr, nullptr, 0, 10000, 1, L"", 0},
    {L"py", nullptr, nullptr, 0, 10000, 1, L"", 0},
};

struct Values {
    std::optional<double> v[kProps];
};

std::mutex g_mx;           // guards the three below (the panel and every browser window read them)
Values g_vals;             // what's applied (the editor's draft, saved after a short pause)
std::wstring g_savedText;  // [layout] value as last read/written
ULONGLONG g_dirtyAt = 0;   // last edit not yet saved (0 = saved)
std::atomic<unsigned> g_gen{1};  // bumped on every change: windows re-apply when it moves
std::atomic<bool> g_openRequest{false};

std::wstring Encode(const Values& vals) {
    std::wostringstream o;
    for (int i = 0; i < kProps; i++)
        if (vals.v[i]) {
            if (o.tellp() > 0) o << L";";
            wchar_t b[32];
            swprintf(b, 32, L"%g", *vals.v[i]);
            o << kSpecs[i].key << L"=" << b;
        }
    return o.str();
}

Values Decode(const std::wstring& s) {
    Values out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(L';', i);
        if (j == std::wstring::npos) j = s.size();
        auto part = s.substr(i, j - i);
        auto eq = part.find(L'=');
        if (eq != std::wstring::npos)
            for (int p = 0; p < kProps; p++)
                if (part.compare(0, eq, kSpecs[p].key) == 0) {
                    double d = _wtof(part.c_str() + eq + 1);
                    if (std::isfinite(d)) out.v[p] = (std::min)(kSpecs[p].max, (std::max)(kSpecs[p].min, d));
                }
        i = j + 1;
    }
    return out;
}

std::optional<double> Get(Prop p) {
    std::lock_guard lk(g_mx);
    return g_vals.v[p];
}

void Set(Prop p, std::optional<double> v) {
    std::lock_guard lk(g_mx);
    if (g_vals.v[p] == v) return;
    g_vals.v[p] = v;
    g_dirtyAt = GetTickCount64();
    g_gen++;
}

// Picks up tweaks.conf changes (by hand, `diatweaks`, presets), and saves the draft 600 ms after the
// last edit. Any thread.
void SyncWithConf() {
    auto text = Engine_TweakValue(L"layout");
    std::wstring toSave;
    {
        std::lock_guard lk(g_mx);
        if (g_dirtyAt) {
            if (GetTickCount64() - g_dirtyAt < 600) return;
            g_dirtyAt = 0;
            toSave = Encode(g_vals);
            g_savedText = toSave;
        } else if (text != g_savedText) {
            g_savedText = text;
            g_vals = Decode(text);
            g_gen++;
            return;
        } else {
            return;
        }
    }
    Engine_SetTweak(L"layout", Engine_TweakOn(L"layout"), &toSave);
}

// ---------------------------------------------------------------- helpers

template <class T>
T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

winrt::Windows::UI::Color Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) { return {a, r, g, b}; }
muxm::SolidColorBrush Brush(winrt::Windows::UI::Color c) { return muxm::SolidColorBrush(c); }

template <class F>
void Walk(const mux::DependencyObject& el, F&& fn, int depth = 0) {
    if (!el || depth > 40) return;
    int n = muxm::VisualTreeHelper::GetChildrenCount(el);
    for (int i = 0; i < n; i++) {
        auto c = muxm::VisualTreeHelper::GetChild(el, i);
        if (!fn(c)) Walk(c, fn, depth + 1);
    }
}

// The first value Dia had for a property on an element, to put back.
struct Saved {
    winrt::weak_ref<mux::DependencyObject> el;
    mux::DependencyProperty dp{nullptr};
    wf::IInspectable value{nullptr};  // Dia's local value, or UnsetValue
    int prop;
};
thread_local std::vector<Saved> t_saved;

void Override(const mux::DependencyObject& el, const mux::DependencyProperty& dp, int prop,
              const wf::IInspectable& value) {
    bool known = false;
    for (auto& s : t_saved)
        if (s.dp == dp && s.el.get() == el) { known = true; break; }
    if (!known) t_saved.push_back({winrt::make_weak(el), dp, el.ReadLocalValue(dp), prop});
    el.SetValue(dp, value);
}

void Restore(int prop) {  // prop -1: all
    std::erase_if(t_saved, [&](Saved& s) {
        if (prop >= 0 && s.prop != prop) return false;
        if (auto el = s.el.get()) {
            try {
                if (s.value == mux::DependencyProperty::UnsetValue()) el.ClearValue(s.dp);
                else el.SetValue(s.dp, s.value);
            } catch (...) {
            }
        }
        return true;
    });
}

double SavedDouble(const mux::DependencyObject& el, const mux::DependencyProperty& dp, double cur) {
    for (auto& s : t_saved)
        if (s.dp == dp && s.el.get() == el) {
            if (auto d = s.value.try_as<wf::IReference<double>>()) return d.Value();
            return cur;
        }
    return cur;
}

bool Near(double a, double b) { return std::abs(a - b) < 0.01; }

// ---------------------------------------------------------------- Dia's elements (per window thread)

struct Row {
    winrt::weak_ref<muxc::UserControl> bg;  // the row's UserControl (draws its background)
    winrt::weak_ref<muxc::Grid> grid;       // its five-column Grid
    winrt::weak_ref<muxc::TextBlock> title;
};
thread_local std::vector<Row> t_rows;
thread_local std::vector<winrt::weak_ref<muxc::StackPanel>> t_panels;
thread_local std::vector<winrt::weak_ref<muxc::Border>> t_tiles;
thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_presenters;
thread_local winrt::weak_ref<muxc::Grid> t_windowGrid, t_sidebarGrid;
thread_local unsigned long long t_revision = ~0ull;
thread_local unsigned t_appliedGen = 0;
thread_local bool t_applied = false;

void Discover() {
    t_rows.clear();
    t_panels.clear();
    t_tiles.clear();
    t_presenters.clear();
    t_windowGrid = nullptr;
    t_sidebarGrid = nullptr;
    Engine_ForEachNode([](const NodeRef& n) {
        if (n.name == L"RowsPanel") {
            if (auto sp = Obj<muxc::StackPanel>(n.handle)) t_panels.push_back(winrt::make_weak(sp));
        } else if (n.name == L"DockHost") {
            if (auto d = Obj<mux::FrameworkElement>(n.handle))
                Walk(d, [](const mux::DependencyObject& c) {
                    if (auto b = c.try_as<muxc::Border>(); b && b.CornerRadius().TopLeft > 0)
                        t_tiles.push_back(winrt::make_weak(b));
                    return false;
                });
        } else if (n.name == L"TabListPresenter") {
            if (auto fe = Obj<mux::FrameworkElement>(n.handle)) t_presenters.push_back(winrt::make_weak(fe));
        } else if (n.name == L"ClientAreaPresenter") {
            if (auto fe = Obj<mux::FrameworkElement>(n.handle))
                if (muxm::VisualTreeHelper::GetChildrenCount(fe) > 0)
                    if (auto g = muxm::VisualTreeHelper::GetChild(fe, 0).try_as<muxc::Grid>())
                        t_windowGrid = winrt::make_weak(g);
        } else if (n.name == L"SidebarBorder") {
            if (auto fe = Obj<mux::FrameworkElement>(n.handle))
                if (auto g = muxm::VisualTreeHelper::GetParent(fe).try_as<muxc::Grid>())
                    t_sidebarGrid = winrt::make_weak(g);
        }
    });
    // Rows: inside the outermost RowsPanels (nested ones, in groups, are reached from there).
    for (auto& w : t_panels) {
        auto sp = w.get();
        if (!sp) continue;
        Walk(sp, [](const mux::DependencyObject& c) {
            auto uc = c.try_as<muxc::UserControl>();
            if (!uc) return false;
            auto g = uc.Content().try_as<muxc::Grid>();
            if (!g || g.ColumnDefinitions().Size() != 5) return false;
            for (auto& r : t_rows)
                if (r.bg.get() == uc) return true;
            Row r{winrt::make_weak(uc), winrt::make_weak(g), nullptr};
            for (auto const& child : g.Children()) {
                auto fe = child.try_as<mux::FrameworkElement>();
                if (!fe || muxc::Grid::GetColumn(fe) != 3) continue;
                if (auto tb = fe.try_as<muxc::TextBlock>()) r.title = winrt::make_weak(tb);
                else
                    Walk(fe, [&](const mux::DependencyObject& d) {
                        if (auto tb = d.try_as<muxc::TextBlock>()) { r.title = winrt::make_weak(tb); return true; }
                        return false;
                    });
                if (r.title.get()) break;
            }
            t_rows.push_back(r);
            return true;
        });
    }
}

// Brushes whose opacity we changed (the active tab's), with Dia's opacity.
thread_local std::vector<std::pair<winrt::weak_ref<muxm::Brush>, double>> t_brushes;

void RestoreBrushes() {
    for (auto& [w, op] : t_brushes)
        if (auto b = w.get()) b.Opacity(op);
    t_brushes.clear();
}

void ApplyRows(const Values& v) {
    auto H = mux::FrameworkElement::HeightProperty();
    for (auto& r : t_rows) {
        auto bg = r.bg.get();
        auto g = r.grid.get();
        if (!bg || !g) continue;
        if (v.v[TabH] && !Near(bg.Height(), *v.v[TabH])) {
            double old = SavedDouble(bg, H, bg.ActualHeight());
            Override(bg, H, TabH, winrt::box_value(*v.v[TabH]));
            // Dia's fixed heights above the row (up to the RowsPanel) would clip it.
            auto p = muxm::VisualTreeHelper::GetParent(bg);
            for (int i = 0; i < 4 && p; i++, p = muxm::VisualTreeHelper::GetParent(p)) {
                auto fe = p.try_as<mux::FrameworkElement>();
                if (!fe || fe.try_as<muxc::StackPanel>()) break;
                if (std::isfinite(fe.Height()) && Near(SavedDouble(fe, H, fe.Height()), old))
                    Override(fe, H, TabH, winrt::box_value(*v.v[TabH]));
            }
        }
        if (v.v[PadX]) {
            auto pd = g.Padding();
            if (!Near(pd.Left, *v.v[PadX]) || !Near(pd.Right, *v.v[PadX]))
                Override(g, muxc::Grid::PaddingProperty(), PadX,
                         winrt::box_value(mux::Thickness{*v.v[PadX], pd.Top, *v.v[PadX], pd.Bottom}));
        }
        if (v.v[Radius]) {
            double rr = *v.v[Radius];
            if (!Near(bg.CornerRadius().TopLeft, rr))
                Override(bg, muxc::Control::CornerRadiusProperty(), Radius,
                         winrt::box_value(mux::CornerRadius{rr, rr, rr, rr}));
            if (!Near(g.CornerRadius().TopLeft, rr))
                Override(g, muxc::Grid::CornerRadiusProperty(), Radius,
                         winrt::box_value(mux::CornerRadius{rr, rr, rr, rr}));
        }
        if (auto tb = r.title.get()) {
            if (v.v[Font] && !Near(tb.FontSize(), *v.v[Font]))
                Override(tb, muxc::TextBlock::FontSizeProperty(), Font, winrt::box_value(*v.v[Font]));
            if (v.v[IconGap]) {
                auto m = tb.Margin();
                if (!Near(m.Left, *v.v[IconGap]))
                    Override(tb, mux::FrameworkElement::MarginProperty(), IconGap,
                             winrt::box_value(mux::Thickness{*v.v[IconGap], m.Top, m.Right, m.Bottom}));
            }
        }
        if (v.v[SelOp]) {
            auto sb = bg.Background().try_as<muxm::SolidColorBrush>();
            if (sb && sb.Color().A > 0) {
                double target = *v.v[SelOp] / 100.0;
                bool known = false;
                for (auto& [w, op] : t_brushes)
                    if (w.get() == sb) { known = true; break; }
                if (!known) t_brushes.push_back({winrt::make_weak(muxm::Brush(sb)), sb.Opacity()});
                if (!Near(sb.Opacity(), target)) sb.Opacity(target);
            }
        }
    }
    if (v.v[Gap])
        for (auto& w : t_panels)
            if (auto sp = w.get(); sp && !Near(sp.Spacing(), *v.v[Gap]))
                Override(sp, muxc::StackPanel::SpacingProperty(), Gap, winrt::box_value(*v.v[Gap]));
    if (v.v[PinR])
        for (auto& w : t_tiles)
            if (auto b = w.get(); b && !Near(b.CornerRadius().TopLeft, *v.v[PinR])) {
                double rr = *v.v[PinR];
                Override(b, muxc::Border::CornerRadiusProperty(), PinR,
                         winrt::box_value(mux::CornerRadius{rr, rr, rr, rr}));
            }
    if (v.v[Edge])
        for (auto& w : t_presenters)
            if (auto fe = w.get()) {
                auto m = fe.Margin();
                if (!Near(m.Left, *v.v[Edge]) || !Near(m.Right, *v.v[Edge]))
                    Override(fe, mux::FrameworkElement::MarginProperty(), Edge,
                             winrt::box_value(mux::Thickness{*v.v[Edge], m.Top, *v.v[Edge], m.Bottom}));
            }
}

// What the sidebar shows now, for a value that isn't set (so the editor starts from Dia's look).
double LiveValue(Prop p) {
    for (auto& r : t_rows) {
        auto bg = r.bg.get();
        auto g = r.grid.get();
        if (!bg || !g || bg.ActualHeight() <= 0) continue;
        switch (p) {
            case TabH: return bg.ActualHeight();
            case PadX: return g.Padding().Left;
            case Radius: return (std::max)(bg.CornerRadius().TopLeft, g.CornerRadius().TopLeft);
            case Font: if (auto tb = r.title.get()) return tb.FontSize(); break;
            case IconGap: if (auto tb = r.title.get()) return tb.Margin().Left; break;
            default: break;
        }
        break;
    }
    if (p == Gap)
        for (auto& w : t_panels)
            if (auto sp = w.get()) return sp.Spacing();
    if (p == PinR)
        for (auto& w : t_tiles)
            if (auto b = w.get()) return b.CornerRadius().TopLeft;
    return kSpecs[p].fallback;
}

// ---------------------------------------------------------------- grain

thread_local muxmi::WriteableBitmap t_noise{nullptr};
struct GrainHost {
    winrt::weak_ref<muxc::Grid> host;
    muxc::Canvas canvas{nullptr};
    double w = 0, h = 0;
};
thread_local GrainHost t_grain;
constexpr int kTile = 256;
constexpr wchar_t kGrainName[] = L"diatweaksGrain";

muxmi::WriteableBitmap Noise() {
    if (t_noise) return t_noise;
    muxmi::WriteableBitmap wb(kTile, kTile);
    auto buf = wb.PixelBuffer();
    uint8_t* px = buf.data();
    uint32_t s = 0x9e3779b9u;
    for (int i = 0; i < kTile * kTile; i++) {
        s ^= s << 13, s ^= s >> 17, s ^= s << 5;
        uint8_t g = (uint8_t)(s & 0xff);
        px[i * 4 + 0] = g, px[i * 4 + 1] = g, px[i * 4 + 2] = g, px[i * 4 + 3] = 255;
    }
    wb.Invalidate();
    t_noise = wb;
    return wb;
}

void RemoveGrain() {
    if (t_grain.canvas) {
        if (auto p = muxm::VisualTreeHelper::GetParent(t_grain.canvas).try_as<muxc::Panel>()) {
            uint32_t i;
            if (p.Children().IndexOf(t_grain.canvas, i)) p.Children().RemoveAt(i);
        }
    }
    t_grain = {};
}

void Tile(GrainHost& gh, double w, double h) {
    gh.w = w, gh.h = h;
    gh.canvas.Children().Clear();
    auto src = Noise();
    for (int y = 0; y < h; y += kTile)
        for (int x = 0; x < w; x += kTile) {
            muxc::Image im;
            im.Source(src);
            im.Stretch(muxm::Stretch::None);
            im.Width(kTile), im.Height(kTile);
            muxc::Canvas::SetLeft(im, x);
            muxc::Canvas::SetTop(im, y);
            gh.canvas.Children().Append(im);
        }
}

void UpdateGrain(double amount) {
    std::wstring where = Engine_TweakOn(L"grain") ? Engine_TweakValue(L"grain") : L"off";
    auto host = where == L"window" ? t_windowGrid.get() : where == L"sidebar" ? t_sidebarGrid.get() : nullptr;
    if (!host || amount <= 0) {
        if (t_grain.canvas) RemoveGrain();
        return;
    }
    if (t_grain.canvas && t_grain.host.get() != host) RemoveGrain();
    if (!t_grain.canvas) {
        muxc::Canvas c;
        c.Name(kGrainName);
        c.IsHitTestVisible(false);
        muxc::Grid::SetRowSpan(c, 64);
        muxc::Grid::SetColumnSpan(c, 64);
        muxc::Canvas::SetZIndex(c, 10000);
        c.HorizontalAlignment(mux::HorizontalAlignment::Left);
        c.VerticalAlignment(mux::VerticalAlignment::Top);
        host.Children().Append(c);
        t_grain.host = winrt::make_weak(host);
        t_grain.canvas = c;
        Log("layout: grain added (%ls)", where.c_str());
    }
    // (the grid may have reordered: keep it last, so it's drawn over everything)
    auto kids = host.Children();
    if (kids.Size() && kids.GetAt(kids.Size() - 1) != t_grain.canvas) {
        uint32_t i;
        if (kids.IndexOf(t_grain.canvas, i)) kids.RemoveAt(i), kids.Append(t_grain.canvas);
    }
    double w = host.ActualWidth(), h = host.ActualHeight();
    if (w > 0 && h > 0 && (std::ceil(w / kTile) != std::ceil(t_grain.w / kTile) ||
                           std::ceil(h / kTile) != std::ceil(t_grain.h / kTile)))
        Tile(t_grain, w, h);
    t_grain.canvas.Width(w), t_grain.canvas.Height(h);
    t_grain.canvas.Clip([&] {
        muxm::RectangleGeometry r;
        r.Rect({0, 0, (float)w, (float)h});
        return r;
    }());
    double op = amount / 100.0;
    if (!Near(t_grain.canvas.Opacity(), op)) t_grain.canvas.Opacity(op);
}

// ---------------------------------------------------------------- the editor panel

struct Editor {
    muxcp::Popup popup{nullptr};
    muxcp::Popup outline{nullptr};  // the box around what the hovered value changes
    muxc::Border outlineBox{nullptr};
    winrt::weak_ref<mux::XamlRoot> root;
    struct Line {
        Prop p;
        muxc::Slider slider{nullptr};
        muxc::TextBox box{nullptr};
        muxc::Button reset{nullptr};
    };
    std::vector<Line> lines;
    bool syncing = false;
    int hover = -1;
    bool dragging = false;
    wf::Point dragFrom{};
    double fromX = 0, fromY = 0;
};
thread_local Editor t_ed;

std::wstring Fmt(Prop p, double v) {
    wchar_t b[32];
    swprintf(b, 32, kSpecs[p].step < 1 ? L"%.1f" : L"%.0f", v);
    return b;
}

void SyncEditor() {
    if (!t_ed.popup) return;
    t_ed.syncing = true;
    for (auto& l : t_ed.lines) {
        auto v = Get(l.p);
        double shown = v ? *v : LiveValue(l.p);
        shown = (std::min)(kSpecs[l.p].max, (std::max)(kSpecs[l.p].min, shown));
        if (!Near(l.slider.Value(), shown)) l.slider.Value(shown);
        if (l.box.FocusState() == mux::FocusState::Unfocused) l.box.Text(Fmt(l.p, shown));
        l.reset.Opacity(v ? 1.0 : 0.35);
        l.reset.IsEnabled((bool)v);
    }
    t_ed.syncing = false;
}

double Snap(Prop p, double v) {
    auto& s = kSpecs[p];
    v = std::round(v / s.step) * s.step;
    return (std::min)(s.max, (std::max)(s.min, v));
}

bool Dark(const mux::FrameworkElement& fe) { return fe.ActualTheme() != mux::ElementTheme::Light; }

void CloseEditor() {
    if (t_ed.popup) t_ed.popup.IsOpen(false);
    if (t_ed.outline) t_ed.outline.IsOpen(false);
    t_ed = Editor{};
}

// The element the hovered value changes, outlined (the first visible one).
void UpdateOutline() {
    if (!t_ed.outline) return;
    mux::FrameworkElement target{nullptr};
    if (t_ed.hover >= 0) {
        Prop p = (Prop)t_ed.hover;
        if (p == Edge) {
            for (auto& w : t_presenters)
                if (auto fe = w.get(); fe && fe.ActualWidth() > 0) { target = fe; break; }
        } else if (p == Gap) {
            for (auto& w : t_panels)
                if (auto sp = w.get(); sp && sp.ActualWidth() > 0) { target = sp; break; }
        } else if (p == PinR) {
            for (auto& w : t_tiles)
                if (auto b = w.get(); b && b.ActualWidth() > 0) { target = b; break; }
        } else if (p == Font || p == IconGap) {
            for (auto& r : t_rows)
                if (auto tb = r.title.get(); tb && tb.ActualWidth() > 0) { target = tb; break; }
        } else if (p == SelOp) {
            for (auto& r : t_rows)
                if (auto bg = r.bg.get(); bg && bg.ActualWidth() > 0)
                    if (auto sb = bg.Background().try_as<muxm::SolidColorBrush>(); sb && sb.Color().A > 0) {
                        target = bg;
                        break;
                    }
        } else if (p == Grain) {
            if (auto g = t_grain.host.get()) target = g;
        } else {
            for (auto& r : t_rows)
                if (auto bg = r.bg.get(); bg && bg.ActualWidth() > 0) { target = bg; break; }
        }
    }
    auto root = t_ed.root.get();
    if (!target || !root || !root.Content()) {
        t_ed.outline.IsOpen(false);
        return;
    }
    try {
        auto pt = target.TransformToVisual(root.Content()).TransformPoint({0, 0});
        t_ed.outline.HorizontalOffset(pt.X - 2);
        t_ed.outline.VerticalOffset(pt.Y - 2);
        t_ed.outlineBox.Width(target.ActualWidth() + 4);
        t_ed.outlineBox.Height(target.ActualHeight() + 4);
        t_ed.outline.IsOpen(true);
    } catch (...) {
        t_ed.outline.IsOpen(false);
    }
}

muxc::TextBlock Text(const std::wstring& s, double size, bool semibold = false) {
    muxc::TextBlock t;
    t.Text(s);
    t.FontSize(size);
    if (semibold) t.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    t.VerticalAlignment(mux::VerticalAlignment::Center);
    return t;
}

mux::FrameworkElement MakeLine(Prop p, bool dark) {
    auto& s = kSpecs[p];
    muxc::Grid g;
    g.ColumnSpacing(8);
    g.Padding({8, 2, 4, 2});
    g.CornerRadius({6, 6, 6, 6});
    g.Background(Brush(Rgba(0, 0, 0, 0)));
    for (auto w : {110.0, -1.0, 52.0, 28.0}) {
        muxc::ColumnDefinition c;
        c.Width(w < 0 ? mux::GridLength{1, mux::GridUnitType::Star} : mux::GridLength{w, mux::GridUnitType::Pixel});
        g.ColumnDefinitions().Append(c);
    }

    // The name: drag it left/right to scrub the value.
    auto label = Text(s.label, 12);
    label.TextWrapping(mux::TextWrapping::Wrap);
    muxc::Border labelHit;
    labelHit.Background(Brush(Rgba(0, 0, 0, 0)));
    labelHit.Child(label);
    muxc::ToolTipService::SetToolTip(labelHit, winrt::box_value(L"Drag left or right to change"));
    g.Children().Append(labelHit);

    muxc::Slider slider;
    slider.Minimum(s.min);
    slider.Maximum(s.max);
    slider.StepFrequency(s.step);
    slider.SmallChange(s.step);
    slider.LargeChange(s.step * 4);
    slider.VerticalAlignment(mux::VerticalAlignment::Center);
    slider.IsThumbToolTipEnabled(false);
    muxc::Grid::SetColumn(slider, 1);
    g.Children().Append(slider);

    muxc::TextBox box;
    box.FontSize(12);
    box.MinWidth(0);
    box.MinHeight(0);
    box.Padding({6, 3, 6, 3});
    box.TextAlignment(mux::TextAlignment::Right);
    box.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Grid::SetColumn(box, 2);
    g.Children().Append(box);

    muxc::Button reset;
    muxc::FontIcon ri;
    ri.Glyph(L"\xE777");  // (undo)
    ri.FontSize(12);
    reset.Content(ri);
    reset.Padding({6, 4, 6, 4});
    reset.MinWidth(0);
    reset.Background(Brush(Rgba(0, 0, 0, 0)));
    reset.BorderThickness({0, 0, 0, 0});
    reset.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::ToolTipService::SetToolTip(reset, winrt::box_value(L"Back to Dia's"));
    muxc::Grid::SetColumn(reset, 3);
    g.Children().Append(reset);

    slider.ValueChanged([p](auto&&, muxcp::RangeBaseValueChangedEventArgs const& e) {
        if (t_ed.syncing) return;
        Set(p, Snap(p, e.NewValue()));
    });
    auto commitBox = [p, box] {
        auto t = std::wstring(box.Text());
        wchar_t* end = nullptr;
        double d = wcstod(t.c_str(), &end);
        if (end != t.c_str() && std::isfinite(d)) Set(p, Snap(p, d));
        SyncEditor();
    };
    box.LostFocus([commitBox](auto&&, auto&&) { commitBox(); });
    box.KeyDown([commitBox](auto&&, muxi::KeyRoutedEventArgs const& e) {
        if (e.Key() == winrt::Windows::System::VirtualKey::Enter) commitBox(), e.Handled(true);
    });
    reset.Click([p](auto&&, auto&&) { Set(p, std::nullopt); });

    auto hoverBrush = Brush(dark ? Rgba(255, 255, 255, 14) : Rgba(0, 0, 0, 10));
    g.PointerEntered([g, hoverBrush, p](auto&&, auto&&) { g.Background(hoverBrush), t_ed.hover = p; });
    g.PointerExited([g, p](auto&&, auto&&) {
        g.Background(Brush(Rgba(0, 0, 0, 0)));
        if (t_ed.hover == p) t_ed.hover = -1;
    });

    struct Scrub {
        bool on = false;
        double x = 0, from = 0;
    };
    auto sc = std::make_shared<Scrub>();
    labelHit.PointerPressed([labelHit, sc, p](auto&&, muxi::PointerRoutedEventArgs const& e) {
        sc->on = labelHit.CapturePointer(e.Pointer());
        sc->x = e.GetCurrentPoint(nullptr).Position().X;
        auto v = Get(p);
        sc->from = v ? *v : LiveValue(p);
        e.Handled(true);
    });
    labelHit.PointerMoved([sc, p](auto&&, muxi::PointerRoutedEventArgs const& e) {
        if (!sc->on) return;
        double dx = e.GetCurrentPoint(nullptr).Position().X - sc->x;
        double perPx = (kSpecs[p].max - kSpecs[p].min) / 240.0;  // (240 px of drag spans the range)
        Set(p, Snap(p, sc->from + dx * perPx));
        SyncEditor();
    });
    auto endScrub = [labelHit, sc](auto&&, muxi::PointerRoutedEventArgs const& e) {
        sc->on = false;
        labelHit.ReleasePointerCapture(e.Pointer());
    };
    labelHit.PointerReleased(endScrub);
    labelHit.PointerCaptureLost([sc](auto&&, auto&&) { sc->on = false; });

    t_ed.lines.push_back({p, slider, box, reset});
    return g;
}

void OpenEditor(const mux::FrameworkElement& anchor) {
    auto root = anchor.XamlRoot();
    if (!root) return;
    if (t_ed.popup) CloseEditor();
    bool dark = Dark(anchor);

    muxc::Border card;
    card.Width(360);
    card.CornerRadius({10, 10, 10, 10});
    card.BorderThickness({1, 1, 1, 1});
    card.BorderBrush(Brush(dark ? Rgba(255, 255, 255, 30) : Rgba(0, 0, 0, 25)));
    card.Background(Brush(dark ? Rgba(0x26, 0x26, 0x28, 0xf5) : Rgba(0xfb, 0xfb, 0xfb, 0xf7)));
    card.RequestedTheme(dark ? mux::ElementTheme::Dark : mux::ElementTheme::Light);

    muxc::StackPanel stack;
    stack.Padding({8, 0, 8, 10});

    // Header: drag to move; Reset all; close.
    muxc::Grid head;
    head.Height(40);
    head.Padding({8, 0, 0, 0});
    head.Background(Brush(Rgba(0, 0, 0, 0)));
    for (auto star : {true, false, false}) {
        muxc::ColumnDefinition c;
        c.Width(star ? mux::GridLength{1, mux::GridUnitType::Star} : mux::GridLengthHelper::Auto());
        head.ColumnDefinitions().Append(c);
    }
    head.Children().Append(Text(L"Layout", 14, true));
    muxc::HyperlinkButton resetAll;
    resetAll.Content(winrt::box_value(L"Reset all"));
    resetAll.FontSize(12);
    resetAll.VerticalAlignment(mux::VerticalAlignment::Center);
    resetAll.Click([](auto&&, auto&&) {
        for (int i = 0; i < kProps; i++)
            if (kSpecs[i].section) Set((Prop)i, std::nullopt);
    });
    muxc::Grid::SetColumn(resetAll, 1);
    head.Children().Append(resetAll);
    muxc::Button close;
    muxc::FontIcon ci;
    ci.Glyph(L"\xE8BB");
    ci.FontSize(10);
    close.Content(ci);
    close.Width(32), close.Height(32);
    close.Padding({0, 0, 0, 0});
    close.Background(Brush(Rgba(0, 0, 0, 0)));
    close.BorderThickness({0, 0, 0, 0});
    close.VerticalAlignment(mux::VerticalAlignment::Center);
    close.Click([](auto&&, auto&&) { CloseEditor(); });
    muxc::Grid::SetColumn(close, 2);
    head.Children().Append(close);

    head.PointerPressed([head](auto&&, muxi::PointerRoutedEventArgs const& e) {
        if (!t_ed.popup) return;
        t_ed.dragging = head.CapturePointer(e.Pointer());
        t_ed.dragFrom = e.GetCurrentPoint(nullptr).Position();
        t_ed.fromX = t_ed.popup.HorizontalOffset();
        t_ed.fromY = t_ed.popup.VerticalOffset();
    });
    head.PointerMoved([](auto&&, muxi::PointerRoutedEventArgs const& e) {
        if (!t_ed.dragging || !t_ed.popup) return;
        auto pt = e.GetCurrentPoint(nullptr).Position();
        t_ed.popup.HorizontalOffset((std::max)(0.0, t_ed.fromX + pt.X - t_ed.dragFrom.X));
        t_ed.popup.VerticalOffset((std::max)(0.0, t_ed.fromY + pt.Y - t_ed.dragFrom.Y));
    });
    head.PointerReleased([head](auto&&, muxi::PointerRoutedEventArgs const& e) {
        if (!t_ed.dragging) return;
        t_ed.dragging = false;
        head.ReleasePointerCapture(e.Pointer());
        if (t_ed.popup) Set(PanelX, std::round(t_ed.popup.HorizontalOffset())),
                        Set(PanelY, std::round(t_ed.popup.VerticalOffset()));
    });
    stack.Children().Append(head);

    muxc::ScrollViewer scroll;
    scroll.MaxHeight((std::max)(240.0, (double)root.Size().Height - 140));
    scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
    muxc::StackPanel body;
    body.Spacing(2);
    body.Padding({0, 0, 12, 0});
    const wchar_t* section = nullptr;
    for (int i = 0; i < kProps; i++) {
        if (!kSpecs[i].section) continue;
        if (!section || wcscmp(section, kSpecs[i].section) != 0) {
            section = kSpecs[i].section;
            auto h = Text(section, 12, true);
            h.Opacity(0.7);
            h.Margin({8, body.Children().Size() ? 10.0 : 0.0, 0, 2});
            body.Children().Append(h);
        }
        body.Children().Append(MakeLine((Prop)i, dark));
        if (i == Grain) {
            auto note = Text(L"Where the grain shows: Settings > Patches > Grain.", 11);
            note.Opacity(0.6);
            note.TextWrapping(mux::TextWrapping::Wrap);
            note.Margin({8, 0, 0, 0});
            body.Children().Append(note);
        }
    }
    scroll.Content(body);
    stack.Children().Append(scroll);
    card.Child(stack);

    muxcp::Popup pop;
    pop.XamlRoot(root);
    pop.Child(card);
    pop.IsLightDismissEnabled(false);
    auto px = Get(PanelX), py = Get(PanelY);
    double maxX = (std::max)(0.0, (double)root.Size().Width - 360), maxY = (std::max)(0.0, (double)root.Size().Height - 200);
    pop.HorizontalOffset(px ? (std::min)(*px, maxX) : (std::min)(260.0, maxX));
    pop.VerticalOffset(py ? (std::min)(*py, maxY) : 80.0);

    muxc::Border box;
    box.BorderThickness({2, 2, 2, 2});
    box.CornerRadius({6, 6, 6, 6});
    box.BorderBrush(Brush(Rgba(0x3b, 0x9c, 0xff, 0xd0)));
    box.IsHitTestVisible(false);
    muxcp::Popup outline;
    outline.XamlRoot(root);
    outline.Child(box);
    outline.IsHitTestVisible(false);

    t_ed.popup = pop;
    t_ed.outline = outline;
    t_ed.outlineBox = box;
    t_ed.root = winrt::make_weak(root);
    pop.IsOpen(true);
    SyncEditor();
    Log("layout: editor opened");
}

thread_local unsigned t_editorGen = 0;
thread_local unsigned t_tick = 0;

}  // namespace

// From Settings > Patches (Settings is its own window, on its own thread): the next browser window's
// tick opens the editor there.
void Layout_OpenEditor() { g_openRequest = true; }

void Layout_Tick() {
    try {
        SyncWithConf();
        bool on = Engine_TweakOn(L"layout");
        if (auto rev = Engine_TreeRevision(); rev != t_revision) {
            t_revision = rev;
            Discover();
            t_appliedGen = 0;  // (new rows: apply again)
        }
        bool browser = !t_panels.empty();

        if (browser && g_openRequest.exchange(false)) {
            if (!on) Engine_SetTweak(L"layout", true, nullptr), on = true;
            for (auto& w : t_panels)
                if (auto sp = w.get(); sp && sp.XamlRoot()) { OpenEditor(sp); break; }
        }

        Values v;
        {
            std::lock_guard lk(g_mx);
            v = g_vals;
        }
        unsigned gen = g_gen;
        if (!on) {
            if (t_applied) Restore(-1), RestoreBrushes(), t_applied = false, Log("layout: off, Dia's sizes back");
            if (t_ed.popup) CloseEditor();
        } else if (gen != t_appliedGen || ++t_tick % 3 == 0) {
            // Values that were reset go back to Dia's; the rest are (re)applied. Every few ticks too, as
            // Dia restyles rows when tabs are selected or moved.
            for (int i = 0; i < kProps; i++)
                if (!v.v[i]) {
                    bool had = false;
                    for (auto& s : t_saved)
                        if (s.prop == i) { had = true; break; }
                    if (had) Restore(i);
                    if (i == SelOp && !t_brushes.empty()) RestoreBrushes();
                }
            ApplyRows(v);
            t_appliedGen = gen;
            t_applied = true;
        }
        if (browser || t_grain.canvas) UpdateGrain(v.v[Grain] ? *v.v[Grain] : kSpecs[Grain].fallback);

        if (t_ed.popup) {
            if (!t_ed.popup.IsOpen()) {
                CloseEditor();
            } else {
                if (t_editorGen != gen) t_editorGen = gen, SyncEditor();
                UpdateOutline();
            }
        }
    } catch (winrt::hresult_error const& e) {
        Log("layout: tick 0x%08lx", (unsigned long)e.code());
    } catch (...) {
        Log("layout: tick failed");
    }
}
