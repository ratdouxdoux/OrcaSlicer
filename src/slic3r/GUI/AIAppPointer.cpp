#include "AIAppPointer.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>
#include <wx/popupwin.h>
#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#include <objidl.h>
// gdiplus.h calls min and max unqualified, and the build defines no such macros.
namespace Gdiplus {
using std::max;
using std::min;
} // namespace Gdiplus
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")
#endif
#include "GUI_App.hpp"

namespace Slic3r::GUI {
namespace AI = AIPrintAssistant;
using json   = nlohmann::json;

#ifdef _WIN32
namespace {
const wchar_t* overlay_class()
{
    static const wchar_t* const name = [] {
        WNDCLASSEXW description{};
        description.cbSize        = sizeof(description);
        description.lpfnWndProc   = ::DefWindowProcW;
        description.hInstance     = ::GetModuleHandleW(nullptr);
        description.lpszClassName = L"SnapmakerOrcaAssistantOverlay";
        ::RegisterClassExW(&description);
        return description.lpszClassName;
    }();
    return name;
}

bool is_overlay(HWND window)
{
    wchar_t name[64] = {};
    return ::GetClassNameW(window, name, 64) > 0 && std::wcscmp(name, overlay_class()) == 0;
}
} // namespace

struct LayeredOverlay::Impl
{
    HWND           window = nullptr;
    HWND           owner  = nullptr;
    HDC            memory = nullptr;
    HBITMAP        bitmap = nullptr;
    HGDIOBJ        before = nullptr;
    std::uint32_t* pixels = nullptr;
    wxRect         rect;
    wxColour       colour;
    bool           filled   = false;
    bool           visible  = false;
    int            strength = 0;

    ~Impl()
    {
        release();
        if (memory != nullptr)
            ::DeleteDC(memory);
        // The owner takes its overlays with it when it is destroyed first.
        if (window != nullptr && ::IsWindow(window))
            ::DestroyWindow(window);
    }

    void release()
    {
        if (bitmap == nullptr)
            return;
        ::SelectObject(memory, before);
        ::DeleteObject(bitmap);
        bitmap = nullptr;
        pixels = nullptr;
        filled = false;
    }

    // A window over the rectangle and a picture of its size to show in it.
    bool ensure(wxWindow* top, const wxRect& screen)
    {
        if (top == nullptr || screen.IsEmpty())
            return false;
        const auto wanted = static_cast<HWND>(top->GetHWND());
        if (window != nullptr && (!::IsWindow(window) || owner != wanted)) {
            if (::IsWindow(window))
                ::DestroyWindow(window);
            window  = nullptr;
            visible = false;
        }
        if (window == nullptr) {
            // Seen through, not in the way of the mouse, never the active window, and owned: over
            // its owner and nothing else.
            window = ::CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, overlay_class(), L"", WS_POPUP,
                                       screen.x, screen.y, screen.width, screen.height, wanted, nullptr, ::GetModuleHandleW(nullptr), nullptr);
            owner  = wanted;
            if (window == nullptr)
                return false;
        }
        if (pixels == nullptr || screen.GetSize() != rect.GetSize()) {
            release();
            BITMAPINFO description{};
            description.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            description.bmiHeader.biWidth       = screen.width;
            description.bmiHeader.biHeight      = -screen.height; // rows from the top
            description.bmiHeader.biPlanes      = 1;
            description.bmiHeader.biBitCount    = 32;
            description.bmiHeader.biCompression = BI_RGB;
            void* memory_of_it                  = nullptr;
            bitmap                              = ::CreateDIBSection(nullptr, &description, DIB_RGB_COLORS, &memory_of_it, nullptr, 0);
            if (bitmap == nullptr)
                return false;
            if (memory == nullptr)
                memory = ::CreateCompatibleDC(nullptr);
            before = ::SelectObject(memory, bitmap);
            pixels = static_cast<std::uint32_t*>(memory_of_it);
        }
        rect = screen;
        return true;
    }

