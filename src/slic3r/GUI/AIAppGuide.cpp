#include "AIAppGuide.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <random>
#include <wx/glcanvas.h>
#include <wx/popupwin.h>
#include <wx/scrolwin.h>
#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#endif
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "Field.hpp"
#include "GLCanvas3D.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "Notebook.hpp"
#include "OG_CustomCtrl.hpp"
#include "ParamsPanel.hpp"
#include "Plater.hpp"
#include "PresetComboBoxes.hpp"
#include "Search.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/SideButton.hpp"
#include "Widgets/SwitchButton.hpp"
#include "wxExtensions.hpp"

namespace Slic3r::GUI {
namespace AI = AIPrintAssistant;
using json   = nlohmann::json;

namespace {
// Four slow swells, then gone.
constexpr int    PULSE_TICK_MS = 70;
constexpr double PULSE_MS      = 1600.;
constexpr int    PULSE_TICKS   = int(4 * PULSE_MS / PULSE_TICK_MS);
// The arrow leaves a beat after the highlight has appeared, and not before the page shows where
// its target is and the chat where the button is.
constexpr int LAUNCH_MS    = 60;
constexpr int LAUNCH_TRIES = 10;
constexpr int PULSE_TIMER  = 1;
constexpr int LAUNCH_TIMER = 2;

// From its strongest down to a trace of it and back, as a share of 100.
int swell(int tick)
{
    const double phase = 2. * 3.14159265358979 * tick * PULSE_TICK_MS / PULSE_MS;
    return int(std::lround(57.5 + 42.5 * std::cos(phase)));
}

// What a scrolled page does not show of a rectangle of the screen is cut off it: a highlight
// there would lie over something else.
void clip_to_page(wxWindow* window, wxRect& screen)
{
    for (auto* parent = window->GetParent(); parent != nullptr; parent = parent->GetParent())
        if (dynamic_cast<wxScrollHelper*>(parent) != nullptr) {
            screen.Intersect(wxRect(parent->ClientToScreen(wxPoint(0, 0)), parent->GetClientSize()));
            break;
        }
}
} // namespace

AppHighlight::AppHighlight() : m_timer(this, PULSE_TIMER), m_launch(this, LAUNCH_TIMER)
{
    Bind(
        wxEVT_TIMER,
        [this](wxTimerEvent&) {
            if (++m_ticks >= PULSE_TICKS) {
                hide();
                return;
            }
            if (m_pulsed) {
                static_cast<OG_CustomCtrl*>(m_pulsed.get())->set_pulse(m_pulse_key, swell(m_ticks));
                return;
            }
            if (!m_target) {
                hide();
                return;
            }
            // The control may have moved or gone: a page was scrolled, a tab was changed.
            place();
            strength(swell(m_ticks));
        },
        PULSE_TIMER);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { launch(); }, LAUNCH_TIMER);
}

AppHighlight::~AppHighlight()
{
    m_timer.Stop();
    m_launch.Stop();
}

// Light over a dark window and the accent's shade over a light one: either shows on the plain
// controls and on the teal ones alike.
wxColour AppHighlight::veil_colour() const { return wxGetApp().dark_mode() ? wxColour(255, 255, 255) : wxColour(0, 103, 91); }
int      AppHighlight::veil_strength() const { return wxGetApp().dark_mode() ? 62 : 78; }

void AppHighlight::show(wxWindow* target, const wxRect& part)
{
    hide();
    if (target == nullptr)
        return;
    auto* top = wxGetTopLevelParent(target);
    if (top == nullptr)
        return;
    m_top    = top;
    m_target = target;
    m_part   = part;
    m_ticks  = 0;
    place();
    strength(100);
    m_timer.Start(PULSE_TICK_MS);
}

void AppHighlight::pulse(OG_CustomCtrl* group, const std::string& opt_key)
{
    hide();
    if (group == nullptr)
        return;
    m_top       = wxGetTopLevelParent(group);
    m_pulsed    = group;
    m_pulse_key = opt_key;
    m_ticks     = 0;
    m_rect      = group->IsShownOnScreen() ? group->GetScreenRect() : wxRect();
    group->set_pulse(opt_key, 100);
    m_timer.Start(PULSE_TICK_MS);
}

void AppHighlight::refresh()
{
    if (m_pulsed) {
        static_cast<OG_CustomCtrl*>(m_pulsed.get())->set_pulse(m_pulse_key, 100);
        m_pulsed->Update();
    } else if (m_target) {
        place();
        strength(100);
    }
}

