#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <wx/colour.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/image.h>
#include <wx/stopwatch.h>
#include <wx/timer.h>
#include <wx/weakref.h>
#include <wx/window.h>
#include "slic3r/Utils/AIPointerPath.hpp"

namespace Slic3r::GUI {
// Something drawn over a part of one of the application's windows, which the window shows
// through and the mouse goes through. It belongs to that window: it lies over it and over
// nothing else, goes behind other applications with it, and never takes the keyboard.
class LayeredOverlay
{
public:
    LayeredOverlay();
    ~LayeredOverlay();
    LayeredOverlay(const LayeredOverlay&)            = delete;
    LayeredOverlay& operator=(const LayeredOverlay&) = delete;

    // One colour over a rectangle of the screen, at a strength of 0 to 255.
    void show_colour(wxWindow* top, const wxRect& screen, const wxColour& colour, int strength);
    // For a picture with its own transparency: the pixels of a rectangle of the screen to draw
    // into, row by row from the top, each 0xAARRGGBB with its colours already multiplied by its
    // alpha. Null where such a picture cannot be shown.
    std::uint32_t* canvas(wxWindow* top, const wxRect& screen);
    // Shows what was drawn into the canvas, at a strength of 0 to 255.
    void present(int strength);
    void hide();
    // What the system has for the overlay's window, for the record of a scripted run.
    nlohmann::json state() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

// The arrow that flies, once, from a button of the assistant's chat to what the button shows:
// out of the button, along an arc, to the target, where it lingers a moment and fades. The way
// it takes is rolled from a seed, so that no two flights need be alike.
class AppPointer : public wxEvtHandler
{
public:
    AppPointer();
    ~AppPointer() override;
    AppPointer(const AppPointer&)            = delete;
    AppPointer& operator=(const AppPointer&) = delete;

    // From one rectangle of the screen to another, over the window top and inside bounds. False
    // when no arrow flies: the two are too near for one, the system is set to show no
    // animations, or such a thing cannot be drawn here.
    bool fly(wxWindow* top, const wxRect& from, const wxRect& to, const wxRect& bounds, std::uint64_t seed);
    void stop();
    bool flying() const { return m_timer.IsRunning(); }
    // Told once for each flight, when the arrow has gone or was stopped: what was drawn and how
    // long it took, for the record of a scripted run.
    std::function<void(const nlohmann::json&)> on_end;

    // The arrow as it is when its head lands, all of its line drawn, and where on the screen that
    // picture belongs: for a picture of the window, which does not include the arrow's own.
    static wxImage picture(wxWindow* top, const wxRect& from, const wxRect& to, const wxRect& bounds, std::uint64_t seed, wxRect* screen);

private:
    void frame();
    void finish(bool stopped);

    LayeredOverlay              m_overlay;
    wxWeakRef<wxWindow>         m_top;
    AIPrintAssistant::PointerPath m_path;
    wxRect                      m_rect;
    std::uint64_t               m_seed   = 0;
    double                      m_scale  = 1.;
    double                      m_flight = 0.;
    double                      m_keep   = 1.;
    wxStopWatch                 m_watch;
    wxTimer                     m_timer;
    int                         m_frames = 0;
    double                      m_drawing_ms = 0.;
    nlohmann::json              m_midway;
};
} // namespace Slic3r::GUI