    void present(int level)
    {
        if (window == nullptr || !::IsWindow(window) || pixels == nullptr)
            return;
        strength = std::clamp(level, 0, 255);
        POINT         position{rect.x, rect.y}, source{0, 0};
        SIZE          size{rect.width, rect.height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, BYTE(strength), AC_SRC_ALPHA};
        const HDC     screen = ::GetDC(nullptr);
        ::UpdateLayeredWindow(window, screen, &position, &size, memory, &source, 0, &blend, ULW_ALPHA);
        ::ReleaseDC(nullptr, screen);
        if (visible)
            return;
        // Straight over its owner and over the owner's overlays that are already there (this one,
        // hidden, may be among them), and under whatever else lies over the owner: an application
        // behind another one keeps its overlays behind it.
        HWND above = ::GetWindow(owner, GW_HWNDPREV);
        while (above != nullptr && is_overlay(above) && ::GetWindow(above, GW_OWNER) == owner)
            above = ::GetWindow(above, GW_HWNDPREV);
        ::SetWindowPos(window, above != nullptr ? above : HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        visible = true;
    }

    void hide()
    {
        if (visible && window != nullptr && ::IsWindow(window))
            ::ShowWindow(window, SW_HIDE);
        visible = false;
    }
};

LayeredOverlay::LayeredOverlay() : m_impl(std::make_unique<Impl>()) {}
LayeredOverlay::~LayeredOverlay() = default;

void LayeredOverlay::show_colour(wxWindow* top, const wxRect& screen, const wxColour& colour, int strength)
{
    if (!m_impl->ensure(top, screen)) {
        m_impl->hide();
        return;
    }
    if (!m_impl->filled || m_impl->colour != colour) {
        std::fill_n(m_impl->pixels, size_t(screen.width) * size_t(screen.height),
                    0xFF000000u | (std::uint32_t(colour.Red()) << 16) | (std::uint32_t(colour.Green()) << 8) | std::uint32_t(colour.Blue()));
        m_impl->filled = true;
        m_impl->colour = colour;
    }
    m_impl->present(strength);
}

std::uint32_t* LayeredOverlay::canvas(wxWindow* top, const wxRect& screen)
{
    if (!m_impl->ensure(top, screen))
        return nullptr;
    m_impl->filled = false;
    return m_impl->pixels;
}

void LayeredOverlay::present(int strength) { m_impl->present(strength); }
void LayeredOverlay::hide() { m_impl->hide(); }

json LayeredOverlay::state() const
{
    const HWND window = m_impl->window;
    if (window == nullptr || !::IsWindow(window))
        return nullptr;
    RECT rect{};
    ::GetWindowRect(window, &rect);
    const auto style = ::GetWindowLongPtr(window, GWL_EXSTYLE);
    // Whether it lies over its owner, and how many windows that are not overlays lie between the two.
    bool over = false;
    int  between = 0;
    for (HWND above = ::GetWindow(m_impl->owner, GW_HWNDPREV); above != nullptr; above = ::GetWindow(above, GW_HWNDPREV)) {
        if (above == window) {
            over = true;
            break;
        }
        if (::IsWindowVisible(above) && !is_overlay(above))
            ++between;
    }
    // What the mouse meets in the middle of it: the application under it, not the overlay.
    const HWND met   = ::WindowFromPoint(POINT{(rect.left + rect.right) / 2, (rect.top + rect.bottom) / 2});
    DWORD      owner = 0;
    if (met != nullptr)
        ::GetWindowThreadProcessId(met, &owner);
    return {{"visible", ::IsWindowVisible(window) != 0},
            {"rect", {rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top}},
            {"alpha", m_impl->strength},
            {"see_through", (style & WS_EX_LAYERED) != 0},
            {"lets_clicks_through", (style & WS_EX_TRANSPARENT) != 0},
            {"takes_focus", (style & WS_EX_NOACTIVATE) == 0},
            {"topmost", (style & WS_EX_TOPMOST) != 0},
            {"owned", ::GetWindow(window, GW_OWNER) == m_impl->owner},
            {"over_its_owner", over},
            {"windows_between", over ? between : -1},
            {"mouse_meets", is_overlay(met) ? "the overlay" : owner == ::GetCurrentProcessId() ? "the application" : "another window"}};
}

namespace {
// Started once and left running: shutting it down belongs neither in a destructor that runs
// while the library unloads nor anywhere the application's own drawing may still need it.
bool gdiplus()
{
    static const bool started = [] {
        ULONG_PTR                    token = 0;
        Gdiplus::GdiplusStartupInput input;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    return started;
}

// Whether the system is set to show animations at all.
bool animations_wanted()
{
    BOOL wanted = TRUE;
    return !::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &wanted, 0) || wanted != FALSE;
}

// One moment of the arrow into the pixels of a rectangle of the screen. White with a dark edge
// over the dark theme and the accent with a white edge over the light one: either shows on the
// plain parts of the window and on its teal ones.
void draw(std::uint32_t* pixels, const wxRect& rect, const AI::PointerShape& shape, double scale, bool dark)
{
    std::fill_n(pixels, size_t(rect.width) * size_t(rect.height), 0u);
    if (shape.empty() || !gdiplus())
        return;
    Gdiplus::Bitmap   surface(rect.width, rect.height, rect.width * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(pixels));
    Gdiplus::Graphics graphics(&surface);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
    const auto local = [&rect](const std::vector<AI::PathPoint>& outline) {
        std::vector<Gdiplus::PointF> points;
        points.reserve(outline.size());
        for (const auto& point : outline)
            points.emplace_back(Gdiplus::REAL(point.x - rect.x), Gdiplus::REAL(point.y - rect.y));
        return points;
    };
    const auto           ribbon = local(shape.ribbon), head = local(shape.head);
    const Gdiplus::Color fill   = dark ? Gdiplus::Color(255, 255, 255, 255) : Gdiplus::Color(255, 0, 150, 136);
    const Gdiplus::Color edge   = dark ? Gdiplus::Color(165, 0, 52, 46) : Gdiplus::Color(200, 255, 255, 255);
    Gdiplus::Pen         around(edge, Gdiplus::REAL(2.4 * scale));
    around.SetLineJoin(Gdiplus::LineJoinRound);
    if (ribbon.size() >= 3)
        graphics.DrawPolygon(&around, ribbon.data(), int(ribbon.size()));
    graphics.DrawPolygon(&around, head.data(), int(head.size()));
    Gdiplus::SolidBrush inside(fill);
    if (ribbon.size() >= 3)
        graphics.FillPolygon(&inside, ribbon.data(), int(ribbon.size()), Gdiplus::FillModeWinding);
    graphics.FillPolygon(&inside, head.data(), int(head.size()), Gdiplus::FillModeWinding);
}
} // namespace
#else
// Elsewhere a plain colour only, by the toolkit's own means; it takes the mouse there.
struct LayeredOverlay::Impl
{
    wxWeakRef<wxWindow>      top;
    wxWeakRef<wxPopupWindow> popup;