void AppHighlight::hide()
{
    m_launch.Stop();
    m_pointer.stop();
    m_from      = nullptr;
    m_from_clip = nullptr;
    m_from_rect = {};
    if (m_pulsed)
        static_cast<OG_CustomCtrl*>(m_pulsed.get())->set_pulse({}, 0);
    m_pulsed = nullptr;
    m_pulse_key.clear();
    m_timer.Stop();
    m_target = nullptr;
    m_part   = {};
    m_rect   = {};
    m_veil.hide();
}

void AppHighlight::place()
{
    m_rect = m_target && m_target->IsShownOnScreen() ? m_target->GetScreenRect() : wxRect();
    if (!m_rect.IsEmpty()) {
        if (!m_part.IsEmpty())
            m_rect = wxRect(m_target->ClientToScreen(m_part.GetPosition()), m_part.GetSize());
        clip_to_page(m_target, m_rect);
    }
    if (m_rect.IsEmpty())
        m_veil.hide();
}

// The veil at this share of its strongest.
void AppHighlight::strength(int level)
{
    if (m_rect.IsEmpty() || !m_top || !m_target)
        return;
    m_veil.show_colour(m_top, wxRect(m_rect).Inflate(m_target->FromDIP(2)), veil_colour(), std::clamp(veil_strength() * level / 100, 0, 255));
}

json AppHighlight::veil_state() const
{
    if (!veiled())
        return nullptr;
    json state = m_veil.state();
    if (state.is_null())
        return state;
    const wxColour colour = veil_colour();
    state["colour"]       = {colour.Red(), colour.Green(), colour.Blue()};
    return state;
}

wxRect AppHighlight::target() const
{
    if (m_pulsed) {
        // The line as its group last painted it with the tint: where the line is, not where it is
        // about to be on a page that is still settling.
        auto*        group = static_cast<OG_CustomCtrl*>(m_pulsed.get());
        const wxRect line  = group->pulse_rect();
        if (line.IsEmpty() || !group->IsShownOnScreen())
            return {};
        wxRect screen(group->ClientToScreen(line.GetPosition()), line.GetSize());
        clip_to_page(group, screen);
        return screen;
    }
    return m_target ? m_rect : wxRect();
}

wxRect AppHighlight::origin() const
{
    if (!m_from)
        return m_from_rect;
    if (!m_from->IsShownOnScreen())
        return {};
    wxRect button = m_from->GetScreenRect();
    if (m_from_clip && m_from_clip->IsShownOnScreen()) {
        const wxRect view = m_from_clip->GetScreenRect();
        wxRect       seen = button;
        seen.Intersect(view);
        if (seen.IsEmpty() && !view.IsEmpty()) {
            // Scrolled out of sight: from the edge of the chat nearest to where the button is.
            const wxPoint middle(button.x + button.width / 2, button.y + button.height / 2);
            seen = wxRect(std::clamp(middle.x, view.GetLeft() + 1, view.GetRight() - 1) - 1,
                          std::clamp(middle.y, view.GetTop() + 1, view.GetBottom() - 1) - 1, 2, 2);
        }
        button = seen;
    }
    return button;
}

// The arrow keeps inside the window its target is in and the main one, where the chat is.
wxRect AppHighlight::flight_bounds() const
{
    wxRect bounds = m_top ? m_top->GetScreenRect() : wxRect();
    if (auto* main = wxGetApp().mainframe; main != nullptr && main != m_top.get())
        bounds = bounds.IsEmpty() ? main->GetScreenRect() : bounds.Union(main->GetScreenRect());
    return bounds;
}

void AppHighlight::point_from(wxWindow* button, wxWindow* within)
{
    m_from      = button;
    m_from_clip = within;
    m_from_rect = {};
    arm();
}

void AppHighlight::point_from(const wxRect& screen)
{
    m_from      = nullptr;
    m_from_clip = nullptr;
    m_from_rect = screen;
    arm();
}

void AppHighlight::arm()
{
    m_pointer.stop();
    m_tries = 0;
    std::random_device chance;
    m_seed = (std::uint64_t(chance()) << 32) | chance();
    if (m_target || m_pulsed)
        m_launch.StartOnce(LAUNCH_MS);
}

