#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/image.h>
#include <wx/timer.h>
#include <wx/weakref.h>
#include <wx/window.h>
#include "AIAppPointer.hpp"
#include "slic3r/Utils/AIPrintAssistantChat.hpp"

namespace Slic3r::GUI {
class Plater;
class OG_CustomCtrl;

// How the print assistant points at something in the window: softly and slowly stronger and
// weaker for a few seconds, and then gone. A setting's line is tinted by the group that draws
// it; anything else gets a veil of light over it, which follows it and lets clicks through.
// When it is told where the pointing came from, an arrow flies there from that place, once.
class AppHighlight : public wxEvtHandler
{
public:
    AppHighlight();
    ~AppHighlight() override;
    AppHighlight(const AppHighlight&)            = delete;
    AppHighlight& operator=(const AppHighlight&) = delete;

    // A veil over the whole control, or over the part of it given in its own coordinates.
    void show(wxWindow* target, const wxRect& part = {});
    // The line of a setting, tinted by its group. Drawn with the line, it cannot be beside it,
    // as a frame placed over a page that was still settling was.
    void pulse(OG_CustomCtrl* group, const std::string& opt_key);
    void hide();
    // Puts the veil where the control is now and at its strongest, or the tint at its strongest.
    void refresh();
    // Where the veil is, in screen coordinates, or the group whose line is tinted; empty while there is neither.
    wxRect shown() const { return m_rect; }
    // Whether it is a veil that shows, which a picture of the window does not include, and how
    // strong it is at its strongest, from 0 to 255, in which colour.
    bool     veiled() const { return m_target && !m_pulsed; }
    wxColour veil_colour() const;
    int      veil_strength() const;
    // The group whose line is tinted, while one is.
    wxWindow* tinted() const { return m_pulsed.get(); }
    // The window the highlighted control is in: the main one, or a dialog over it.
    wxWindow* window() const { return m_top.get(); }
    // The veil's own window as the system has it, for the record of a scripted run: whether it
    // shows, where, how strongly, and whether the mouse goes through it. Null while there is none.
    nlohmann::json veil_state() const;

    // After show or pulse: an arrow flies, once, to what is highlighted, from a button of the
    // chat (cut to what the window it scrolls in shows of it) or from a place on the screen.
    void point_from(wxWindow* button, wxWindow* within = nullptr);
    void point_from(const wxRect& screen);
    // Whether an arrow is about to leave or on its way.
    bool arrow_due() const { return m_launch.IsRunning() || m_pointer.flying(); }
    // Told when an arrow has gone or was cut short, with what was drawn: for the record of a scripted run.
    void on_arrow_end(std::function<void(const nlohmann::json&)> told) { m_pointer.on_end = std::move(told); }
    // The arrow as it is when its head lands, and where on the screen: for a picture of the
    // window, which does not include it. Not ok when there is none to draw.
    wxImage arrow_picture(wxRect* screen) const;

private:
    void   place();
    void   strength(int level);
    void   arm();
    void   launch();
    wxRect target() const;
    wxRect origin() const;
    wxRect flight_bounds() const;

    wxWeakRef<wxWindow> m_target;
    wxRect              m_part;
    // The group whose line is tinted, and the setting of that line.
    wxWeakRef<wxWindow> m_pulsed;
    std::string         m_pulse_key;
    // The window the target is in, which the veil and the arrow belong to: it may be a dialog over the main one.
    wxWeakRef<wxWindow> m_top;
    LayeredOverlay      m_veil;
    wxRect              m_rect;
    wxTimer             m_timer;
    int                 m_ticks = 0;
    // Where the arrow starts, and the arrow.
    wxWeakRef<wxWindow> m_from, m_from_clip;
    wxRect              m_from_rect;
    wxTimer             m_launch;
    int                 m_tries = 0;
    // What this pointing's arrow rolls its way from: a new one for each pointing.
    std::uint64_t       m_seed  = 0;
    AppPointer          m_pointer;
};

// Whether a step's target exists in the application as it is now, without going to it:
// {"found": true} or {"found": false, "message": why}.
nlohmann::json check_app_target(Plater& plater, const AIPrintAssistant::GuideStep& step, const std::map<std::string, wxWindow*>& own = {});
// Brings the target into sight and points at it: a setting's page is opened, in the object's
// own settings when the step names an object, and its line tinted; a tool's icon in the 3D
// view, a view's tab and a place get the veil. own are places of the caller's, by
// name. The result is check_app_target's, with "where" in words when found.
nlohmann::json show_app_target(Plater&                                  plater,
                               AppHighlight&                            highlight,
                               const AIPrintAssistant::GuideStep&       step,
                               const std::map<std::string, wxWindow*>& own = {});
} // namespace Slic3r::GUI