    ~Impl()
    {
        if (popup)
            popup->Destroy();
    }
};

LayeredOverlay::LayeredOverlay() : m_impl(std::make_unique<Impl>()) {}
LayeredOverlay::~LayeredOverlay() = default;

void LayeredOverlay::show_colour(wxWindow* top, const wxRect& screen, const wxColour& colour, int strength)
{
    if (top == nullptr || screen.IsEmpty()) {
        hide();
        return;
    }
    // A popup of another window's is of no use over this one: it stays behind it.
    if (!m_impl->popup || m_impl->top.get() != top) {
        if (m_impl->popup)
            m_impl->popup->Destroy();
        auto* popup = new wxPopupWindow(top, wxBORDER_NONE);
        popup->Hide();
        m_impl->popup = popup;
        m_impl->top   = top;
    }
    m_impl->popup->SetBackgroundColour(colour);
    m_impl->popup->SetSize(screen);
    // Where it cannot be seen through it would only hide what it is over.
    if (!m_impl->popup->CanSetTransparent() || !m_impl->popup->SetTransparent(wxByte(std::clamp(strength, 0, 255))))
        return;
    if (!m_impl->popup->IsShown())
        m_impl->popup->Show();
}

std::uint32_t* LayeredOverlay::canvas(wxWindow*, const wxRect&) { return nullptr; }
void           LayeredOverlay::present(int) {}

void LayeredOverlay::hide()
{
    if (m_impl->popup)
        m_impl->popup->Hide();
}

json LayeredOverlay::state() const
{
    if (!m_impl->popup)
        return nullptr;
    const auto rect = m_impl->popup->GetScreenRect();
    return {{"visible", m_impl->popup->IsShown()}, {"rect", {rect.x, rect.y, rect.width, rect.height}}};
}
#endif

#ifdef _WIN32
namespace {
AI::PathRect path_rect(const wxRect& rect) { return {double(rect.x), double(rect.y), double(rect.width), double(rect.height)}; }

// The pixels the arrow can reach on its whole way, with room for its head and its edge.
wxRect reach(const AI::PointerPath& path, double scale)
{
    double left = path.points.front().x, right = left, top = path.points.front().y, bottom = top;
    for (const auto& point : path.points) {
        left   = std::min(left, point.x);
        right  = std::max(right, point.x);
        top    = std::min(top, point.y);
        bottom = std::max(bottom, point.y);
    }
    const int room = int(std::ceil(12. * scale));
    return wxRect(wxPoint(int(std::floor(left)) - room, int(std::floor(top)) - room), wxPoint(int(std::ceil(right)) + room, int(std::ceil(bottom)) + room));
}

double scale_of(wxWindow* window) { return window != nullptr ? window->FromDIP(1000) / 1000. : 1.; }
} // namespace
#endif

AppPointer::AppPointer() : m_timer(this)
{
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { frame(); });
}

AppPointer::~AppPointer()
{
    on_end = nullptr;
    m_timer.Stop();
}