void AppHighlight::launch()
{
    if (!m_target && !m_pulsed)
        return;
    const wxRect to = target(), from = origin();
    // A page that has only just been opened has not painted its line yet, and a card that has
    // only just been added is not laid out.
    if ((to.IsEmpty() || from.IsEmpty()) && ++m_tries < LAUNCH_TRIES) {
        m_launch.StartOnce(LAUNCH_MS);
        return;
    }
    if (!to.IsEmpty() && !from.IsEmpty() && m_top)
        m_pointer.fly(m_top, from, to, flight_bounds(), m_seed);
}

wxImage AppHighlight::arrow_picture(wxRect* screen) const
{
    const wxRect to = target(), from = origin();
    if (to.IsEmpty() || from.IsEmpty() || !m_top)
        return {};
    return AppPointer::picture(m_top, from, to, flight_bounds(), m_seed, screen);
}

namespace {
// The tools of the 3D view by the names the assistant uses: an item of the main toolbar, or a gizmo.
struct ViewTool
{
    const char*            toolbar; // nullptr for a gizmo
    GLGizmosManager::EType gizmo;
};
const std::map<std::string, ViewTool>& view_tools()
{
    using E = GLGizmosManager::EType;
    static const std::map<std::string, ViewTool> tools = {{"add_model", {"add", E::Undefined}},
                                                           {"arrange", {"arrange", E::Undefined}},
                                                           {"auto_orient", {"orient", E::Undefined}},
                                                           {"split_to_objects", {"splitobjects", E::Undefined}},
                                                           {"split_to_parts", {"splitvolumes", E::Undefined}},
                                                           {"variable_layer_height", {"layersediting", E::Undefined}},
                                                           {"assemble", {nullptr, E::Assembly}},
                                                           {"boolean", {nullptr, E::MeshBoolean}},
                                                           {"brim_ears", {nullptr, E::BrimEars}},
                                                           {"cut", {nullptr, E::Cut}},
                                                           {"lay_on_face", {nullptr, E::Flatten}},
                                                           {"measure", {nullptr, E::Measure}},
                                                           {"move", {nullptr, E::Move}},
                                                           {"paint_colors", {nullptr, E::MmSegmentation}},
                                                           {"paint_seam", {nullptr, E::Seam}},
                                                           {"paint_supports", {nullptr, E::FdmSupports}},
                                                           {"rotate", {nullptr, E::Rotate}},
                                                           {"scale", {nullptr, E::Scale}},
                                                           {"text", {nullptr, E::Emboss}}};
    return tools;
}

// Which preset a setting belongs to, as the settings tabs divide them.
std::optional<Preset::Type> setting_type(const std::string& key)
{
    const auto& bundle = *wxGetApp().preset_bundle;
    if (bundle.prints.get_edited_preset().config.has(key))
        return Preset::TYPE_PRINT;
    if (bundle.filaments.get_edited_preset().config.has(key))
        return Preset::TYPE_FILAMENT;
    if (bundle.printers.get_edited_preset().config.has(key))
        return Preset::TYPE_PRINTER;
    return std::nullopt;
}

ModelObject* find_object(Plater& plater, const std::string& object_id)
{
    for (auto* object : plater.model().objects)
        if (std::to_string(object->id().id) == object_id)
            return object;
    return nullptr;
}

void go_to_prepare(Plater& plater)
{
    wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
    plater.select_view_3D("3D");
}

// The first window of a type under a parent that a test accepts.
template<class Window, class Accept> Window* find_under(wxWindow* parent, const Accept& accept)
{
    if (parent == nullptr)
        return nullptr;
    for (auto* child : parent->GetChildren()) {
        if (auto* found = dynamic_cast<Window*>(child); found != nullptr && accept(found))
            return found;
        if (auto* found = find_under<Window>(child, accept))
            return found;
    }
    return nullptr;
}

// A place by its name: the window, after the sidebar has been brought to where it shows.
wxWindow* place_window(Plater& plater, const std::string& name, bool bring, const std::map<std::string, wxWindow*>& own)
{
    if (const auto mine = own.find(name); mine != own.end())
        return mine->second;
    auto& app = wxGetApp();
    if (name == "slice_button")
        return app.mainframe->m_slice_btn;
    if (bring)
        go_to_prepare(plater);
    if (name == "printer_preset")
        return find_under<PlaterPresetComboBox>(&plater.sidebar(), [](PlaterPresetComboBox* combo) { return combo->get_type() == Preset::TYPE_PRINTER; });
    if (name == "filament_preset") {
        auto& combos = plater.sidebar().combos_filament();
        return combos.empty() ? nullptr : static_cast<wxWindow*>(combos.front());
    }
    // The sidebar keeps these to itself: they are found by what they say.
    if (name == "flushing_volumes" || name == "color_mixing_match") {
        const wxString says = name == "flushing_volumes" ? _L("Flushing volumes") : _L("Color Mixing Match");
        return find_under<Button>(&plater.sidebar(), [&says](Button* button) { return button->GetLabel() == says; });
    }
    if (name == "color_mixing" || name == "color_mixing_add") {
        // The bar with the section's name and its buttons; the one that adds a mix is the last on it.
        auto* title = find_under<Label>(&plater.sidebar(), [](Label* label) { return label->GetLabel() == _L("Color Mixing"); });
        auto* bar   = title != nullptr ? title->GetParent() : nullptr;
        if (bar == nullptr || name == "color_mixing")
            return bar;
        ScalableButton* add = nullptr;
        for (auto* child : bar->GetChildren())
            if (auto* button = dynamic_cast<ScalableButton*>(child);
                button != nullptr && button->IsShown() && (add == nullptr || button->GetPosition().x > add->GetPosition().x))
                add = button;
        return add;
    }
    if (name == "process_preset") {
        if (bring)
            app.params_panel()->switch_to_global();
        auto* tab = app.get_tab(Preset::TYPE_PRINT);
        return tab ? static_cast<wxWindow*>(tab->get_combo_box()) : nullptr;
    }
    if (name == "objects_switch")
        return app.params_panel()->region_switch();
    if (name == "object_list") {
        // The list shows with the objects' own settings.
        if (bring)
            app.params_panel()->switch_to_object();
        return app.obj_list();
    }
    return nullptr;
}

// Where a setting is, in words: its preset or object, the page and the group.
wxString setting_where(const std::string& key, Preset::Type type, const ModelObject* object)
{
    auto where = object != nullptr   ? wxString::Format(_L("Settings of %s"), from_u8(object->name)) :
                 type == Preset::TYPE_PRINT    ? _L("Process settings") :
                 type == Preset::TYPE_FILAMENT ? _L("Filament settings") :
                                                 _L("Printer settings");
    auto& searcher = wxGetApp().sidebar().get_searcher();
    for (const char* suffix : {"", "#0"}) {
        const auto& found = searcher.get_group_and_category(std::to_string(int(type)) + ";" + key + suffix);
        if (found.category.empty())
            continue;
        where += L" › " + Tab::translate_category(found.category, type);
        if (!found.group.empty())
            where += L" › " + _(found.group);
        break;
    }
    return where;
}
} // namespace

json check_app_target(Plater& plater, const AI::GuideStep& step, const std::map<std::string, wxWindow*>& own)
{
    const auto missing = [](const std::string& why) { return json{{"found", false}, {"message", why}}; };
    if (step.kind == "setting") {
        if (print_config_def.get(step.id) == nullptr || !setting_type(step.id))
            return missing("There is no setting with the key " + step.id + ". Use a key from search_settings.");
        if (!step.object_id.empty() && find_object(plater, step.object_id) == nullptr)
            return missing("That object is not in the project. Read get_model_context for current IDs.");
        return {{"found", true}};
    }
    if (step.kind == "tool") {
        const auto tool = view_tools().find(step.id);
        if (tool == view_tools().end())
            return missing("This build has no tool of that name.");
        if (tool->second.toolbar != nullptr && plater.get_view3D_canvas3D()->get_main_toolbar_item_id(tool->second.toolbar) < 0)
            return missing("This tool is not in the toolbar of this build.");
        return {{"found", true}};
    }
    if (step.kind == "view")
        return step.id == "prepare" || step.id == "preview" ? json{{"found", true}} : missing("There is no view of that name.");
    if (step.kind == "place")
        return place_window(plater, step.id, false, own) != nullptr ? json{{"found", true}} : missing("That place is not in this window.");
    return missing(step.kind == "note" ? "A note points at nothing." : "kind is setting, tool, view or place.");
}