bool AppPointer::fly(wxWindow* top, const wxRect& from, const wxRect& to, const wxRect& bounds, std::uint64_t seed)
{
    stop();
#ifdef _WIN32
    if (top == nullptr || from.IsEmpty() || to.IsEmpty() || !animations_wanted() || !gdiplus())
        return false;
    m_scale = scale_of(top);
    m_seed  = seed;
    m_path  = AI::pointer_path(path_rect(from), path_rect(to), path_rect(bounds), m_scale, AI::pointer_whim(seed));
    if (m_path.empty())
        return false;
    m_rect       = reach(m_path, m_scale);
    m_flight     = AI::pointer_flight_ms(m_path, m_scale);
    m_keep       = AI::pointer_keep(m_path, m_scale);
    m_top        = top;
    m_frames     = 0;
    m_drawing_ms = 0.;
    m_midway     = nullptr;
    m_watch.Start();
    m_timer.Start(15);
    return true;
#else
    (void) top, (void) from, (void) to, (void) bounds, (void) seed;
    return false;
#endif
}

void AppPointer::stop()
{
    if (flying())
        finish(true);
}

void AppPointer::frame()
{
#ifdef _WIN32
    const double elapsed = m_watch.TimeInMicro().ToDouble() / 1000.;
    const auto   moment  = AI::pointer_frame(elapsed, m_flight, m_keep);
    if (moment.done) {
        finish(false);
        return;
    }
    auto* pixels = m_top ? m_overlay.canvas(m_top, m_rect) : nullptr;
    if (pixels == nullptr) {
        finish(true);
        return;
    }
    const auto began = std::chrono::steady_clock::now();
    draw(pixels, m_rect, AI::pointer_shape(m_path, moment.tail, moment.head, m_scale), m_scale, wxGetApp().dark_mode());
    m_overlay.present(int(std::lround(moment.opacity * 255.)));
    m_drawing_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    ++m_frames;
    // What the system has for the arrow's window while the arrow is on its way.
    if (m_midway.is_null() && moment.head >= 0.5)
        m_midway = m_overlay.state();
#endif
}

void AppPointer::finish(bool stopped)
{
    m_timer.Stop();
    m_overlay.hide();
    if (!on_end || m_path.empty())
        return;
    const double elapsed = m_watch.TimeInMicro().ToDouble() / 1000.;
    on_end({{"landed", elapsed >= m_flight},
            {"cut_short", stopped},
            {"ms", std::lround(elapsed)},
            {"flight_ms", std::lround(m_flight)},
            {"whole_ms", std::lround(AI::pointer_total_ms(m_flight))},
            {"frames", m_frames},
            {"frame_ms", m_frames > 0 ? std::round(m_drawing_ms / m_frames * 100.) / 100. : 0.},
            {"length", std::lround(m_path.length())},
            {"seed", std::to_string(m_seed)},
            {"from", {std::lround(m_path.points.front().x), std::lround(m_path.points.front().y)}},
            {"tip", {std::lround(m_path.points.back().x), std::lround(m_path.points.back().y)}},
            {"rect", {m_rect.x, m_rect.y, m_rect.width, m_rect.height}},
            {"window", m_midway}});
}

wxImage AppPointer::picture(wxWindow* top, const wxRect& from, const wxRect& to, const wxRect& bounds, std::uint64_t seed, wxRect* screen)
{
#ifdef _WIN32
    if (top == nullptr || from.IsEmpty() || to.IsEmpty() || !gdiplus())
        return {};
    const double scale = scale_of(top);
    const auto   path  = AI::pointer_path(path_rect(from), path_rect(to), path_rect(bounds), scale, AI::pointer_whim(seed));
    if (path.empty())
        return {};
    const wxRect               rect = reach(path, scale);
    std::vector<std::uint32_t> pixels(size_t(rect.width) * size_t(rect.height));
    draw(pixels.data(), rect, AI::pointer_shape(path, 0., 1., scale), scale, wxGetApp().dark_mode());
    wxImage image(rect.width, rect.height);
    image.SetAlpha();
    unsigned char* colours = image.GetData();
    unsigned char* alphas  = image.GetAlpha();
    for (size_t i = 0; i < pixels.size(); ++i) {
        const std::uint32_t pixel = pixels[i], alpha = pixel >> 24;
        // The picture keeps its colours as they are; the pixels hold them multiplied by their alpha.
        const auto plain = [alpha](std::uint32_t part) { return (unsigned char) (alpha == 0 ? 0 : std::min<std::uint32_t>(255, part * 255 / alpha)); };
        colours[3 * i]     = plain((pixel >> 16) & 0xFF);
        colours[3 * i + 1] = plain((pixel >> 8) & 0xFF);
        colours[3 * i + 2] = plain(pixel & 0xFF);
        alphas[i]          = (unsigned char) alpha;
    }
    if (screen != nullptr)
        *screen = rect;
    return image;
#else
    (void) top, (void) from, (void) to, (void) bounds, (void) seed, (void) screen;
    return {};
#endif
}
} // namespace Slic3r::GUI