json show_app_target(Plater& plater, AppHighlight& highlight, const AI::GuideStep& step, const std::map<std::string, wxWindow*>& own)
{
    auto result = check_app_target(plater, step, own);
    if (!result.value("found", false))
        return result;
    auto& app = wxGetApp();
    highlight.hide();
    if (step.kind == "setting") {
        const auto type   = *setting_type(step.id);
        auto*      object = step.object_id.empty() || type != Preset::TYPE_PRINT ? nullptr : find_object(plater, step.object_id);
        Tab*       tab    = nullptr;
        if (object != nullptr) {
            // The way the application itself goes to an object's setting (NotificationManager's jump).
            go_to_prepare(plater);
            app.obj_list()->select_items({{object, nullptr}});
            app.params_panel()->switch_to_object();
            auto* own_tab = dynamic_cast<TabPrintModel*>(app.params_panel()->get_current_tab());
            if (own_tab != nullptr && own_tab->has_key(step.id))
                tab = own_tab;
            else
                object = nullptr; // not a setting an object can have: it is the preset's
        } else if (type == Preset::TYPE_PRINT)
            go_to_prepare(plater);
        std::string key = step.id;
        if (tab != nullptr)
            tab->activate_option(key, wxEmptyString);
        else {
            // The preset's page, in the sidebar for the process and in the settings window for the others.
            if (type == Preset::TYPE_PRINT)
                app.params_panel()->switch_to_global();
            tab = app.get_tab(type);
            if (tab == nullptr) {
                result = {{"found", false}, {"message", "The settings are not ready yet."}};
                return result;
            }
            tab->activate_option(key, wxEmptyString);
            if (tab->get_field(key) == nullptr) {
                // One value for each extruder: the field is the first extruder's, on a page the search knows.
                const auto& indexed = app.sidebar().get_searcher().get_group_and_category(std::to_string(int(type)) + ";" + key + "#0");
                if (!indexed.category.empty()) {
                    tab->activate_option(key + "#0", indexed.category);
                    if (tab->get_field(key + "#0") != nullptr)
                        key += "#0";
                }
            }
        }
        result["where"] = into_u8(setting_where(step.id, type, object));
        auto* field = tab->get_field(key);
        // Through a const tab: on any other, a 0 is as near to the page pointer of the other get_field.
        if (field == nullptr)
            field = static_cast<const Tab*>(tab)->get_field(key, 0);
        // Over the whole line of the setting, name and all, as the group that draws it places the
        // line. The field alone will not do: a page moves its fields into place as it paints, which
        // a page that has just been opened or scrolled has not done yet.
        // The line of the setting, name and all, tinted by the group that draws it. A frame put over
        // the line from outside was a line too low on a page that had only just been opened.
        auto* group = tab->get_custom_ctrl_with_blinking_ptr(key).first;
        if (group != nullptr && group->has_line_of(step.id))
            highlight.pulse(group, step.id);
        else if (field != nullptr && field->getWindow() != nullptr)
            highlight.show(field->getWindow());
        else {
            // The page is open; the setting is not shown on it in this mode or for this printer.
            result["framed"]  = false;
            result["message"] = "Its page is open, but the setting itself is not shown there now: it may need the advanced mode or "
                                "another setting switched on first.";
        }
        return result;
    }
    if (step.kind == "tool") {
        go_to_prepare(plater);
        const auto& tool   = view_tools().at(step.id);
        auto*       canvas = plater.get_view3D_canvas3D();
        // The icon itself, where the toolbar puts it. The view's own arrow for a highlighted tool did
        // not show: a tester pressed Show on such a step and saw nothing happen.
        const auto icon = tool.toolbar != nullptr ? canvas->main_toolbar_item_rect(tool.toolbar) : canvas->gizmo_icon_rect(tool.gizmo);
        result["where"] = into_u8(_L("Toolbar of the 3D view"));
        if (icon.IsEmpty() || canvas->get_wxglcanvas() == nullptr) {
            result["framed"]  = false;
            result["message"] = "That tool is not in the toolbar as it is now: it may need an object selected or the advanced mode.";
            return result;
        }
        highlight.show(canvas->get_wxglcanvas(), icon);
        return result;
    }
    if (step.kind == "view") {
        const bool preview = step.id == "preview";
        if (preview)
            plater.select_view_3D("Preview");
        else
            go_to_prepare(plater);
        if (auto* buttons = app.mainframe->m_tabpanel->GetBtnsListCtrl())
            highlight.show(buttons->GetPageButton(preview ? MainFrame::tpPreview : MainFrame::tp3DEditor));
        result["where"] = into_u8(preview ? _L("Preview") : _L("Prepare"));
        return result;
    }
    auto* window = place_window(plater, step.id, true, own);
    if (window == nullptr || !window->IsShownOnScreen()) {
        result["framed"]  = false;
        result["message"] = "That place is not showing in the window now.";
        return result;
    }
    highlight.show(window);
    return result;
}
} // namespace Slic3r::GUI
