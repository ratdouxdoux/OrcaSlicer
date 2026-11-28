
#include "AIPrintAssistantDialog.hpp"
#include "AIAppGuide.hpp"
#include "AIModelTools.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/split.hpp>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <wx/base64.h>
#include <wx/button.h>
#include <wx/choice.h>
#include <wx/collpane.h>
#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/dialog.h>
#include <wx/file.h>
#include <wx/filedlg.h>
#include <wx/filename.h>
#include <wx/fontenum.h>
#include <wx/glcanvas.h>
#include <wx/graphics.h>
#include <wx/image.h>
#include <wx/html/htmlwin.h>
#include <wx/html/htmlcell.h>
#include <wx/listbox.h>
#include <wx/mstream.h>
#include <wx/wrapsizer.h>
#include <wx/msgdlg.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/statline.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/timer.h>
#include <wx/weakref.h>
#include "libslic3r/AIPrintAssistant.hpp"
#include "libslic3r/AISliceTools.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/Utils/AIOpenSCAD.hpp"
#include "slic3r/Utils/AIPrintAssistantChat.hpp"
#include "slic3r/Utils/AIPrintAssistantCredentials.hpp"
#include "slic3r/Utils/AIChatMarkdown.hpp"
#include "slic3r/Utils/Http.hpp"
#include "GLCanvas3D.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "ParamsPanel.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "Selection.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#ifdef _MSW_DARK_MODE
#include "dark_mode.hpp"
#endif

namespace Slic3r::GUI {
namespace {
namespace AI = AIPrintAssistant;
using json   = nlohmann::json;
wxString    from_utf8(const std::string& text) { return wxString::FromUTF8(text.data(), text.size()); }
std::string to_utf8(const wxString& text) { return std::string(text.ToUTF8().data()); }

wxColour assistant_color(const wxColour& light) { return StateColor::darkModeColorFor(light); }

wxString model_action_label(const std::string& action)
{
    static const std::map<std::string, wxString> labels = {{"add_text", _L("Add text")},
                                                           {"edit_text", _L("Edit text")},
                                                           {"add_primitive", _L("Add shape")},
                                                           {"create_mix", _L("Create mixed filament")},
                                                           {"match_color", _L("Match a color")},
                                                           {"paint_surface", _L("Paint a surface")},
                                                           {"assign_filament", _L("Assign filament")},
                                                           {"transform", _L("Transform model")},
                                                           {"drop_to_bed", _L("Drop to bed")},
                                                           {"reset_layer_heights", _L("Reset variable layer height")},
                                                           {"duplicate", _L("Duplicate")},
                                                           {"delete", _L("Delete")},
                                                           {"rename", _L("Rename")},
                                                           {"set_part_type", _L("Change part type")},
                                                           {"add_feature_modifier", _L("Add feature modifier")},
                                                           {"set_modifier_settings", _L("Change modifier settings")},
                                                           {"split_parts", _L("Split into parts")},
                                                           {"boolean", _L("Combine shapes")},
                                                           {"simplify", _L("Simplify mesh")},
                                                           {"cut", _L("Cut model")},
                                                           {"open_editor", _L("Open model editor")},
                                                           {"native_action", _L("Edit in workspace")}};
    const auto                                   found  = labels.find(action);
    return found == labels.end() ? from_utf8(action) : found->second;
}

wxString readable_model_value(const json& value)
{
    if (value.is_string()) {
        auto text = from_utf8(value.get<std::string>());
        text.Replace("_", " ");
        return text;
    }
    if (value.is_boolean())
        return value.get<bool>() ? _L("Yes") : _L("No");
    if (value.is_array()) {
        wxString result;
        for (const auto& item : value) {
            if (!result.empty())
                result += ", ";
            result += readable_model_value(item);
        }
        return result;
    }
    return from_utf8(value.dump());
}

Button* assistant_button(wxWindow* parent, const wxString& text, bool primary = false, const wxString& icon = {})
{
    auto* button = new Button(parent, text, icon, 0, 16);
    button->SetFont(Label::Body_13);
    button->SetPaddingSize(parent->FromDIP(wxSize(10, 5)));
    button->SetMinSize(parent->FromDIP(wxSize(28, 30)));
    button->SetCornerRadius(parent->FromDIP(5));
    button->SetBorderWidth(1);
    button->SetBackgroundColor(StateColor(std::make_pair(wxColour("#F0F0F1"), int(StateColor::Disabled)),
                                          std::make_pair(wxColour(primary ? "#26A69A" : "#F1F1F1"), int(StateColor::Hovered)),
                                          std::make_pair(wxColour(primary ? "#009688" : "#FFFFFF"), int(StateColor::Normal))));
    button->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                      std::make_pair(wxColour(primary ? "#009688" : "#DBDBDB"), int(StateColor::Normal))));
    button->SetTextColor(StateColor(std::make_pair(wxColour("#6B6B6B"), int(StateColor::Disabled)),
                                    std::make_pair(wxColour(primary ? "#FEFEFE" : "#262E30"), int(StateColor::Normal))));
    return button;
}

Button* activity_button(wxWindow* parent, const wxString& text)
{
    auto* button = assistant_button(parent, text);
    button->SetCenter(false);
    button->SetFont(Label::Body_12);
    button->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                      std::make_pair(wxColour("#FFFFFF"), int(StateColor::Normal))));
    // A line of text, not a filled button: nothing behind it but the card while it is disabled.
    button->SetBackgroundColor(StateColor(std::make_pair(wxColour("#FFFFFF"), int(StateColor::Disabled)),
                                          std::make_pair(wxColour("#F1F1F1"), int(StateColor::Hovered)),
                                          std::make_pair(wxColour("#FFFFFF"), int(StateColor::Normal))));
    button->SetTextColor(StateColor(wxColour("#6B6B6A")));
    return button;
}

// A line that opens and closes what is under it. Plus and minus, because the application's
// font has no small triangles and draws nothing in their place.
wxString disclosure_label(const wxString& text, bool expanded) { return wxString(expanded ? L"\u2212  " : L"+  ") + text; }

// A setting's name as it reads away from its settings tab. The tabs print "External" under
// "Bridge" and "Outer wall" on the Speed page, which says nothing on a card.
wxString setting_title(const std::string& key, const ConfigOptionDef& def)
{
    const auto label   = _(def.full_label.empty() ? def.label : def.full_label);
    const auto names   = [&](const char* word) { return boost::icontains(def.label, word) || boost::icontains(def.full_label, word); };
    const auto with    = [&](const wxString& kind) { return kind + ": " + label; };
    if (key == "bridge_speed" || key == "internal_bridge_speed")
        return with(_L("Bridge speed"));
    if (boost::starts_with(key, "overhang_") && boost::ends_with(key, "_speed"))
        return with(_L("Overhang speed"));
    if (boost::ends_with(key, "_speed") && !names("speed"))
        return with(_L("Speed"));
    if (boost::ends_with(key, "_line_width") && !names("width"))
        return with(_L("Line width"));
    if (boost::ends_with(key, "_acceleration") && !names("accel"))
        return with(_L("Acceleration"));
    if (boost::ends_with(key, "_jerk") && !names("jerk"))
        return with(_L("Jerk"));
    return label;
}

// The endpoint shown in settings. The company gateway also says where its keys come from.
wxString endpoint_label(AI::Provider provider)
{
    auto text = from_utf8(AI::provider_info(provider).endpoint);
    if (provider == AI::Provider::Gateway)
        text += "\n" + _L("Company network only. For a key, sign in at sso.s.com, open ai-gateway, subscribe to the basic plan and "
                          "create an API key.");
    return text;
}

// The fixed-width font for code and tables: Consolas where it is installed
// (Windows), otherwise the platform's own teletype face.
wxFont code_font()
{
    static const bool consolas = wxFontEnumerator::IsValidFacename("Consolas");
    auto              info     = wxFontInfo(Label::Body_14.GetPointSize()).Family(wxFONTFAMILY_TELETYPE);
    return wxFont(consolas ? info.FaceName("Consolas") : info);
}

// Everything about each changed setting, for whoever opens the details: its key, the
// stored values, the reason the assistant gave with what it rests on, the effect it
// expects and what the slicer says the setting does.
wxString change_list(const AI::Context& context, const AI::Proposal& proposal, const t_config_option_keys& keys)
{
    wxString text;
    for (const auto& key : keys) {
        const auto* def = print_config_def.get(key);
        // A paragraph per setting, not a list: a list's indent costs a narrow sidebar a quarter of its width.
        text += wxString::Format("**%s** (`%s`): %s  ->  %s\n", setting_title(key, *def), from_utf8(key),
                                 from_utf8(AI::setting_value(context.effective, key).dump()),
                                 from_utf8(AI::setting_value(proposal.changes, key).dump()));
        if (const auto note = proposal.notes.find(key); note != proposal.notes.end()) {
            const auto impact = note->second.impact == "small" ? _L("small") : note->second.impact == "large" ? _L("large") : _L("medium");
            text += wxString::Format(_L("Why: %s"), from_utf8(note->second.why)) + "\n";
            if (!note->second.reference.empty())
                text += wxString::Format(_L("Based on: %s"), from_utf8(note->second.basis + ", " + note->second.reference)) + "\n";
            text += wxString::Format(_L("Expected effect: %s"), impact) + "\n";
        }
        auto about = _(def->tooltip).BeforeFirst('\n');
        if (about.length() > 400)
            about = about.Left(397) + "...";
        if (!about.empty())
            text += wxString::Format(_L("What it does: %s"), about) + "\n";
        text += "\n";
    }
    return text;
}

// A number as a person writes it: no trailing zeros, at most three decimals.
wxString plain_number(double value)
{
    auto text = wxString::Format("%.3f", value);
    while (text.EndsWith("0"))
        text.RemoveLast();
    if (text.EndsWith("."))
        text.RemoveLast();
    return text == "-0" ? wxString("0") : text;
}

// A setting's value as the settings tabs show it: On and Off, the name of a
// choice, a number with its unit. The stored form stays in the card's details.
wxString readable_setting_value(const ConfigOptionDef& def, const json& value)
{
    if (value.is_null())
        return L"—";
    if (value.is_array()) {
        std::vector<wxString> items;
        for (const auto& item : value)
            items.push_back(readable_setting_value(def, item));
        if (items.empty())
            return L"—";
        // One value per extruder reads as one value while they agree.
        if (std::all_of(items.begin(), items.end(), [&](const wxString& item) { return item == items.front(); }))
            return items.front();
        wxString joined;
        for (const auto& item : items)
            joined += (joined.empty() ? wxString() : wxString(", ")) + item;
        return joined;
    }
    if (value.is_boolean())
        return value.get<bool>() ? _L("On") : _L("Off");
    if (value.is_number()) {
        auto text = plain_number(value.get<double>());
        if (def.type == coPercent || def.type == coPercents)
            return text + "%";
        // "mm/s or %": a plain number is in the first of the two.
        auto unit = _(def.sidetext);
        if (const auto either = def.sidetext.find(" or %"); either != std::string::npos)
            unit = from_utf8(def.sidetext.substr(0, either));
        // A unit is a few characters; a longer side text is a remark.
        if (!unit.empty() && unit.length() <= 6 && unit.Find(' ') == wxNOT_FOUND)
            text += (unit == "%" || unit == L"°" ? wxString() : wxString(" ")) + unit;
        return text;
    }
    if (value.is_string()) {
        const auto stored = value.get<std::string>();
        for (size_t i = 0; i < def.enum_values.size() && i < def.enum_labels.size(); ++i)
            if (def.enum_values[i] == stored)
                return _(def.enum_labels[i]);
        auto text = from_utf8(stored);
        return text.length() > 48 ? text.Left(45) + "..." : text;
    }
    return from_utf8(value.dump());
}

// The heights a feature spans, or the one height it lies at.
wxString level_range(double from, double to)
{
    return std::abs(to - from) < 0.05 ? plain_number(std::round(from * 10.) / 10.) :
                                        plain_number(std::round(from * 10.) / 10.) + L"–" + plain_number(std::round(to * 10.) / 10.);
}

// A print time as hours and minutes; under an hour, minutes, and under a minute, seconds.
wxString duration_text(double seconds)
{
    const long total = std::lround(std::abs(seconds));
    if (total < 60)
        return wxString::Format(_L("%d s"), int(total));
    const long minutes = std::lround(total / 60.);
    if (minutes < 60)
        return wxString::Format(_L("%d min"), int(minutes));
    return wxString::Format(_L("%d h %02d m"), int(minutes / 60), int(minutes % 60));
}

// A value shown as a small rounded tag: the new value of a setting.
class ValueTag : public wxWindow
{
public:
    ValueTag(wxWindow* parent, const wxString& text) : wxWindow(parent, wxID_ANY), m_text(text)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetFont(Label::Head_13);
        wxClientDC dc(this);
        dc.SetFont(GetFont());
        const auto size = dc.GetTextExtent(m_text);
        SetMinSize(wxSize(size.x + FromDIP(16), size.y + FromDIP(6)));
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
            dc.Clear();
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(assistant_color(wxColour("#BFE1DE"))));
            dc.DrawRoundedRectangle(GetClientRect(), FromDIP(4));
            dc.SetFont(GetFont());
            dc.SetTextForeground(assistant_color(wxColour("#262E30")));
            const auto size = dc.GetTextExtent(m_text);
            dc.DrawText(m_text, (GetClientSize().x - size.x) / 2, (GetClientSize().y - size.y) / 2);
        });
    }

private:
    wxString m_text;
};

// The colours a decision's places are marked in, on the model and on the options: apart from
// each other and from the accent, and visible on a model of any filament colour.
const std::array<const char*, 6> MARK_COLOURS = {"#FF3DA5", "#2F8CFF", "#FFC400", "#22C55E", "#FF7A1A", "#9B5CFF"};

// A row of small discs in the colours of the places an option is about.
class ColourDots : public wxWindow
{
public:
    ColourDots(wxWindow* parent, std::vector<wxColour> colours) : wxWindow(parent, wxID_ANY), m_colours(std::move(colours))
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        const int size = FromDIP(11), gap = FromDIP(4);
        SetMinSize(wxSize(int(m_colours.size()) * (size + gap), size + FromDIP(2)));
        Bind(wxEVT_PAINT, [this, size, gap](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            dc.SetBackground(wxBrush(GetBackgroundColour()));
            dc.Clear();
            std::unique_ptr<wxGraphicsContext> smooth(wxGraphicsContext::Create(dc));
            for (size_t i = 0; i < m_colours.size(); ++i) {
                const int x = int(i) * (size + gap), y = (GetClientSize().y - size) / 2;
                if (smooth) {
                    smooth->SetPen(*wxTRANSPARENT_PEN);
                    smooth->SetBrush(wxBrush(m_colours[i]));
                    smooth->DrawEllipse(x, y, size, size);
                } else {
                    dc.SetPen(*wxTRANSPARENT_PEN);
                    dc.SetBrush(wxBrush(m_colours[i]));
                    dc.DrawEllipse(x, y, size, size);
                }
            }
        });
    }

private:
    std::vector<wxColour> m_colours;
};

// Edit scopes in the order of the scope combo box. Printer settings have no
// edit scope: the assistant never changes them.
wxString scope_label(AI::Scope scope)
{
    switch (scope) {
    case AI::Scope::Process: return _L("Global process");
    case AI::Scope::Filament: return _L("Global filament");
    default: return _L("Object");
    }
}

constexpr const char* PROJECT_EDITED_EVENT =
    "[Application event] The project changed outside the assistant, so the live preview ended. Its changes and the user's edits are "
    "both kept and are now the starting point; Apply, Dismiss and Revert no longer cover them. Read fresh context before proposing "
    "more changes.";

struct RequestResult
{
    std::atomic<bool> cancelled{false};
    std::mutex        mutex;
    bool              done   = false;
    unsigned          status = 0;
    std::string       body, error, headers;
};

class AIPrintAssistantPanel final : public wxPanel
{
public:
    AIPrintAssistantPanel(wxWindow* parent, Plater* plater, std::function<void()> close);
    ~AIPrintAssistantPanel() override { cancel_request(); }
    void update_theme();
    void run_script(const std::string& path);
    void suspend()
    {
        if (busy()) {
            cancel_request();
            add_message(_L("Stopped"), _L("The request was cancelled."));
        }
    }

private:
    Plater*                     m_plater;
    wxTimer                     m_timer;
    wxScrolledWindow*           m_body       = nullptr;
    wxBoxSizer*                 m_messages   = nullptr;
    ComboBox*                   m_scope      = nullptr;
    wxTextCtrl*                 m_prompt     = nullptr;
    Label*                      m_status     = nullptr;
    Label*                      m_connection = nullptr;
    Button *                    m_send = nullptr, *m_stop = nullptr, *m_settings = nullptr, *m_new = nullptr;
    Button *                    m_add_images = nullptr, *m_remove_image = nullptr, *m_apply = nullptr, *m_revert = nullptr;
    Button *                    m_dismiss = nullptr, *m_native_apply = nullptr;
    wxPanel*                    m_preview_bar   = nullptr;
    Label*                      m_preview_label = nullptr;
    wxPanel*                    m_welcome       = nullptr;
    StaticBox*                  m_composer      = nullptr;
    wxPanel*                    m_attachments   = nullptr;
    wxListBox*                  m_image_list    = nullptr;
    wxStaticBitmap*             m_image_preview = nullptr;
    std::vector<AI::ImageInput> m_images, m_turn_images;
    std::vector<wxBitmap>       m_thumbnails;
    AI::Provider                m_provider = AI::DEFAULT_PROVIDER;
    std::string                 m_key, m_model = AI::provider_info(AI::DEFAULT_PROVIDER).default_model;
    json                        m_history = json::array();
    struct TextBlock
    {
        wxHtmlWindow* label;
        wxString      text;
        wxString      rendered;
        int           width = -1;
        bool          muted = false; // supporting text, in the colour of a caption
        wxColour      fill;          // the light-theme background of the box it is in, when not its parent's
        int           inset = 0;     // what stands beside it on its line, which its width leaves room for
    };
    std::vector<TextBlock> m_texts;
    wxHtmlWindow*          m_stream_text = nullptr;
    wxPanel*               m_stream_card = nullptr;
    struct Activity
    {
        wxPanel *panel = nullptr, *content = nullptr;
        Button*  toggle = nullptr;
        Label*   status = nullptr;
        wxString title;
        int      tools = 0, errors = 0;
        bool     has_updates = false;
    };
    std::shared_ptr<Activity>         m_activity;
    wxString                          m_tool_summary;
    std::shared_ptr<RequestResult>    m_result;
    Http::Ptr                         m_request;
    std::unique_ptr<AI::ChatStream>   m_stream;
    size_t                            m_consumed = 0;
    int                               m_rounds   = 0;
    std::chrono::steady_clock::time_point m_request_since;
    // A busy or dropped request is sent again after a pause, up to MAX_RETRIES times per round.
    int                                                  m_attempt = 0;
    std::optional<std::chrono::steady_clock::time_point> m_retry_at;
    wxString                                             m_retry_reason;
    std::optional<AI::Context>        m_pending;
    // Tool calls of the current response, run in order. slice_plate pauses the
    // queue until the native slice finishes.
    std::deque<AI::ChatToolCall> m_tool_queue;
    struct SliceWait
    {
        AI::ChatToolCall                      call;
        int                                   plate   = -1;
        bool                                  started = false;
        std::chrono::steady_clock::time_point since;
    };
    std::optional<SliceWait> m_slice;
    // A tool call paused on a question to the user: request_edit_scope,
    // propose_settings when it would change settings that normally keep their
    // defaults, and ask_user. The queue resumes when they press a button on the card.
    struct Confirmation
    {
        AI::ChatToolCall call;
        // Carries out the choice, the index of the button pressed, and returns the tool result; note is shown on the card.
        std::function<json(size_t choice, wxString& note)> answer;
        json                                               stopped; // The result if the user stops the assistant instead.
        std::vector<wxWeakRef<Button>>                     buttons;
        // The boxes of a decision's options, each of which is a button; serial tells this
        // question from an earlier one whose boxes are still in the transcript.
        std::vector<wxWeakRef<StaticBox>>                  options;
        size_t                                             serial = 0;
        // The option whose box is selected, and the button that answers with it.
        std::optional<size_t>                              selected;
        wxWeakRef<Button>                                  confirm;
        // The marks drawn on the model for each option, by their place among the marks, and
        // whether each mark faces down.
        std::vector<std::vector<size_t>>                   marks;
        std::vector<char>                                  undersides;
        wxWeakRef<Label>                                   outcome;
    };
    std::optional<Confirmation> m_confirmation;
    size_t                      m_confirmations = 0;
    // get_model_features pauses the queue while detection runs on a worker thread.
    struct FeaturesWait
    {
        AI::ChatToolCall                      call;
        std::unique_ptr<AIFeatureDetection>   run;
        std::chrono::steady_clock::time_point since;
    };
    std::optional<FeaturesWait> m_features;
    // generate_model pauses the queue while OpenSCAD runs on a worker thread.
    struct GenerationWait
    {
        AI::ChatToolCall                      call;
        AI::GenerateModelRequest              request;
        std::string                           volume_id; // The generated part to rebuild; empty for a new object.
        std::unique_ptr<AI::OpenSCADRun>      run;
        std::chrono::steady_clock::time_point since;
    };
    std::optional<GenerationWait> m_generation;
    // A generated model goes straight onto the plate. Its card's Discard removes
    // it, or restores the version a rebuild replaced, while the mesh is unchanged.
    struct GeneratedCard
    {
        std::string                 object_id, volume_id, name;
        std::uint64_t               mesh = 0;
        std::optional<TriangleMesh> previous_mesh;
        AI::GeneratedModels::Source previous;
        wxWeakRef<Button>           discard;
        wxWeakRef<Label>            outcome;
        bool                        active = true;
    };
    std::vector<std::shared_ptr<GeneratedCard>> m_generated;
    std::optional<AI::ModelOperation>           m_model_operation;
    std::unique_ptr<AI::LivePreview>  m_preview;
    // The model context ids the assistant read and only its own edits have made old, and the
    // settings context ids likewise, each with the object it was read for.
    AI::HeldContexts                  m_held_contexts, m_held_settings;
    // The pieces of the project when the assistant last read or changed it: what the log names
    // as changed when an id is refused.
    AI::ContextParts                  m_known_parts;
    // What a refusal adds to its tool result.
    json                              m_refusal;
    // A preview ended by manual edits; reported to the provider with the next message.
    bool                              m_project_edited = false;
    bool                              m_jump_to_end    = false; // The next layout scrolls to the newest message, wherever the view is.
    // Shared presets the user agreed to edit in this conversation: scope and preset name.
    std::set<std::pair<AI::Scope, std::string>> m_agreed_presets;
    // What the assistant changed in this conversation, for the developer tools' export.
    json m_change_record = json::array();
    json                              m_last_tool_result;
    // The first and the latest slice seen of each plate in this conversation: what a new slice is compared with.
    std::map<int, json>               m_first_slices, m_last_slices;
    // The slice a turn started from, and the card that shows what the turn's changes cost against it.
    std::optional<json>               m_turn_slice;
    wxWeakRef<wxPanel>                m_cost_card;
    // The settings card of the turn in progress. Later changes in the same turn are folded into it,
    // so a setting that was tried and put back does not read as two changes.
    struct TurnSettings
    {
        struct Row
        {
            json     before, after;
            wxString why, effect;
        };
        wxWeakRef<wxPanel>         card;
        std::string                target; // the scope and object the card is for
        std::string                object_id; // the object whose own settings these are; empty for a preset's
        wxString                   where;
        std::vector<std::string>   keys; // in the order first changed
        std::map<std::string, Row> rows;
        wxString                   details; // every step, for whoever opens the details
    };
    std::optional<TurnSettings>       m_turn_settings;
    // What points at a control of the application, for the locate buttons and the steps of show_in_app.
    AppHighlight                      m_highlight;
    // The latest feature report, for the measurements a decision card can show.
    json                              m_last_features;
    // The lines that open a card's details, for a scripted run that pictures them open.
    std::vector<wxWeakRef<Button>>    m_detail_toggles;
    // A conversation run from a file, for testing the assistant without a person at the keyboard:
    // the model to load, the prompt of each turn, the buttons to press on its cards, and where the
    // record of the run goes. The record lists every tool call, card and message, and which piece
    // of the project changed during each call and between calls.
    struct ScriptRun
    {
        json                                  script;
        size_t                                turn = 0, answer = 0;
        bool                                  loaded = false, sent = false, stepping = false, has_parts = false;
        // A turn given as tool calls runs them in order without a provider: the same calls every time.
        bool                                  replaying = false;
        size_t                                call      = 0;
        size_t                                guides    = 0; // the cards of show_in_app so far, for naming their pictures
        std::string                           model_id; // the model context id last given to the assistant
        std::vector<std::string>              buttons; // of the card that is waiting
        json                                  events = json::array();
        AI::ContextParts                      parts;   // the project at the last look
        std::string                           project; // and its id
        std::chrono::steady_clock::time_point since, step_since, next_at;
    };
    struct ScriptTimer : wxTimer
    {
        std::function<void()> tick;
        void                  Notify() override
        {
            if (tick)
                tick();
        }
    };
    std::optional<ScriptRun> m_script;
    ScriptTimer              m_script_timer;
    wxPoint                           m_resize_start;
    int                               m_resize_width   = 0;
    bool                              m_layout_pending = false;
    int                               m_body_width     = -1;
    struct ThemeBinding
    {
        wxWeakRef<wxWindow> window;
        wxColour            background, foreground;
    };
    std::vector<ThemeBinding> m_theme_bindings;

    void style_window(wxWindow* window, const wxColour& background = wxColour("#FFFFFF"), const wxColour& foreground = wxColour("#262E30"));
    Label*        add_label(wxWindow* parent, const wxString& text, const wxFont& font, bool muted = false);
    wxPanel*      add_card(const wxString& title, bool user = false);
    wxHtmlWindow* add_text(wxWindow* parent, const wxString& text, bool muted = false);
    // A line that opens what an expert wants to see and a beginner can leave closed.
    void          add_details(wxWindow* card, const wxString& title, std::function<void(wxPanel*)> fill);
    void          add_rule(wxWindow* card);
    void          add_setting_row(wxWindow* card, const wxString& name, const wxString& before, const wxString& after, const wxString& why,
                                  const wxString& effect, std::function<void(wxWindow*)> locate = {});
    void          forget_texts(wxWindow* parent);
    // The card with what the turn's changes cost: time, filament and printed height before and after.
    void          show_cost(const json& before, const json& after);
    void          show_turn_settings();
    wxString      measurements_text() const;
    void          add_message(const wxString& title, const wxString& text);
    void          set_text(wxHtmlWindow* label, const wxString& text);
    void          layout_chat(bool scroll = true);
    void          begin_activity();
    void          update_activity(const wxString& status);
    void          refresh_activity(const std::shared_ptr<Activity>& activity);
    void          finish_activity(const wxString& status, bool hide_empty = false);
    void          render_stream();
    void          add_tool_card(const AI::ChatToolCall& call, const json& result, bool error);
    void          settings();
    void          new_chat();
    void          set_busy(bool busy);
    void          show_error(const std::exception& error);
    void          request_proposal();
    void          start_request(bool retry = false);
    void          poll_request();
    bool          schedule_retry(bool retryable, const std::string& headers, const wxString& reason);
    void          poll_retry();
    bool          busy() const { return m_result || m_slice || m_confirmation || m_features || m_generation || m_retry_at; }
    void          run_tools();
    void          record_tool_result(const AI::ChatToolCall& call, json result, bool failed, const std::vector<AI::ImageInput>& images = {});
    bool          start_slice(const AI::ChatToolCall& call);
    void          poll_slice();
    void          ask(Confirmation                 confirmation,
                      const wxString&              title,
                      const std::vector<wxString>& texts,
                      const std::vector<wxString>& buttons,
                      const wxString&              status);
    void          answer_confirmation(size_t choice);
    void          select_option(size_t serial, size_t option);
    // Pointing at things in the application's window: one target, and the card of show_in_app.
    // from is the button that asked, where the arrow to the target starts; a link in a reply has
    // no button and gives the place on the screen instead.
    json          point_at(const AI::GuideStep& step, wxWindow* from = nullptr, const wxRect& from_place = {});
    void          paint_arrow(wxDC& dc, const wxPoint& origin);
    json          show_guide(const AI::ChatToolCall& call);
    // The marks on the model: which to show at full strength, and taking them away.
    void          show_marks(const std::vector<size_t>& which, bool turn_view);
    void          clear_marks();
    void          paint_option(StaticBox* box, bool selected);
    bool          ask_user(const AI::ChatToolCall& call);
    bool          request_scope(const AI::ChatToolCall& call);
    bool          request_defaults(const AI::ChatToolCall& call, const AI::Proposal& proposal);
    bool          start_features(const AI::ChatToolCall& call);
    json          features_result(AIFeatureDetection& detection);
    void          poll_features();
    void          start_generation(const AI::ChatToolCall& call);
    void          poll_generation();
    json          import_generated(const GenerationWait& wait, AI::OpenSCADRun::Result&& outcome, std::vector<AI::ImageInput>& images);
    void          discard_generated(const std::shared_ptr<GeneratedCard>& card);
    void          commit_generated(AI::PreparedModelEdit&& edit, const std::string& snapshot);
    void          abandon_tools();
    void          cancel_request(const wxString& status = _L("Stopped"));
    AI::Scope     selected_scope() const;
    Tab*          target_tab() const;
    AI::Context   current_context(ModelObject** object = nullptr, const std::string& object_id = {}, bool inspect = false);
    void          invalidate_proposal();
    void          add_images();
    void          remove_image();
    void          preview_image();
    void          display_proposal(AI::Proposal proposal, const t_config_option_keys& confirmed_defaults = {});
    void          check_change_notes(const AI::Proposal& proposal) const;
    void          begin_preview();
    void          end_preview_if_edited();
    void          record_preview();
    void          update_preview();
    void          accept_preview();
    bool          restore_preview(bool notify = true);
    void          display_model_operation(AI::ModelOperation operation);
    void          apply_model_operation();
    void          validate_preset_candidate(const DynamicPrintConfig& config);
    void          commit_preset(DynamicPrintConfig config);
    void          commit(ModelObject& object, DynamicPrintConfig config, const wxString& description);
    void          refresh_config_ui(ModelObject& object);
    void          export_context();
    void          import_proposal();
    void          record_change(json entry);
    void          note_slice(json& result);
    void          mark_change_record(const char* outcome);
    void          export_change_record();
    void          script_tick();
    void          script_event(json event);
    void          script_look(const std::string& when);
    void          finish_script(const std::string& status);
    // A picture of the window a control was pointed at in, with the highlight drawn where it is.
    bool          save_pointing(const std::string& path);
    int           save_screenshots(const std::string& prefix, bool end_only = false);
    void          replay_next();
    // The project's id, with or without the selection, noted in a recorded run that asks for it.
    std::string   project_id(bool selection, const char* where);
    // The same without the selection, keeping the project's pieces for the day an id is refused.
    std::string   note_project(const char* where);
    void          hold_settings_context(const std::string& project);
    void          renew_settings_context(AI::Proposal& proposal);
};

void AIPrintAssistantPanel::style_window(wxWindow* window, const wxColour& background, const wxColour& foreground)
{
    m_theme_bindings.push_back({window, background, foreground});
    window->SetBackgroundColour(assistant_color(background));
    window->SetForegroundColour(assistant_color(foreground));
#ifdef _MSW_DARK_MODE
    if (dynamic_cast<wxScrollHelper*>(window) || dynamic_cast<wxTextCtrl*>(window) || dynamic_cast<wxListBox*>(window))
        NppDarkMode::SetDarkExplorerTheme(window->GetHWND());
#endif
}

Label* AIPrintAssistantPanel::add_label(wxWindow* parent, const wxString& text, const wxFont& font, bool muted)
{
    auto*      label      = new Label(parent, font, text);
    const auto background = parent->GetBackgroundColour();
    style_window(label, wxGetApp().dark_mode() ? StateColor::lightModeColorFor(background) : background,
                 wxColour(muted ? "#6B6B6A" : "#262E30"));
    return label;
}

void AIPrintAssistantPanel::update_theme()
{
    m_theme_bindings.erase(std::remove_if(m_theme_bindings.begin(), m_theme_bindings.end(),
                                          [](const ThemeBinding& item) { return !item.window; }),
                           m_theme_bindings.end());
    for (const auto& item : m_theme_bindings) {
        item.window->SetBackgroundColour(assistant_color(item.background));
        item.window->SetForegroundColour(assistant_color(item.foreground));
#ifdef _MSW_DARK_MODE
        if (dynamic_cast<wxScrollHelper*>(item.window.get()) || dynamic_cast<wxTextCtrl*>(item.window.get()) ||
            dynamic_cast<wxListBox*>(item.window.get()))
            NppDarkMode::SetDarkExplorerTheme(item.window->GetHWND());
#endif
        item.window->Refresh();
    }
    for (auto& block : m_texts)
        block.width = -1;
    layout_chat(false);
    Refresh();
}

AIPrintAssistantPanel::AIPrintAssistantPanel(wxWindow* parent, Plater* plater, std::function<void()> close)
    : wxPanel(parent), m_plater(plater), m_timer(this)
{
    auto&      config   = *wxGetApp().app_config;
    const auto recorded = config.get("ai_print_assistant", "provider");
    for (const auto provider : AI::PROVIDERS)
        if (recorded == AI::provider_id(provider))
            m_provider = provider;
    // The settings file is shared by every running copy of the slicer, and each
    // writes its whole copy back, so another copy can drop what was saved here.
    // The keys are in the OS store and survive that: look there before deciding
    // that nothing was set up.
    if (recorded.empty())
        for (const auto provider : AI::PROVIDERS)
            if (!AI::find_api_key(provider, data_dir()).value_or("").empty()) {
                m_provider = provider;
                break;
            }
    const std::string id = AI::provider_id(m_provider);
    m_model              = config.get("ai_print_assistant", "model_" + id);
    if (m_model.empty())
        m_model = AI::provider_info(m_provider).default_model;
    std::string credential_error;
    if (config.get("ai_print_assistant", "key_saved_" + id) == "1") {
        try {
            m_key = AI::load_api_key(m_provider, data_dir());
        } catch (const std::exception& error) {
            credential_error = error.what();
        }
    } else if (auto key = AI::find_api_key(m_provider, data_dir()); key && !key->empty()) {
        m_key = std::move(*key);
        config.set("ai_print_assistant", "provider", id);
        config.set("ai_print_assistant", "key_saved_" + id, std::string("1"));
    }
    SetFont(Label::Body_14);
    SetMinSize(FromDIP(wxSize(400, -1)));
    style_window(this);
    auto* outer = new wxBoxSizer(wxHORIZONTAL);
    auto* grip  = new wxPanel(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(4, -1)));
    style_window(grip, wxColour("#EEEEEE"));
    grip->SetCursor(wxCursor(wxCURSOR_SIZEWE));
    outer->Add(grip, 0, wxEXPAND);
    auto* root = new wxBoxSizer(wxVERTICAL);
    outer->Add(root, 1, wxEXPAND);
    SetSizer(outer);
    grip->Bind(wxEVT_LEFT_DOWN, [this, grip](wxMouseEvent& event) {
        m_resize_start = grip->ClientToScreen(event.GetPosition());
        m_resize_width = GetSize().x;
        grip->CaptureMouse();
    });
    grip->Bind(wxEVT_MOTION, [this, grip](wxMouseEvent& event) {
        if (grip->HasCapture() && event.Dragging()) {
            int width = std::clamp(m_resize_width + m_resize_start.x - grip->ClientToScreen(event.GetPosition()).x, FromDIP(340),
                                   std::max(FromDIP(340), GetParent()->GetClientSize().x * 2 / 3));
            SetMinSize(wxSize(width, -1));
            GetParent()->Layout();
            layout_chat(false);
        }
    });
    grip->Bind(wxEVT_LEFT_UP, [grip](wxMouseEvent&) {
        if (grip->HasCapture())
            grip->ReleaseMouse();
    });
    grip->Bind(wxEVT_MOUSE_CAPTURE_LOST, [](wxMouseCaptureLostEvent&) {});

    auto* header = new wxBoxSizer(wxHORIZONTAL);
    header->Add(add_label(this, _L("Assistant"), Label::Head_16), 1, wxALIGN_CENTER_VERTICAL);
    m_new = assistant_button(this, _L("New chat"));
    m_new->SetToolTip(_L("Start a new conversation"));
    m_settings = assistant_button(this, wxEmptyString, false, "settings");
    m_settings->SetName(_L("Assistant settings"));
    m_settings->SetToolTip(_L("Assistant settings"));
    auto* hide = assistant_button(this, wxString::FromUTF8("\xC3\x97"));
    hide->SetName(_L("Hide assistant"));
    hide->SetToolTip(_L("Hide assistant"));
    header->Add(m_new, 0, wxRIGHT, FromDIP(6));
    header->Add(m_settings, 0, wxRIGHT, FromDIP(6));
    header->Add(hide);
    root->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    m_connection = add_label(this,
                             from_utf8(AI::provider_info(m_provider).name) +
                                 (m_key.empty() ? _L("  /  Set up in Settings") : _L("  /  Ready")),
                             Label::Body_11, true);
    m_connection->SetToolTip(from_utf8(m_model));
    root->Add(m_connection, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    root->AddSpacer(FromDIP(12));
    auto* separator = new wxPanel(this, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(-1, 1)));
    style_window(separator, wxColour("#EEEEEE"));
    root->Add(separator, 0, wxEXPAND);

    m_body = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    style_window(m_body);
    m_body->SetScrollRate(0, FromDIP(12));
    m_messages = new wxBoxSizer(wxVERTICAL);
    m_body->SetSizer(m_messages);
    root->Add(m_body, 1, wxEXPAND);

    // A single persistent action bar owns the complete preview, not each step.
    m_preview_bar = new wxPanel(this);
    style_window(m_preview_bar, wxColour("#F8F8F8"));
    auto* preview_layout = new wxBoxSizer(wxVERTICAL);
    m_preview_bar->SetSizer(preview_layout);
    m_preview_label = add_label(m_preview_bar, _L("Live preview"), Label::Body_12);
    preview_layout->Add(m_preview_label, 0, wxEXPAND | wxALL, FromDIP(8));
    auto* preview_actions = new wxBoxSizer(wxHORIZONTAL);
    m_apply               = assistant_button(m_preview_bar, _L("Apply changes"), true);
    m_dismiss             = assistant_button(m_preview_bar, _L("Dismiss"));
    m_revert              = assistant_button(m_preview_bar, _L("Revert changes"));
    preview_actions->Add(m_apply, 0, wxRIGHT, FromDIP(6));
    preview_actions->Add(m_dismiss, 0, wxRIGHT, FromDIP(6));
    preview_actions->Add(m_revert);
    preview_layout->Add(preview_actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(8));
    root->Add(m_preview_bar, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    m_preview_bar->Hide();
    m_apply->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { accept_preview(); });
    m_dismiss->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { restore_preview(); });
    m_revert->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { restore_preview(); });

    // One bordered composer contains the attachment tray, text entry and actions.
    m_composer = new StaticBox(this);
    m_composer->SetCornerRadius(FromDIP(8));
    m_composer->SetBackgroundColor(StateColor(wxColour("#FFFFFF")));
    m_composer->SetBorderColor(StateColor(std::make_pair(wxColour("#009688"), int(StateColor::Focused)),
                                          std::make_pair(wxColour("#DBDBDB"), int(StateColor::Normal))));
    auto* input = new wxBoxSizer(wxVERTICAL);
    m_composer->SetSizer(input);
    root->Add(m_composer, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(12));

    m_attachments = new wxPanel(m_composer);
    style_window(m_attachments);
    auto* attachments = new wxBoxSizer(wxHORIZONTAL);
    m_image_list      = new wxListBox(m_attachments, wxID_ANY, wxDefaultPosition, FromDIP(wxSize(100, 54)), 0, nullptr, wxBORDER_NONE);
    m_image_list->SetFont(Label::Body_12);
    style_window(m_image_list);
    m_image_preview = new wxStaticBitmap(m_attachments, wxID_ANY, wxNullBitmap, wxDefaultPosition, FromDIP(wxSize(80, 54)));
    m_remove_image  = assistant_button(m_attachments, _L("Remove"));
    attachments->Add(m_image_preview, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(8));
    attachments->Add(m_image_list, 1, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    attachments->Add(m_remove_image, 0, wxALIGN_CENTER_VERTICAL);
    m_attachments->SetSizer(attachments);
    m_attachments->Hide();
    input->Add(m_attachments, 0, wxEXPAND | wxALL, FromDIP(10));

    // Use a normal label: Windows' native multiline editor does not paint cue banners.
    auto* prompt_label = add_label(m_composer, _L("Ask about your print"), Label::Body_12, true);
    input->Add(prompt_label, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    m_prompt = new wxTextCtrl(m_composer, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(-1, 60)),
                              wxTE_MULTILINE | wxBORDER_NONE);
    m_prompt->SetFont(Label::Body_14);
    style_window(m_prompt);
    m_prompt->SetName(_L("Message the print assistant"));
    input->Add(m_prompt, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));

    auto* compose = new wxBoxSizer(wxHORIZONTAL);
    m_add_images  = assistant_button(m_composer, _L("+ Images"));
    m_add_images->SetToolTip(_L("Attach PNG or JPEG images"));
    compose->Add(m_add_images, 0, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    m_scope = new ComboBox(m_composer, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(130, 30)), 0, nullptr, wxCB_READONLY);
    m_scope->SetFont(Label::Body_12);
    m_scope->SetCornerRadius(FromDIP(4));
    m_scope->SetMinSize(FromDIP(wxSize(100, 30)));
    for (const auto& label : {_L("Object"), _L("Global process"), _L("Global filament")})
        m_scope->Append(label);
    m_scope->SetSelection(0);
    m_scope->SetToolTip(_L("Choose Object for individual overrides, or a Global scope to edit the shared preset."));
    style_window(m_scope->GetTextCtrl());
    compose->Add(m_scope, 1, wxRIGHT | wxALIGN_CENTER_VERTICAL, FromDIP(6));
    m_send = assistant_button(m_composer, _L("Send"), true);
    m_stop = assistant_button(m_composer, _L("Stop"));
    compose->Add(m_send, 0, wxALIGN_CENTER_VERTICAL);
    compose->Add(m_stop, 0, wxALIGN_CENTER_VERTICAL);
    input->Add(compose, 0, wxEXPAND | wxALL, FromDIP(8));
    m_status = add_label(this, credential_error.empty() ? _L("Enter to send / Shift+Enter for a new line") : from_utf8(credential_error),
                         Label::Body_11, true);
    m_status->SetWindowStyleFlag(m_status->GetWindowStyleFlag() | LB_AUTO_WRAP);
    root->Add(m_status, 0, wxEXPAND | wxALL, FromDIP(12));

    m_send->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { request_proposal(); });
    m_prompt->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
        if ((event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_NUMPAD_ENTER) && !event.ShiftDown()) {
            if (!busy())
                request_proposal();
        } else
            event.Skip();
    });
    auto focus_border = [this](wxFocusEvent& event) {
        m_composer->SetBorderColor(StateColor(wxColour(event.GetEventType() == wxEVT_SET_FOCUS ? "#009688" : "#DBDBDB")));
        event.Skip();
    };
    m_prompt->Bind(wxEVT_SET_FOCUS, focus_border);
    m_prompt->Bind(wxEVT_KILL_FOCUS, focus_border);
    m_stop->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { suspend(); });
    m_settings->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { settings(); });
    m_new->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { new_chat(); });
    hide->Bind(wxEVT_BUTTON, [close](wxCommandEvent&) { close(); });
    m_scope->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        m_held_settings.clear();
        invalidate_proposal();
    });
    m_add_images->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { add_images(); });
    m_remove_image->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { remove_image(); });
    m_image_list->Bind(wxEVT_LISTBOX, [this](wxCommandEvent&) { preview_image(); });
    m_highlight.on_arrow_end([this](const json& flight) { script_event({{"event", "arrow"}, {"flight", flight}}); });
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (m_slice)
            poll_slice();
        else if (m_generation)
            poll_generation();
        else if (m_features)
            poll_features();
        else if (m_retry_at)
            poll_retry();
        else
            poll_request();
    });
    auto schedule_layout = [this](wxSizeEvent& event) {
        event.Skip();
        if (!m_layout_pending) {
            m_layout_pending = true;
            CallAfter([this] {
                m_layout_pending = false;
                layout_chat(false);
            });
        }
    };
    Bind(wxEVT_SIZE, schedule_layout);
    m_body->Bind(wxEVT_SIZE, [this, schedule_layout](wxSizeEvent& event) {
        // FitInside emits size events even when the viewport width is unchanged.
        // Only a width change can invalidate wrapping; avoid an endless layout queue.
        if (m_body_width != m_body->GetClientSize().x) {
            m_body_width = m_body->GetClientSize().x;
            schedule_layout(event);
        } else
            event.Skip();
    });
    Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
        // Native controls rescale themselves; refresh custom controls and cached HTML heights.
        std::function<void(wxWindow*)> rescale = [&](wxWindow* window) {
            if (auto* button = dynamic_cast<Button*>(window)) {
                button->Rescale();
                button->SetPaddingSize(FromDIP(wxSize(10, 5)));
                button->SetMinSize(FromDIP(wxSize(28, 30)));
                button->SetCornerRadius(FromDIP(5));
            } else if (auto* combo = dynamic_cast<ComboBox*>(window))
                combo->Rescale();
            for (auto* child : window->GetChildren())
                rescale(child);
        };
        rescale(this);
        m_body->SetScrollRate(0, FromDIP(12));
        m_prompt->SetMinSize(FromDIP(wxSize(-1, 60)));
        m_composer->SetCornerRadius(FromDIP(8));
        CallAfter([this] { update_theme(); });
        event.Skip();
    });
    new_chat();
}

wxPanel* AIPrintAssistantPanel::add_card(const wxString& title, bool user)
{
    auto* card = new wxPanel(m_body);
    style_window(card, wxColour(user ? "#F8F8F8" : "#FFFFFF"));
    card->SetSizer(new wxBoxSizer(wxVERTICAL));
    auto* heading = add_label(card, title, Label::Head_13);
    card->GetSizer()->Add(heading, 0, wxEXPAND | wxALL, FromDIP(10));
    m_messages->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    return card;
}

void AIPrintAssistantPanel::add_details(wxWindow* card, const wxString& title, std::function<void(wxPanel*)> fill)
{
    auto* toggle  = activity_button(card, disclosure_label(title, false));
    auto* content = new wxPanel(card);
    style_window(content);
    content->SetSizer(new wxBoxSizer(wxVERTICAL));
    content->Hide();
    m_detail_toggles.erase(std::remove_if(m_detail_toggles.begin(), m_detail_toggles.end(), [](const wxWeakRef<Button>& item) { return !item; }),
                           m_detail_toggles.end());
    m_detail_toggles.emplace_back(toggle);
    card->GetSizer()->Add(toggle, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));
    card->GetSizer()->AddSpacer(FromDIP(4));
    card->GetSizer()->Add(content, 0, wxEXPAND);
    // Built when first opened: most users never open it.
    toggle->Bind(wxEVT_BUTTON, [this, toggle, content, title, fill = std::move(fill)](wxCommandEvent&) {
        if (content->GetChildren().empty())
            fill(content);
        content->Show(!content->IsShown());
        toggle->SetLabel(disclosure_label(title, content->IsShown()));
        layout_chat(false);
    });
}

void AIPrintAssistantPanel::add_rule(wxWindow* card)
{
    auto* rule = new wxPanel(card, wxID_ANY, wxDefaultPosition, wxSize(-1, 1));
    style_window(rule, wxColour("#EEEEEE"));
    card->GetSizer()->Add(rule, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));
}

// One changed setting: its name, the old value and the new one, the reason in a
// sentence and how much the assistant expects it to change the print.
void AIPrintAssistantPanel::add_setting_row(wxWindow*             card,
                                            const wxString&       name,
                                            const wxString&       before,
                                            const wxString&       after,
                                            const wxString&       why,
                                            const wxString&                effect,
                                            std::function<void(wxWindow*)> locate)
{
    add_rule(card);
    auto* values = new wxBoxSizer(wxHORIZONTAL);
    auto* was    = add_label(card, before, Label::Body_13, true);
    auto* arrow  = add_label(card, L"→", Label::Body_13, true);
    auto* tag    = new ValueTag(card, after);
    values->Add(was, 0, wxALIGN_CENTER_VERTICAL);
    values->Add(arrow, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(6));
    values->Add(tag, 0, wxALIGN_CENTER_VERTICAL);
    auto* title = add_label(card, name, Label::Head_13);
    // The name, with the button that shows where the setting is in the application.
    auto* named = new wxBoxSizer(wxHORIZONTAL);
    named->Add(title, 0, wxALIGN_CENTER_VERTICAL);
    int beside = 0;
    if (locate) {
        auto* where = assistant_button(card, wxEmptyString, false, "ai_locate");
        where->SetBorderWidth(0);
        where->SetPaddingSize(FromDIP(wxSize(4, 4)));
        where->SetMinSize(FromDIP(wxSize(24, 24)));
        where->SetToolTip(_L("Show where this setting is"));
        where->Bind(wxEVT_BUTTON, [locate = std::move(locate), where](wxCommandEvent&) { locate(where); });
        named->Add(where, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(4));
        beside = FromDIP(28);
    }
    // The name and its values share a line while both fit the sidebar as it is now.
    const int needed = title->GetTextExtent(name).x + beside + was->GetTextExtent(before).x + arrow->GetTextExtent(L"→").x +
                       tag->GetMinSize().x + FromDIP(6) * 2 + FromDIP(8) + FromDIP(8);
    if (needed > m_body->GetClientSize().x - FromDIP(40)) {
        card->GetSizer()->Add(named, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
        card->GetSizer()->Add(values, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    } else {
        auto* line = new wxBoxSizer(wxHORIZONTAL);
        line->Add(named, 1, wxALIGN_CENTER_VERTICAL);
        line->Add(values, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
        card->GetSizer()->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    }
    card->GetSizer()->AddSpacer(FromDIP(4));
    if (!why.empty())
        add_text(card, why, true);
    if (!effect.empty())
        card->GetSizer()->Add(add_label(card, effect, Label::Body_12, true), 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
}

// Text blocks of a card that is about to be rebuilt are no longer laid out.
void AIPrintAssistantPanel::forget_texts(wxWindow* parent)
{
    m_texts.erase(std::remove_if(m_texts.begin(), m_texts.end(),
                                 [&](const TextBlock& block) {
                                     for (auto* window = block.label->GetParent(); window; window = window->GetParent())
                                         if (window == parent)
                                             return true;
                                     return false;
                                 }),
                  m_texts.end());
}

wxHtmlWindow* AIPrintAssistantPanel::add_text(wxWindow* parent, const wxString& text, bool muted)
{
    auto* label = new wxHtmlWindow(parent, wxID_ANY, wxDefaultPosition, wxSize(1, 20), wxHW_SCROLLBAR_NEVER);
    // wxHtmlWindow owns a scroll helper even with its scrollbars disabled. It
    // consumes wheel events instead of scrolling the surrounding transcript.
    label->Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& event) {
        wxMouseEvent forwarded(event);
        forwarded.SetEventObject(m_body);
        forwarded.SetId(m_body->GetId());
        m_body->GetEventHandler()->ProcessEvent(forwarded);
    });
    label->Bind(wxEVT_HTML_LINK_CLICKED, [this](wxHtmlLinkEvent& event) {
        const auto url = to_utf8(event.GetLinkInfo().GetHref());
        if (AI::chat_markdown_web_link(url))
            wxLaunchDefaultBrowser(from_utf8(url));
        else if (AI::chat_markdown_app_link(url)) {
            // A setting, tool, view or place named in the text: shown where it is.
            const auto colon = url.find(':');
            const auto mouse = wxGetMousePosition();
            point_at({url.substr(0, colon), url.substr(colon + 1), {}, {}}, nullptr, wxRect(mouse.x - 1, mouse.y - 1, 2, 2));
        }
    });
    label->SetBorders(0);
    label->SetBackgroundColour(parent->GetBackgroundColour());
    const int fs      = Label::Body_14.GetPointSize();
    const int sizes[] = {fs, fs, fs, fs + 1, fs + 2, fs + 3, fs + 4};
    label->SetFonts(Label::Body_14.GetFaceName(), code_font().GetFaceName(), sizes);
    parent->GetSizer()->Add(label, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));
    parent->GetSizer()->AddSpacer(FromDIP(muted ? 6 : 10));
    m_texts.push_back({label, text});
    m_texts.back().muted = muted;
    return label;
}
void AIPrintAssistantPanel::set_text(wxHtmlWindow* label, const wxString& text)
{
    for (auto& block : m_texts)
        if (block.label == label) {
            block.text = text;
            break;
        }
}
void AIPrintAssistantPanel::add_message(const wxString& title, const wxString& text)
{
    add_text(add_card(title), text);
    layout_chat();
    script_event({{"event", "message"}, {"title", to_utf8(title)}, {"text", to_utf8(text)}});
}
void AIPrintAssistantPanel::layout_chat(bool scroll)
{
    if (!m_body)
        return;
    int scroll_x, scroll_y, unit_x, unit_y;
    m_body->GetViewStart(&scroll_x, &scroll_y);
    m_body->GetScrollPixelsPerUnit(&unit_x, &unit_y);
    // New text is followed while the view is at the end; scrolling up stops
    // that, and sending a message brings the view back.
    const bool follow = scroll && (std::exchange(m_jump_to_end, false) ||
                                   scroll_y * unit_y + m_body->GetClientSize().y >= m_body->GetVirtualSize().y - FromDIP(36));
    Layout();
    m_body->Layout();
    for (auto& block : m_texts) {
        // Collapsed activity may contain large tool histories. Render only when
        // opened, after its parents have their actual width.
        if (!block.label->IsShownOnScreen())
            continue;
        const int width = std::max(FromDIP(block.inset ? 80 : 180), block.label->GetParent()->GetClientSize().x - FromDIP(20) - block.inset);
        if (block.width == width && block.rendered == block.text)
            continue;
        block.label->SetSize(wxSize(width, block.label->GetSize().y));
        const auto            background = block.fill.IsOk() ? assistant_color(block.fill) : block.label->GetParent()->GetBackgroundColour();
        const auto            foreground = assistant_color(wxColour(block.muted ? "#6B6B6A" : "#262E30"));
        AI::ChatMarkdownStyle markdown;
        markdown.background = to_utf8(background.GetAsString(wxC2S_HTML_SYNTAX));
        markdown.foreground = to_utf8(foreground.GetAsString(wxC2S_HTML_SYNTAX));
        markdown.inset      = to_utf8(assistant_color(wxColour("#F8F8F8")).GetAsString(wxC2S_HTML_SYNTAX));
        // The theme's accent is a button fill, too dark for link text on dark backgrounds.
        markdown.link           = background.GetLuminance() < 0.5 ? "#5ACABB" : "#00796B";
        markdown.compact_tables = width < FromDIP(420);
        const wxFont mono       = code_font();
        wxCoord      code_width = 0;
        block.label->GetTextExtent("0000000000", &code_width, nullptr, nullptr, nullptr, &mono);
        markdown.code_columns = unsigned(std::max(16, (width - FromDIP(24)) * 10 / std::max(1, code_width)));
        block.label->SetPage(from_utf8(AI::chat_markdown_html(to_utf8(block.text), markdown)));
        // SetPage resets the HTML window background; restore it after parsing too.
        block.label->SetBackgroundColour(background);
        block.label->SetForegroundColour(foreground);
        block.label->SetMinSize(wxSize(1, block.label->GetInternalRepresentation()->GetHeight() + FromDIP(4)));
        block.width    = width;
        block.rendered = block.text;
    }
    m_body->Layout();
    m_body->FitInside();
    Layout();
    if (follow)
        m_body->Scroll(-1, m_body->GetVirtualSize().y);
}

void AIPrintAssistantPanel::begin_activity()
{
    if (m_activity)
        return;
    auto activity   = std::make_shared<Activity>();
    activity->panel = new wxPanel(m_body);
    style_window(activity->panel);
    activity->panel->SetSizer(new wxBoxSizer(wxVERTICAL));
    activity->toggle  = activity_button(activity->panel, wxEmptyString);
    activity->content = new wxPanel(activity->panel);
    style_window(activity->content);
    activity->content->SetSizer(new wxBoxSizer(wxVERTICAL));
    activity->status = add_label(activity->content, _L("Thinking..."), Label::Body_12, true);
    activity->content->GetSizer()->Add(activity->status, 0, wxEXPAND | wxALL, FromDIP(10));
    activity->content->Hide();
    activity->panel->GetSizer()->Add(activity->toggle, 0, wxEXPAND | wxLEFT, FromDIP(10));
    activity->panel->GetSizer()->Add(activity->content, 0, wxEXPAND | wxLEFT, FromDIP(18));
    m_messages->Add(activity->panel, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    activity->toggle->Bind(wxEVT_BUTTON, [this, activity](wxCommandEvent&) {
        activity->content->Show(!activity->content->IsShown());
        refresh_activity(activity);
        layout_chat(false);
    });
    m_activity = std::move(activity);
    update_activity(_L("Thinking..."));
}

void AIPrintAssistantPanel::refresh_activity(const std::shared_ptr<Activity>& activity)
{
    auto title = activity->title;
    if (activity->tools == 1)
        title += _L(" · 1 tool");
    else if (activity->tools)
        title += wxString::Format(_L(" · %d tools"), activity->tools);
    if (activity->errors)
        title += wxString::Format(_L(" · %d failed"), activity->errors);
    activity->toggle->SetLabel(disclosure_label(title, activity->content->IsShown()));
    activity->toggle->SetToolTip(activity->content->IsShown() ? _L("Hide activity") : _L("Show working status and tool calls"));
}

void AIPrintAssistantPanel::update_activity(const wxString& status)
{
    if (!m_activity)
        return;
    m_activity->title = status;
    m_activity->status->SetLabel(status);
    refresh_activity(m_activity);
}

void AIPrintAssistantPanel::finish_activity(const wxString& status, bool hide_empty)
{
    if (!m_activity)
        return;
    update_activity(status);
    m_activity->status->Show(!m_activity->tools && !m_activity->has_updates);
    if (hide_empty && !m_activity->tools && !m_activity->has_updates)
        m_activity->panel->Hide();
    m_activity.reset();
    m_stream_card = nullptr;
    m_stream_text = nullptr;
}

void AIPrintAssistantPanel::render_stream()
{
    const auto text        = from_utf8(m_stream->text());
    const bool using_tools = !m_stream->active_tools().empty();
    update_activity(using_tools          ? _L("Using tools...") :
                    !text.empty()        ? _L("Responding...") :
                    m_stream->thinking() ? _L("Thinking...") :
                                           _L("Working..."));
    if (!text.empty() && !m_stream_card) {
        m_stream_card = add_card(_L("Assistant"));
        m_stream_text = add_text(m_stream_card, text);
    } else if (m_stream_text)
        set_text(m_stream_text, text);
    if (using_tools && m_stream_card && m_stream_card->GetParent() == m_body) {
        // A streamed preamble becomes an intermediate update once tools arrive.
        // Keep only the final answer outside the activity disclosure.
        m_messages->Detach(m_stream_card);
        m_stream_card->Reparent(m_activity->content);
        m_activity->content->GetSizer()->Add(m_stream_card, 0, wxEXPAND | wxTOP, FromDIP(4));
        auto* heading = static_cast<Label*>(m_stream_card->GetChildren().GetFirst()->GetData());
        heading->SetLabel(_L("Update"));
        heading->SetFont(Label::Body_12);
        m_activity->has_updates = true;
    }
}

void AIPrintAssistantPanel::add_tool_card(const AI::ChatToolCall& call, const json& result, bool error)
{
    auto title = call.name == "get_print_context"  ? _L("Read print settings") :
                 call.name == "get_slice_context"  ? _L("Inspected slice result") :
                 call.name == "slice_plate"        ? _L("Sliced plate") :
                 call.name == "search_knowledge"   ? _L("Searched printing knowledge") :
                 call.name == "read_gcode"         ? _L("Read slice G-code") :
                 call.name == "search_settings"    ? _L("Searched available settings") :
                 call.name == "get_model_context"  ? _L("Inspected models and colors") :
                 call.name == "list_model_tools"   ? _L("Read available model tools") :
                 call.name == "request_edit_scope" ? _L("Asked to change the edit scope") :
                 call.name == "ask_user"           ? _L("Asked you to decide") :
                 call.name == "show_in_app"        ? _L("Showed where it is") :
                 call.name == "generate_model"     ? _L("Generated a model") :
                 call.name == "get_model_source"   ? _L("Read the model's code") :
                 call.name == "get_model_features" ? _L("Detected model features") :
                 call.name == "propose_model_operation" && call.arguments.is_object() && call.arguments.contains("operation") &&
                         call.arguments["operation"].is_string() ?
                                                   model_action_label(call.arguments["operation"].get<std::string>()) :
                                                   _L("Update print settings");
    if (error)
        title += _L(" — failed");
    begin_activity();
    ++m_activity->tools;
    m_activity->errors += error ? 1 : 0;
    auto* card = new wxPanel(m_activity->content);
    style_window(card);
    card->SetSizer(new wxBoxSizer(wxVERTICAL));
    m_activity->content->GetSizer()->Add(card, 0, wxEXPAND | wxBOTTOM, FromDIP(2));
    auto* details = activity_button(card, disclosure_label(title, false));
    auto* content = new wxPanel(card);
    style_window(content);
    content->SetSizer(new wxBoxSizer(wxVERTICAL));
    const auto text = json({{"arguments", call.arguments}, {"result", result}}).dump(2);
    // Allocate the raw JSON control only if this particular tool is expanded.
    const auto summary = error ? from_utf8(result.value("message", "")) : m_tool_summary;
    content->Hide();
    card->GetSizer()->Add(details, 0, wxEXPAND);
    card->GetSizer()->Add(content, 0, wxEXPAND | wxLEFT | wxBOTTOM, FromDIP(10));
    details->Bind(wxEVT_BUTTON, [this, details, content, title, summary, text, name = call.name](wxCommandEvent&) {
        if (content->GetChildren().empty()) {
            if (!summary.empty())
                add_text(content, summary);
            auto* raw = new wxTextCtrl(content, wxID_ANY, from_utf8(name + "\n" + text), wxDefaultPosition, FromDIP(wxSize(-1, 170)),
                                       wxTE_MULTILINE | wxTE_READONLY | wxBORDER_NONE);
            raw->SetFont(Label::Body_12);
            style_window(raw, wxColour("#F8F8F8"));
            content->GetSizer()->Add(raw, 0, wxEXPAND | wxALL, FromDIP(10));
        }
        content->Show(!content->IsShown());
        details->SetLabel(disclosure_label(title, content->IsShown()));
        layout_chat(false);
    });
    refresh_activity(m_activity);
    layout_chat();
}

void AIPrintAssistantPanel::settings()
{
    wxDialog dialog(this, wxID_ANY, _L("Assistant settings"), wxDefaultPosition, FromDIP(wxSize(490, 430)),
                    wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER);
    dialog.SetFont(Label::Body_14);
    style_window(&dialog);
    auto* root = new wxBoxSizer(wxVERTICAL);
    root->Add(add_label(&dialog, _L("Connect your assistant"), Label::Head_18), 0, wxALL, FromDIP(16));
    auto* grid = new wxFlexGridSizer(2, FromDIP(10), FromDIP(10));
    grid->AddGrowableCol(1);
    auto label = [&](const wxString& text) { grid->Add(add_label(&dialog, text, Label::Body_13), 0, wxALIGN_CENTER_VERTICAL); };
    label(_L("Provider"));
    auto* provider = new ComboBox(&dialog, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(-1, 32)), 0, nullptr, wxCB_READONLY);
    provider->SetCornerRadius(FromDIP(4));
    for (size_t i = 0; i < AI::PROVIDERS.size(); ++i) {
        provider->Append(from_utf8(AI::provider_info(AI::PROVIDERS[i]).name));
        if (AI::PROVIDERS[i] == m_provider)
            provider->SetSelection(static_cast<int>(i));
    }
    grid->Add(provider, 1, wxEXPAND);
    label(_L("API key"));
    auto* key_input = new TextInput(&dialog, from_utf8(m_key), {}, {}, wxDefaultPosition, FromDIP(wxSize(-1, 32)), wxTE_PASSWORD);
    key_input->SetCornerRadius(FromDIP(4));
    auto* key = key_input->GetTextCtrl();
    key->SetHint(_L("Paste your API key"));
    grid->Add(key_input, 1, wxEXPAND);
    label(_L("Model"));
    auto* model_input = new TextInput(&dialog, from_utf8(m_model), {}, {}, wxDefaultPosition, FromDIP(wxSize(-1, 32)));
    model_input->SetCornerRadius(FromDIP(4));
    auto* model = model_input->GetTextCtrl();
    grid->Add(model_input, 1, wxEXPAND);
    label(_L("API endpoint"));
    auto* endpoint = add_label(&dialog, endpoint_label(m_provider), Label::Body_12, true);
    endpoint->Wrap(FromDIP(320));
    grid->Add(endpoint, 1, wxEXPAND);
    root->Add(grid, 0, wxEXPAND | wxALL, FromDIP(16));
    auto* disclosure =
        add_label(&dialog,
                  _L("Messages, images, model summaries, lettering, filament recipes and public settings (including custom G-code) go to "
                     "your provider. The Snapmaker AI Gateway and OpenRouter forward them to the provider of the model you choose. "
                     "API usage is billed by the provider. Keys are saved per provider in your operating system's "
                     "credential store. Clear the key and Save to remove it."),
                  Label::Body_12, true);
    disclosure->Wrap(FromDIP(440));
    root->Add(disclosure, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
    auto* advanced = assistant_button(&dialog, _L("Developer tools"));
    auto* tools    = new wxPanel(&dialog);
    style_window(tools);
    auto* tool_buttons  = new wxBoxSizer(wxHORIZONTAL);
    auto* export_button = assistant_button(tools, _L("Export context"));
    auto* import_button = assistant_button(tools, _L("Load proposal"));
    auto* record_button = assistant_button(tools, _L("Save change record"));
    tool_buttons->Add(export_button, 0, wxRIGHT, FromDIP(8));
    tool_buttons->Add(import_button, 0, wxRIGHT, FromDIP(8));
    tool_buttons->Add(record_button);
    tools->SetSizer(tool_buttons);
    tools->Hide();
    root->Add(advanced, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
    root->Add(tools, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));
    advanced->Bind(wxEVT_BUTTON, [&dialog, tools](wxCommandEvent&) {
        tools->Show(!tools->IsShown());
        dialog.Layout();
        dialog.Fit();
    });
    export_button->Bind(wxEVT_BUTTON, [this, &dialog](wxCommandEvent&) {
        dialog.EndModal(wxID_CANCEL);
        CallAfter([this] { export_context(); });
    });
    import_button->Bind(wxEVT_BUTTON, [this, &dialog](wxCommandEvent&) {
        dialog.EndModal(wxID_CANCEL);
        CallAfter([this] { import_proposal(); });
    });
    record_button->Bind(wxEVT_BUTTON, [this, &dialog](wxCommandEvent&) {
        dialog.EndModal(wxID_CANCEL);
        CallAfter([this] { export_change_record(); });
    });
    root->AddStretchSpacer();
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    auto* cancel  = assistant_button(&dialog, _L("Cancel"));
    auto* save    = assistant_button(&dialog, _L("Save"), true);
    cancel->SetId(wxID_CANCEL);
    save->SetId(wxID_OK);
    actions->AddStretchSpacer();
    actions->Add(cancel, 0, wxRIGHT, FromDIP(8));
    actions->Add(save);
    root->Add(actions, 0, wxEXPAND | wxALL, FromDIP(16));
    cancel->Bind(wxEVT_BUTTON, [&dialog](wxCommandEvent&) { dialog.EndModal(wxID_CANCEL); });
    save->Bind(wxEVT_BUTTON, [this, &dialog, provider, key, model](wxCommandEvent&) {
        try {
            const auto selected       = AI::PROVIDERS.at(provider->GetSelection());
            const auto selected_model = to_utf8(model->GetValue());
            AI::make_chat_request(selected, selected_model, json::array({AI::chat_user_message(selected, "validate")}));
            if (!m_history.empty() && (selected != m_provider || selected_model != m_model)) {
                new_chat();
                if (m_preview && m_preview->pending())
                    return;
            }
            const auto api_key = to_utf8(key->GetValue().Strip(wxString::both));
            AI::save_api_key(selected, data_dir(), api_key);
            // A store that takes a key it cannot give back would lose it at the next start.
            if (AI::find_api_key(selected, data_dir()).value_or("") != api_key)
                throw std::runtime_error("The API key was saved but could not be read back from the operating system credential "
                                         "store. Unlock or enable the store and save again.");
            auto&             config = *wxGetApp().app_config;
            const std::string id     = AI::provider_id(selected);
            config.set("ai_print_assistant", "provider", id);
            config.set("ai_print_assistant", "model_" + id, selected_model);
            config.set("ai_print_assistant", "key_saved_" + id, std::string(api_key.empty() ? "0" : "1"));
            config.save();
            key->ChangeValue(from_utf8(api_key));
            dialog.EndModal(wxID_OK);
        } catch (const std::exception& error) {
            wxMessageBox(from_utf8(error.what()), _L("Assistant settings"), wxOK | wxICON_ERROR, &dialog);
        }
    });
    dialog.SetSizer(root);
    dialog.SetMinSize(FromDIP(wxSize(490, 430)));
    dialog.Fit();
    wxGetApp().UpdateDlgDarkUI(&dialog);
    dialog.CentreOnScreen();
    std::map<AI::Provider, std::pair<wxString, wxString>> drafts;
    auto                                                  displayed_provider = m_provider;
    provider->Bind(wxEVT_COMBOBOX, [provider, key, model, endpoint, &dialog, &drafts, &displayed_provider](wxCommandEvent&) {
        drafts[displayed_provider] = {key->GetValue(), model->GetValue()};
        displayed_provider         = AI::PROVIDERS.at(provider->GetSelection());
        const auto info            = AI::provider_info(displayed_provider);
        if (!drafts.count(displayed_provider)) {
            auto&             config = *wxGetApp().app_config;
            const std::string id     = AI::provider_id(displayed_provider);
            std::string       saved_key;
            if (config.get("ai_print_assistant", "key_saved_" + id) == "1") {
                try {
                    saved_key = AI::load_api_key(displayed_provider, data_dir());
                } catch (const std::exception& error) {
                    wxMessageBox(from_utf8(error.what()), _L("Assistant settings"), wxOK | wxICON_ERROR, &dialog);
                }
            } else
                // The settings file may have lost its note that a key was saved.
                saved_key = AI::find_api_key(displayed_provider, data_dir()).value_or("");
            const auto saved_model     = config.get("ai_print_assistant", "model_" + id);
            drafts[displayed_provider] = {from_utf8(saved_key), from_utf8(saved_model.empty() ? info.default_model : saved_model)};
        }
        key->ChangeValue(drafts[displayed_provider].first);
        model->ChangeValue(drafts[displayed_provider].second);
        endpoint->SetLabel(endpoint_label(displayed_provider));
        endpoint->Wrap(dialog.FromDIP(320));
        dialog.Layout();
        dialog.Fit();
    });
    if (dialog.ShowModal() == wxID_OK) {
        const auto selected = AI::PROVIDERS.at(provider->GetSelection());
        m_provider          = selected;
        m_key               = to_utf8(key->GetValue());
        m_model             = to_utf8(model->GetValue());
        m_connection->SetLabel(from_utf8(std::string(AI::provider_info(m_provider).name)) +
                               (m_key.empty() ? _L("  /  Set up in Settings") : _L("  /  Ready")));
        m_connection->SetToolTip(from_utf8(m_model));
        m_status->SetLabel(_L("Enter to send / Shift+Enter for a new line"));
        m_prompt->SetFocus();
    }
}

void AIPrintAssistantPanel::new_chat()
{
    cancel_request();
    if (m_preview && m_preview->pending() && !restore_preview(false))
        return;
    const bool edited = std::exchange(m_project_edited, false);
    m_preview.reset();
    m_pending.reset();
    invalidate_proposal();
    m_native_apply = nullptr;
    update_preview();
    m_stream_text = nullptr;
    m_stream_card = nullptr;
    m_activity.reset();
    m_tool_summary.clear();
    m_texts.clear();
    m_generated.clear();
    m_agreed_presets.clear();
    m_first_slices.clear();
    m_last_slices.clear();
    m_held_contexts.clear();
    m_held_settings.clear();
    m_known_parts.clear();
    m_turn_slice.reset();
    m_cost_card     = nullptr;
    m_turn_settings.reset();
    m_last_features = nullptr;
    m_change_record = json::array();
    m_messages->Clear(true);
    m_history = json::array();
    m_images.clear();
    m_turn_images.clear();
    m_thumbnails.clear();
    m_image_list->Clear();
    m_attachments->Hide();
    m_prompt->Clear();
    m_welcome = add_card(_L("Let's work on your print"));
    static_cast<Label*>(m_welcome->GetChildren().GetFirst()->GetData())->SetFont(Label::Head_18);
    add_text(m_welcome, _L("Describe what you want to make or improve, or attach a photo. I can design new models, edit models, add "
                           "text, mix colors and adjust print settings."));
    auto* examples = new wxBoxSizer(wxVERTICAL);
    for (const auto& suggestion : {_L("Design a phone stand with a cable slot"), _L("Add hello to the top of this model"),
                                   _L("Help with a failed print")}) {
        auto* button = assistant_button(m_welcome, suggestion);
        examples->Add(button, 0, wxEXPAND | wxBOTTOM, FromDIP(8));
        button->Bind(wxEVT_BUTTON, [this, suggestion](wxCommandEvent&) {
            m_prompt->ChangeValue(suggestion);
            m_prompt->SetInsertionPointEnd();
            m_prompt->SetFocus();
        });
    }
    m_welcome->GetSizer()->Add(examples, 0, wxEXPAND | wxALL, FromDIP(10));
    m_status->SetLabel(edited ? _L("Started fresh from the current project. The earlier preview changes were kept.") :
                                _L("Enter to send / Shift+Enter for a new line"));
    update_theme();
    set_busy(false);
}
void AIPrintAssistantPanel::invalidate_proposal()
{
    m_model_operation.reset();
    if (m_native_apply)
        m_native_apply->Disable();
}

void AIPrintAssistantPanel::set_busy(bool busy)
{
    m_send->Show(!busy);
    m_stop->Show(busy);
    m_scope->Enable(!busy);
    m_settings->Enable(!busy);
    m_add_images->Enable(!busy && m_images.size() < AI::MAX_IMAGES);
    m_remove_image->Enable(!busy && m_image_list->GetSelection() != wxNOT_FOUND);
    m_prompt->Enable(!busy);
    m_new->Enable(!busy);
    m_apply->Enable(!busy && m_preview && m_preview->pending() && m_preview->steps() > 0);
    m_dismiss->Enable(m_preview && m_preview->pending() && m_preview->steps() > 0);
    m_revert->Enable(!busy && m_preview && !m_preview->pending());
    if (m_native_apply)
        m_native_apply->Enable(!busy && m_model_operation.has_value());
    for (const auto& card : m_generated)
        if (card->discard)
            card->discard->Enable(!busy && card->active);
    m_composer->Layout();
    Layout();
}
void AIPrintAssistantPanel::show_error(const std::exception& error)
{
    add_message(_L("Something needs attention"), from_utf8(error.what()));
    m_status->SetLabel(_L("You can adjust your message and try again."));
}
void AIPrintAssistantPanel::cancel_request(const wxString& status)
{
    m_timer.Stop();
    m_retry_at.reset();
    if (m_result)
        m_result->cancelled.store(true);
    m_request.reset();
    m_result.reset();
    m_stream.reset();
    abandon_tools();
    finish_activity(status);
    set_busy(false);
}
void AIPrintAssistantPanel::request_proposal()
{
    try {
        auto prompt = to_utf8(m_prompt->GetValue());
        if (prompt.empty() && !m_images.empty())
            prompt = "What can you tell me about these images?";
        if (prompt.empty())
            return;
        if (prompt.size() > 8000)
            throw std::runtime_error("Please keep each message under 8000 UTF-8 bytes.");
        if (m_key.empty()) {
            settings();
            if (m_key.empty())
                return;
        }
        if (m_key.size() > 4096 || m_key.find_first_of("\r\n") != std::string::npos)
            throw std::runtime_error("Check the API key in Settings.");
        if (m_history.size() >= 450)
            throw std::runtime_error("This conversation is full. Start a new chat to continue.");
        end_preview_if_edited();
        if (std::exchange(m_project_edited, false))
            m_history.push_back(AI::chat_user_message(m_provider, PROJECT_EDITED_EVENT));
        invalidate_proposal();
        m_turn_images = m_images;
        m_pending.reset();
        try {
            m_pending = current_context(nullptr, {}, true);
        } catch (const std::exception&) { /* General chat still works without supported print settings. */
        }
        if (m_welcome)
            m_welcome->Hide();
        auto* card = add_card(_L("You"), true);
        add_text(card, from_utf8(prompt));
        for (const auto& thumbnail : m_thumbnails)
            card->GetSizer()->Add(new wxStaticBitmap(card, wxID_ANY, thumbnail), 0, wxLEFT | wxBOTTOM, FromDIP(10));
        // A slice the plate already has is what this turn's changes are measured against.
        m_turn_slice.reset();
        m_cost_card = nullptr;
        m_turn_settings.reset();
        if (ai_slice_status(*m_plater).value("status", "") == "available")
            if (auto current = ai_slice_outcome(*m_plater); current.value("status", "") == "sliced") {
                note_slice(current);
                const auto noted = m_last_slices.find(current.value("plate_index", -1));
                if (noted != m_last_slices.end() && noted->second.value("slice_id", std::string()) == current.value("slice_id", std::string()))
                    m_turn_slice = noted->second;
            }
        // The id for this turn's model edits goes out with the plate inventory.
        const auto model_context = project_id(true, "turn start");
        const auto project       = note_project("turn start");
        m_held_contexts.issue(model_context, project);
        hold_settings_context(project);
        script_event({{"event", "context_id_given"}, {"with", "the turn"}, {"id", model_context}, {"project", project}});
        if (m_script)
            m_script->model_id = model_context;
        m_history.push_back(
            AI::chat_turn_message(m_provider, prompt, m_images, m_pending ? &*m_pending : nullptr, ai_plate_context(*m_plater),
                                  wxGetApp().app_config->get("language"), model_context));
        m_prompt->Clear();
        m_images.clear();
        m_thumbnails.clear();
        m_image_list->Clear();
        m_attachments->Hide();
        m_rounds      = 0;
        m_jump_to_end = true;
        begin_activity();
        start_request();
        layout_chat();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}
void AIPrintAssistantPanel::start_request(bool retry)
{
    if (m_script && m_script->replaying) {
        // The next call goes out from the script's timer, after the gap a provider's answer would take.
        m_script->next_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(m_script->script.value("call_gap_ms", 0));
        return;
    }
    if (!retry) {
        if (++m_rounds > 32)
            throw std::runtime_error("The assistant reached this message's work limit. The preview is still available: send Continue "
                                     "to finish, Apply to keep it, or Dismiss to remove it.");
        m_attempt = 0;
    }
    const auto body = AI::make_chat_request(m_provider, m_model, m_history);
    m_stream        = std::make_unique<AI::ChatStream>(m_provider, m_key);
    m_consumed      = 0;
    m_stream_card   = nullptr;
    m_stream_text   = nullptr;
    update_activity(_L("Thinking..."));
    m_result     = std::make_shared<RequestResult>();
    auto result  = m_result;
    auto request = Http::post_external(AI::provider_info(m_provider).endpoint);
    if (AI::uses_chat_completions(m_provider))
        request.header("Authorization", "Bearer " + m_key);
    else
        request.header("anthropic-version", "2023-06-01").header("x-api-key", m_key);
    // A busy provider may queue the request and send only keep-alive comments for
    // minutes, so the reply fails when nothing arrives rather than after a fixed time.
    m_request_since = std::chrono::steady_clock::now();
    m_request       = request.header("Content-Type", "application/json")
                    .timeout_connect(15)
                    .timeout_idle(90)
                    .timeout_max(30 * 60)
                    .size_limit(AI::MAX_CHAT_RESPONSE_BYTES)
                    .on_header_callback([result](std::string headers) {
                        std::lock_guard<std::mutex> lock(result->mutex);
                        result->headers = headers.substr(0, 16 * 1024);
                    })
                    .set_post_body(body)
                    .on_progress([result](Http::Progress progress, bool& cancel) {
                        cancel = result->cancelled.load();
                        if (!cancel) {
                            // The buffer only grows; copy just the new part.
                            std::lock_guard<std::mutex> lock(result->mutex);
                            if (!result->done && progress.buffer.size() > result->body.size())
                                result->body.append(progress.buffer, result->body.size(), std::string::npos);
                        }
                    })
                    .on_complete([result](std::string body, unsigned) {
                        std::lock_guard<std::mutex> lock(result->mutex);
                        result->body = std::move(body);
                        result->done = true;
                    })
                    .on_error(
                        [result, provider = m_provider, api_key = m_key](std::string body, std::string transport_error, unsigned status) {
                            std::lock_guard<std::mutex> lock(result->mutex);
                            result->error  = AI::provider_error(provider, status, body, api_key, transport_error);
                            result->status = status;
                            result->done   = true;
                        })
                    .perform();
    set_busy(true);
    m_status->SetLabel(_L("Working..."));
    layout_chat();
    m_timer.Start(100);
}
void AIPrintAssistantPanel::poll_request()
{
    if (!m_result)
        return;
    const auto provider = from_utf8(AI::provider_info(m_provider).name);
    // After the last retry, the error says how often the request was sent.
    auto failure = [this](const std::string& error) {
        return m_attempt ? error + "\nTried " + std::to_string(m_attempt + 1) + " times." : error;
    };
    try {
        std::string delta, error, headers;
        unsigned    status = 0;
        bool        done;
        {
            std::lock_guard<std::mutex> lock(m_result->mutex);
            done    = m_result->done;
            error   = m_result->error;
            status  = m_result->status;
            headers = m_result->headers;
            if (m_result->body.size() > m_consumed) {
                delta      = m_result->body.substr(m_consumed);
                m_consumed = m_result->body.size();
            }
        }
        if (!error.empty()) {
            const auto reason = status == 0   ? wxString::Format(_L("Could not reach %s"), provider) :
                                status == 429 ? wxString::Format(_L("%s is limiting requests"), provider) :
                                                wxString::Format(_L("%s is busy (HTTP %u)"), provider, status);
            if (schedule_retry(AI::retryable_status(status), headers, reason))
                return;
            throw std::runtime_error(failure(error));
        }
        if (!delta.empty()) {
            m_stream->feed(delta);
            render_stream();
            layout_chat();
        }
        // A busy provider can hold the request in a queue, sending only keep-alive comments.
        if (!done && !m_stream->thinking() && m_stream->text().empty() && m_stream->active_tools().empty()) {
            const auto waited = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_request_since);
            if (waited.count() >= 10)
                update_activity(wxString::Format(_L("Waiting for %s to respond... %ds"), provider, int(waited.count())));
        }
        if (!done)
            return;
        m_stream->finish();
        const auto calls    = m_stream->tool_calls();
        const auto response = m_stream->assistant_message();
        render_stream();
        const bool empty = calls.empty() && m_stream->text().empty();
        if (empty)
            add_message(_L("Assistant"), _L("No answer was returned."));
        m_timer.Stop();
        m_result.reset();
        m_request.reset();
        m_stream.reset();
        // Providers reject a replayed assistant message that has no content.
        if (!empty)
            m_history.push_back(response);
        if (!calls.empty()) {
            m_tool_queue.assign(calls.begin(), calls.end());
            run_tools();
        } else {
            finish_activity(_L("Activity"), true);
            set_busy(false);
            m_status->SetLabel(m_preview && m_preview->pending() ? _L("Preview ready. Apply keeps it; Dismiss removes it.") : _L("Ready"));
            layout_chat();
            m_prompt->SetFocus();
        }
    } catch (const AI::StreamError& error) {
        if (schedule_retry(error.retryable, {}, wxString::Format(_L("%s is overloaded"), provider)))
            return;
        cancel_request(_L("Interrupted"));
        show_error(std::runtime_error(failure(error.what())));
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

// Busy, overloaded and dropped requests are sent again after a pause while the
// reply has shown nothing: no tool has run and no text would need replacing.
bool AIPrintAssistantPanel::schedule_retry(bool retryable, const std::string& headers, const wxString& reason)
{
    const bool shown = m_stream && (!m_stream->text().empty() || !m_stream->active_tools().empty());
    if (!retryable || shown || m_attempt >= AI::MAX_RETRIES)
        return false;
    const int seconds = AI::retry_delay_seconds(m_attempt, headers);
    ++m_attempt;
    m_timer.Stop();
    if (m_result)
        m_result->cancelled.store(true);
    m_request.reset();
    m_result.reset();
    m_stream.reset();
    m_retry_at     = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    m_retry_reason = reason;
    poll_retry();
    m_timer.Start(250);
    return true;
}

void AIPrintAssistantPanel::poll_retry()
{
    if (!m_retry_at)
        return;
    const auto left = std::chrono::ceil<std::chrono::seconds>(*m_retry_at - std::chrono::steady_clock::now()).count();
    if (left > 0) {
        update_activity(wxString::Format(_L("%s. Retrying in %ds (attempt %d of %d)..."), m_retry_reason, int(left), m_attempt + 1,
                                         AI::MAX_RETRIES + 1));
        m_status->SetLabel(_L("Waiting to retry. Stop cancels the request."));
        return;
    }
    m_retry_at.reset();
    try {
        start_request(true);
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

void AIPrintAssistantPanel::run_tools()
{
    while (!m_tool_queue.empty()) {
        const auto call = m_tool_queue.front();
        m_tool_queue.pop_front();
        m_tool_summary.clear();
        json result;
        bool failed = false;
        m_refusal   = nullptr;
        script_look("between calls, before " + call.name);
        try {
            end_preview_if_edited();
            if (call.name == "slice_plate") {
                // poll_slice records this result and resumes the queue.
                if (start_slice(call))
                    return;
                result = m_last_tool_result;
            } else if (call.name == "request_edit_scope") {
                // answer_confirmation records this result and resumes the queue.
                if (request_scope(call))
                    return;
                result = m_last_tool_result;
            } else if (call.name == "ask_user") {
                // answer_confirmation records this result and resumes the queue.
                if (ask_user(call))
                    return;
            } else if (call.name == "show_in_app") {
                result = show_guide(call);
            } else if (call.name == "generate_model") {
                // poll_generation records this result and resumes the queue.
                start_generation(call);
                return;
            } else if (call.name == "get_model_source") {
                result         = ai_model_source(*m_plater, call.arguments);
                m_tool_summary = from_utf8(result["name"].get<std::string>());
            } else if (call.name == "get_model_features") {
                if (start_features(call))
                    return;
                result = m_last_tool_result;
            } else if (call.name == "get_model_context" || call.name == "list_model_tools") {
                if (!call.arguments.is_object() || !call.arguments.empty())
                    throw std::runtime_error("This tool takes no arguments.");
                if (call.name == "get_model_context") {
                    auto       context = ai_model_context(*m_plater);
                    const auto project = note_project("get_model_context");
                    m_held_contexts.issue(context.id, project);
                    script_event({{"event", "context_id_given"}, {"with", "get_model_context"}, {"id", context.id}, {"project", project}});
                    if (m_script)
                        m_script->model_id = context.id;
                    result = std::move(context.data);
                } else
                    result = ai_model_tools(*m_plater);
            } else if (call.name == "get_slice_context" || call.name == "read_gcode") {
                result = ai_read_slice_tool(*m_plater, call.name, call.arguments);
            } else if (call.name == "search_knowledge") {
                result = ai_search_knowledge(call.arguments);
                for (const auto& item : result["results"])
                    m_tool_summary += (m_tool_summary.empty() ? "" : "\n") + from_utf8(item["title"].get<std::string>());
            } else if (call.name == "propose_model_operation") {
                display_model_operation(AI::parse_model_operation(call.arguments));
                result = m_last_tool_result;
            } else {
                if (call.name == "propose_settings") {
                    auto proposal = AI::parse_proposal(call.arguments.dump());
                    if (proposal.outcome != "propose_changes")
                        throw std::runtime_error("Use normal chat for advice or questions; this tool requires proposed changes.");
                    renew_settings_context(proposal);
                    // answer_confirmation records this result and resumes the queue.
                    if (request_defaults(call, proposal))
                        return;
                    display_proposal(std::move(proposal));
                    result = m_last_tool_result;
                } else {
                    m_pending = current_context(nullptr, AI::read_tool_object_id(call), true);
                    hold_settings_context(project_id(false, "settings read"));
                    result = AI::run_read_tool(*m_pending, call);
                }
            }
        } catch (const std::exception& error) {
            failed = true;
            result = {{"message", error.what()}};
            // A refused context id comes with the project as it is, so the next try needs no read.
            if (m_refusal.is_object())
                result.update(m_refusal);
        }
        m_refusal = nullptr;
        record_tool_result(call, std::move(result), failed);
    }
    start_request();
}

bool AIPrintAssistantPanel::start_slice(const AI::ChatToolCall& call)
{
    if (!call.arguments.is_object() || !call.arguments.empty())
        throw std::runtime_error("This tool takes no arguments.");
    const auto status = ai_slice_status(*m_plater).value("status", "");
    if (status == "unavailable")
        throw std::runtime_error("Slicing is available only for an active FFF plate.");
    if (status == "available") {
        m_last_tool_result                 = ai_slice_outcome(*m_plater);
        m_last_tool_result["reused_slice"] = true;
        m_tool_summary                     = _L("The current slice is up to date.");
        return false;
    }
    // A slice the user already started is awaited instead of restarted.
    if (status != "processing")
        ai_start_slice(*m_plater);
    m_slice = SliceWait{call, m_plater->get_partplate_list().get_curr_plate_index(), status == "processing",
                        std::chrono::steady_clock::now()};
    update_activity(_L("Slicing plate..."));
    set_busy(true);
    m_timer.Start(250);
    return true;
}

// Shows a question on a card that stays in the transcript, so the user sees what
// was asked and answered, and pauses the tool queue until they choose.
// The first button is the one the card recommends.
void AIPrintAssistantPanel::ask(Confirmation                 confirmation,
                                const wxString&              title,
                                const std::vector<wxString>& texts,
                                const std::vector<wxString>& buttons,
                                const wxString&              status)
{
    auto* card = add_card(title);
    for (const auto& text : texts)
        add_text(card, text);
    // Several options do not fit side by side in a narrow sidebar.
    auto* actions = new wxWrapSizer(wxHORIZONTAL);
    for (size_t i = 0; i < buttons.size(); ++i) {
        auto* button = assistant_button(card, buttons[i], i == 0);
        actions->Add(button, 0, wxRIGHT | wxBOTTOM, FromDIP(6));
        button->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent&) { answer_confirmation(i); });
        confirmation.buttons.emplace_back(button);
    }
    card->GetSizer()->Add(actions, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    auto* outcome = add_label(card, wxEmptyString, Label::Body_12, true);
    outcome->Hide();
    card->GetSizer()->Add(outcome, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    confirmation.outcome = outcome;
    m_confirmation       = std::move(confirmation);
    if (m_script) {
        m_script->buttons.clear();
        json shown = json::array();
        for (const auto& button : buttons)
            m_script->buttons.push_back(to_utf8(button));
        for (const auto& text : texts)
            shown.push_back(to_utf8(text));
        script_event({{"event", "card"}, {"title", to_utf8(title)}, {"texts", std::move(shown)}, {"buttons", m_script->buttons}});
    }
    update_activity(_L("Waiting for your answer..."));
    set_busy(true);
    m_status->SetLabel(status);
    layout_chat();
}

void AIPrintAssistantPanel::answer_confirmation(size_t choice)
{
    if (!m_confirmation)
        return;
    try {
        auto confirmation = std::move(*m_confirmation);
        m_confirmation.reset();
        if (!confirmation.marks.empty())
            clear_marks();
        for (const auto& button : confirmation.buttons)
            if (button)
                button->Disable();
        // The chosen option keeps the accent; the boxes stop being buttons.
        for (size_t i = 0; i < confirmation.options.size(); ++i)
            if (auto* box = confirmation.options[i].get()) {
                paint_option(box, i == choice);
                std::function<void(wxWindow*)> plain = [&](wxWindow* window) {
                    window->SetCursor(wxNullCursor);
                    for (auto* child : window->GetChildren())
                        plain(child);
                };
                plain(box);
                box->Refresh();
            }
        m_tool_summary.clear();
        json     result;
        bool     failed = false;
        wxString note;
        try {
            result = confirmation.answer(choice, note);
        } catch (const std::exception& error) {
            failed = true;
            result = {{"message", error.what()}};
            note   = from_utf8(error.what());
        }
        if (confirmation.outcome) {
            confirmation.outcome->SetLabel(note);
            confirmation.outcome->Show();
        }
        record_tool_result(confirmation.call, std::move(result), failed);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

bool AIPrintAssistantPanel::request_scope(const AI::ChatToolCall& call)
{
    const auto request = AI::parse_scope_request(call.arguments);
    const auto current = selected_scope();
    if (request.scope == current) {
        m_last_tool_result = {{"status", "unchanged"}, {"edit_scope", AI::scope_name(current)}};
        m_tool_summary     = wxString::Format(_L("The edit scope is already %s."), scope_label(current));
        return false;
    }
    std::string preset;
    if (request.scope != AI::Scope::Object) {
        auto* tab = wxGetApp().get_tab(request.scope == AI::Scope::Process ? Preset::TYPE_PRINT : Preset::TYPE_FILAMENT);
        if (!tab || !tab->get_config())
            throw std::runtime_error("The requested preset is unavailable.");
        preset = tab->m_presets->get_edited_preset().name;
    }
    auto change = [this, current, to = request.scope, preset](wxString& note) -> json {
        // Matches selected_scope(): the combo lists the scopes in enum order.
        m_scope->SetSelection(int(to));
        // A settings context read in one scope says nothing about another.
        m_held_settings.clear();
        invalidate_proposal();
        note = m_tool_summary = wxString::Format(_L("Switched the edit scope to %s."), scope_label(to));
        json result           = {{"status", "switched"},
                                 {"previous_scope", AI::scope_name(current)},
                                 {"edit_scope", AI::scope_name(to)},
                                 {"message", "Read get_print_context again before proposing settings; earlier context IDs are stale."}};
        if (!preset.empty())
            result["preset"] = preset;
        return result;
    };
    // Object overrides touch one object and nothing shared, and a preset the
    // user already agreed to edit in this conversation needs no second question.
    // Both switch at once, with a line in the transcript so it does not go unseen.
    if (request.scope == AI::Scope::Object || m_agreed_presets.count({request.scope, preset}) > 0) {
        wxString note;
        m_last_tool_result = change(note);
        add_message(_L("Edit scope"), note + " " + from_utf8(request.reason));
        return false;
    }
    Confirmation confirmation;
    confirmation.call    = call;
    confirmation.stopped = {{"status", "stopped"},
                            {"edit_scope", AI::scope_name(current)},
                            {"message", "The user stopped the assistant without answering. The edit scope did not change."}};
    confirmation.answer  = [this, current, to = request.scope, preset, change](size_t choice, wxString& note) -> json {
        if (choice != 0) {
            note = m_tool_summary = wxString::Format(_L("Kept the edit scope %s."), scope_label(current));
            return {{"status", "declined"},
                    {"edit_scope", AI::scope_name(current)},
                    {"message", "The user kept the current edit scope. Do not ask again for this change; explain what they can do "
                                "instead."}};
        }
        m_agreed_presets.insert({to, preset});
        return change(note);
    };
    ask(std::move(confirmation), _L("Change the edit scope?"),
        {wxString::Format(_L("The assistant wants to switch from **%s** to **%s**."), scope_label(current), scope_label(request.scope)),
         from_utf8(request.reason),
         wxString::Format(_L("Edits will change the shared preset \"%s\" and every object that uses it. You will not be asked again "
                             "for this preset in this chat; each change still shows in the preview before you apply it."),
                          from_utf8(preset))},
        {wxString::Format(_L("Switch to %s"), scope_label(request.scope)), wxString::Format(_L("Keep %s"), scope_label(current))},
        _L("The assistant is waiting for you to confirm or keep the edit scope."));
    return true;
}

// An option box as it looks unselected and selected. It has a background of its own, so that
// it reads as something to choose, and takes the accent when it is the one selected. The
// box's own window colour stays the card's: that is what shows outside its rounded corners.
void AIPrintAssistantPanel::paint_option(StaticBox* box, bool selected)
{
    const wxColour fill(selected ? "#E5F0EE" : "#F8F8F8");
    box->SetBorderWidth(selected ? 2 : 1);
    box->SetBorderColor(StateColor(wxColour(selected ? "#009688" : "#DBDBDB")));
    box->SetBackgroundColor(StateColor(fill));
    std::function<void(wxWindow*)> inside = [&](wxWindow* window) {
        for (auto& item : m_theme_bindings)
            if (item.window.get() == window)
                item.background = fill;
        window->SetBackgroundColour(assistant_color(fill));
        for (auto& block : m_texts)
            if (block.label == window) {
                block.fill  = fill;
                block.width = -1;
            }
        window->Refresh();
        for (auto* child : window->GetChildren())
            inside(child);
    };
    for (auto* child : box->GetChildren())
        inside(child);
    box->Refresh();
}

// Clicking an option box selects it; the card's Confirm button answers with the selected one.
void AIPrintAssistantPanel::select_option(size_t serial, size_t option)
{
    if (!m_confirmation || m_confirmation->serial != serial || option >= m_confirmation->options.size())
        return;
    m_confirmation->selected = option;
    Freeze();
    for (size_t i = 0; i < m_confirmation->options.size(); ++i)
        if (auto* box = m_confirmation->options[i].get())
            paint_option(box, i == option);
    if (m_confirmation->confirm)
        m_confirmation->confirm->Enable();
    layout_chat(false);
    Thaw();
    if (option < m_confirmation->marks.size())
        show_marks(m_confirmation->marks[option], true);
}

// The marks of the selected option at full strength and the others faded, in the editor and in
// the sliced preview, which share a camera. turn_view brings them into sight: from below when
// all of them face down.
void AIPrintAssistantPanel::show_marks(const std::vector<size_t>& which, bool turn_view)
{
    for (auto* canvas : {m_plater->get_view3D_canvas3D(), m_plater->get_preview_canvas3D()})
        if (canvas != nullptr)
            canvas->emphasize_surface_marks(which);
    if (!turn_view || which.empty() || !m_confirmation)
        return;
    const bool below = std::all_of(which.begin(), which.end(),
                                   [&](size_t mark) { return mark < m_confirmation->undersides.size() && m_confirmation->undersides[mark]; });
    // On the plain model: in the sliced view the lines and the legend are in the way of a mark.
    if (m_plater->is_preview_shown()) {
        wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
        m_plater->select_view_3D("3D");
    }
    if (auto* canvas = m_plater->get_view3D_canvas3D(); canvas != nullptr)
        canvas->look_at_surface_marks(which, below);
    for (auto* canvas : {m_plater->get_view3D_canvas3D(), m_plater->get_preview_canvas3D()})
        if (canvas != nullptr)
            canvas->set_as_dirty();
}

void AIPrintAssistantPanel::clear_marks()
{
    for (auto* canvas : {m_plater->get_view3D_canvas3D(), m_plater->get_preview_canvas3D()})
        if (canvas != nullptr)
            canvas->set_surface_marks({});
}

// Brings one thing in the application's window into sight and highlights it, and says in the status
// line where it is, or why it cannot be shown.
json AIPrintAssistantPanel::point_at(const AI::GuideStep& step, wxWindow* from, const wxRect& from_place)
{
    json result;
    try {
        result = show_app_target(*m_plater, m_highlight, step, {{"assistant_scope", m_scope}});
    } catch (const std::exception& error) {
        result = {{"found", false}, {"message", error.what()}};
    }
    if (!result.value("found", false)) {
        // What was pointed at before is not what this step is about.
        m_highlight.hide();
        m_status->SetLabel(_L("That is not in the window as it is now."));
    } else if (!result.value("framed", true))
        m_status->SetLabel(_L("Its page is open, but the setting is not shown there now."));
    else if (result.contains("where"))
        m_status->SetLabel(wxString::Format(_L("Shown: %s"), from_utf8(result["where"].get<std::string>())));
    else
        m_status->SetLabel(_L("Shown in the window."));
    // An arrow from what was pressed to what is now highlighted.
    if (result.value("found", false) && result.value("framed", true)) {
        if (from != nullptr)
            m_highlight.point_from(from, m_body);
        else if (!from_place.IsEmpty())
            m_highlight.point_from(from_place);
    }
    script_event({{"event", "pointed_at"}, {"kind", step.kind}, {"id", step.id}, {"object_id", step.object_id}, {"result", result},
                  {"frame", {m_highlight.shown().x, m_highlight.shown().y, m_highlight.shown().width, m_highlight.shown().height}},
                  {"veil", m_highlight.veil_state()}});
    return result;
}

// show_in_app: the steps as a card, each with the button that points at its target. The first
// one that exists is shown at once: the user asked where it is.
json AIPrintAssistantPanel::show_guide(const AI::ChatToolCall& call)
{
    const auto guide = AI::parse_guide(call.arguments);
    // What the steps show under a short heading: a title of any length wraps, a heading does not.
    auto* card = add_card(guide.steps.size() == 1 ? _L("Where it is") : _L("Step by step"));
    add_text(card, "**" + from_utf8(guide.title) + "**");
    add_rule(card);
    json steps = json::array();
    bool       shown = false;
    size_t     found = 0, targets = 0;
    // The Show button of each step, where it has one.
    std::vector<wxWindow*> buttons(guide.steps.size(), nullptr);
    for (size_t i = 0; i < guide.steps.size(); ++i) {
        const auto& step = guide.steps[i];
        // A note is told in words and points at nothing: it has no button, and is not missing either.
        const bool note  = step.kind == "note";
        auto       check = note ? json{{"found", false}} : check_app_target(*m_plater, step, {{"assistant_scope", m_scope}});
        const bool there = check.value("found", false);
        found += there ? 1 : 0;
        targets += note ? 0 : 1;
        if (i > 0)
            add_rule(card);
        // Its number, what to do there, and the button that shows where.
        auto* row    = new wxBoxSizer(wxHORIZONTAL);
        auto* number = add_label(card, wxString::Format("%d", int(i + 1)), Label::Head_13, true);
        row->Add(number, 0, wxALIGN_TOP | wxTOP, FromDIP(2));
        row->AddSpacer(FromDIP(10));
        int   beside = number->GetBestSize().x + FromDIP(10);
        auto* text   = add_text(card, from_utf8(step.text));
        // add_text put it in the card with a gap under it; it belongs on the line with the rest.
        card->GetSizer()->Detach(text);
        card->GetSizer()->Remove(int(card->GetSizer()->GetItemCount()) - 1);
        row->Add(text, 1, wxALIGN_TOP);
        auto& block = m_texts.back();
        if (there) {
            auto* show = assistant_button(card, _L("Show"), false, "ai_locate");
            show->SetToolTip(_L("Show where this is"));
            show->Bind(wxEVT_BUTTON, [this, step, show](wxCommandEvent&) { point_at(step, show); });
            buttons[i] = show;
            row->AddSpacer(FromDIP(8));
            row->Add(show, 0, wxALIGN_TOP);
            beside += show->GetBestSize().x + FromDIP(8);
        }
        block.inset = beside;
        card->GetSizer()->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
        card->GetSizer()->AddSpacer(FromDIP(there || note ? 8 : 2));
        if (!there && !note)
            card->GetSizer()->Add(add_label(card, _L("This is not in the window of this version."), Label::Body_12, true), 0,
                                  wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
        json item = note ? json{{"kind", "note"}, {"shown", "as text, without a button"}} : json{{"kind", step.kind}, {"id", step.id}, {"found", there}};
        if (!there && check.contains("message"))
            item["message"] = check["message"];
        if (there && !shown) {
            shown = true;
            const auto pointed = point_at(step, buttons[i]);
            if (pointed.contains("where"))
                item["where"] = pointed["where"];
            if (!pointed.value("framed", true) && pointed.contains("message"))
                item["message"] = pointed["message"];
        }
        steps.push_back(std::move(item));
    }
    m_tool_summary = from_utf8(guide.title);
    script_event({{"event", "guide"}, {"title", guide.title}, {"steps", steps}});
    layout_chat();
    // A scripted run that keeps pictures presses every step and keeps one of each.
    if (m_script && m_script->script.contains("screenshots") && m_script->script["screenshots"].is_string()) {
        const auto prefix = m_script->script["screenshots"].get<std::string>() + "_guide" + std::to_string(++m_script->guides);
        save_screenshots(prefix, true);
        // The pictures let the event loop run, and the run's own timer with it: it is not to take
        // the pause for the end of the turn.
        const bool stepping  = std::exchange(m_script->stepping, true);
        bool       flown     = false;
        for (size_t i = 0; i < guide.steps.size() && m_script; ++i) {
            if (guide.steps[i].kind == "note")
                continue;
            const auto pointed = point_at(guide.steps[i], buttons[i]);
            if (!pointed.value("found", false))
                continue;
            // The first arrow of a card is let fly to its end, so that the record has one whole flight.
            if (!flown && m_highlight.arrow_due()) {
                flown = true;
                for (const auto until = wxGetLocalTimeMillis() + 4500; m_script && m_highlight.arrow_due() && wxGetLocalTimeMillis() < until;) {
                    wxYield();
                    wxMilliSleep(5);
                }
            }
            const auto path = prefix + "_step" + std::to_string(i + 1) + ".png";
            if (guide.steps[i].kind == "tool") {
                // The 3D view is not in a picture of the window: its own frame, with the veil painted on.
                auto* canvas = m_plater->get_view3D_canvas3D();
                if (canvas != nullptr && canvas->save_frame(path) && m_highlight.veiled() && canvas->get_wxglcanvas() != nullptr) {
                    wxBitmap frame(wxImage(from_utf8(path), wxBITMAP_TYPE_PNG));
                    if (frame.IsOk()) {
                        {
                            wxMemoryDC dc(frame);
                            wxGCDC     paint(dc);
                            const auto colour = m_highlight.veil_colour();
                            const auto veil   = wxRect(m_highlight.shown()).Inflate(FromDIP(2));
                            paint.SetPen(*wxTRANSPARENT_PEN);
                            paint.SetBrush(wxBrush(wxColour(colour.Red(), colour.Green(), colour.Blue(), (unsigned char) m_highlight.veil_strength())));
                            paint.DrawRectangle(canvas->get_wxglcanvas()->ScreenToClient(veil.GetPosition()), veil.GetSize());
                            paint_arrow(paint, canvas->get_wxglcanvas()->ClientToScreen(wxPoint(0, 0)));
                        }
                        frame.SaveFile(from_utf8(path), wxBITMAP_TYPE_PNG);
                    }
                }
            } else {
                // A page scrolls to its setting once the events of going there have run.
                wxYield();
                m_highlight.refresh();
                save_pointing(path);
            }
        }
        if (m_script)
            m_script->stepping = stepping;
    }
    return {{"status", found == targets ? "shown" : found ? "shown_in_part" : "nothing_found"},
            {"steps", std::move(steps)},
            {"note", "The user sees the steps as a card with a Show button each; the first was shown at once."}};
}

// ask_user: one decision. Each option is a box to select, with what it gains on one line and
// what it costs on the next; the first is the one the assistant recommends and starts
// selected. Nothing is answered until the user presses Confirm.
bool AIPrintAssistantPanel::ask_user(const AI::ChatToolCall& call)
{
    const auto   question = AI::parse_user_question(call.arguments);
    Confirmation confirmation;
    confirmation.call    = call;
    confirmation.serial  = ++m_confirmations;
    confirmation.stopped = {{"status", "stopped"}, {"message", "The user stopped the assistant without choosing."}};
    confirmation.answer  = [this, question](size_t choice, wxString& note) -> json {
        if (choice >= question.options.size()) {
            note = m_tool_summary = _L("You chose something else.");
            return {{"status", "other"},
                    {"message", "The user wants none of these options. Ask them in one short sentence what they would like instead."}};
        }
        note = m_tool_summary = wxString::Format(_L("You chose: %s"), from_utf8(question.options[choice].label));
        return {{"status", "answered"}, {"choice", question.options[choice].label}, {"option", choice + 1}};
    };
    // The places the options are about, each in a colour of its own on the model and on its
    // options. A place the features do not report, or on an object that has changed since, gets no mark.
    std::vector<std::string>                                marked;
    std::vector<std::pair<indexed_triangle_set, ColorRGBA>> meshes;
    confirmation.marks.assign(question.options.size(), {});
    std::string object_id = question.object_id;
    if (object_id.empty())
        if (auto* plate = m_plater->get_partplate_list().get_curr_plate())
            if (const auto objects = plate->get_objects_on_this_plate(); objects.size() == 1)
                object_id = std::to_string(objects.front()->id().id);
    for (size_t i = 0; i < question.options.size(); ++i)
        for (const auto& id : question.options[i].feature_ids) {
            auto at = size_t(std::find(marked.begin(), marked.end(), id) - marked.begin());
            if (at == marked.size()) {
                bool underside = false;
                auto mesh      = marked.size() < MARK_COLOURS.size() ? ai_feature_mark(*m_plater, object_id, id, &underside) : indexed_triangle_set{};
                if (mesh.indices.empty())
                    continue;
                ColorRGBA colour;
                decode_color(MARK_COLOURS[marked.size()], colour);
                meshes.emplace_back(std::move(mesh), colour);
                marked.push_back(id);
                confirmation.undersides.push_back(underside);
            }
            confirmation.marks[i].push_back(at);
        }
    if (marked.empty())
        confirmation.marks.clear();
    auto* card = add_card(_L("Your decision"));
    add_text(card, "**" + from_utf8(question.question) + "**");
    if (!marked.empty())
        add_text(card, _L("Each colour is a place marked on the model. Click an option to turn the view to its place."), true);
    std::vector<std::string> labels, located;
    for (size_t i = 0; i < question.options.size(); ++i) {
        const auto& option = question.options[i];
        auto*       box    = new StaticBox(card);
        box->SetCornerRadius(FromDIP(6));
        style_window(box);
        box->SetSizer(new wxBoxSizer(wxVERTICAL));
        // The colours of its places, its name, which wraps in a narrow sidebar, and the mark of the recommended one.
        auto* head   = new wxBoxSizer(wxHORIZONTAL);
        int   beside = 0;
        if (i < confirmation.marks.size() && !confirmation.marks[i].empty()) {
            std::vector<wxColour> colours;
            for (size_t mark : confirmation.marks[i])
                colours.emplace_back(MARK_COLOURS[mark]);
            auto* dots = new ColourDots(box, std::move(colours));
            head->Add(dots, 0, wxALIGN_TOP | wxTOP | wxRIGHT, FromDIP(4));
            beside += dots->GetMinSize().x + FromDIP(4);
        }
        auto* name = add_text(box, "**" + from_utf8(option.label) + "**");
        // add_text put it in the box with a gap under it; it belongs on the line with the rest.
        box->GetSizer()->Detach(name);
        box->GetSizer()->Remove(int(box->GetSizer()->GetItemCount()) - 1);
        head->Add(name, 1, wxALIGN_TOP);
        if (i == 0) {
            auto* tag = add_label(box, _L("Recommended"), Label::Body_12, true);
            head->AddSpacer(FromDIP(8));
            head->Add(tag, 0, wxALIGN_TOP | wxTOP, FromDIP(3));
            beside += tag->GetBestSize().x + FromDIP(8);
        }
        m_texts.back().inset = beside;
        box->GetSizer()->Add(head, 0, wxEXPAND | wxALL, FromDIP(10));
        add_text(box, wxString(L"✓  ") + from_utf8(option.gain));
        add_text(box, wxString(L"−  ") + from_utf8(option.cost), true);
        // A button for each setting the option is about, which shows where that setting is. A key
        // that is no setting of this build gets none.
        wxWrapSizer* places = nullptr;
        for (const auto& key : option.setting_keys) {
            const auto* def = print_config_def.get(key);
            if (def == nullptr)
                continue;
            if (places == nullptr)
                places = new wxWrapSizer(wxHORIZONTAL);
            auto* where = assistant_button(box, setting_title(key, *def), false, "ai_locate");
            where->SetToolTip(_L("Show where this setting is"));
            where->Bind(wxEVT_BUTTON, [this, key, where, object_id = question.object_id](wxCommandEvent&) { point_at({"setting", key, object_id, {}}, where); });
            places->Add(where, 0, wxRIGHT | wxBOTTOM, FromDIP(6));
            located.push_back(key);
        }
        if (places != nullptr)
            box->GetSizer()->Add(places, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(10));
        box->GetSizer()->AddSpacer(FromDIP(4));
        card->GetSizer()->Add(box, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
        paint_option(box, i == 0);
        // The whole box selects its option, while this is the question that is waiting. Its buttons do their own work.
        std::function<void(wxWindow*)> clickable = [&](wxWindow* window) {
            if (dynamic_cast<Button*>(window) != nullptr)
                return;
            window->SetCursor(wxCursor(wxCURSOR_HAND));
            window->Bind(wxEVT_LEFT_UP, [this, i, serial = confirmation.serial](wxMouseEvent& event) {
                event.Skip();
                CallAfter([this, i, serial] { select_option(serial, i); });
            });
            for (auto* child : window->GetChildren())
                clickable(child);
        };
        clickable(box);
        confirmation.options.emplace_back(box);
        labels.push_back(option.label);
    }
    auto* confirm = assistant_button(card, _L("Confirm"), true);
    confirm->Bind(wxEVT_BUTTON, [this, serial = confirmation.serial](wxCommandEvent&) {
        if (m_confirmation && m_confirmation->serial == serial && m_confirmation->selected)
            answer_confirmation(*m_confirmation->selected);
    });
    confirmation.buttons.emplace_back(confirm);
    confirmation.confirm = confirm;
    if (!question.options.empty())
        confirmation.selected = 0;
    else
        confirm->Disable();
    auto* other = activity_button(card, _L("Something else"));
    other->Bind(wxEVT_BUTTON, [this, count = question.options.size()](wxCommandEvent&) { answer_confirmation(count); });
    confirmation.buttons.emplace_back(other);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->Add(confirm, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
    actions->Add(other, 0, wxALIGN_CENTER_VERTICAL);
    card->GetSizer()->Add(actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    labels.push_back(to_utf8(_L("Something else")));
    auto* outcome = add_label(card, wxEmptyString, Label::Body_12, true);
    outcome->Hide();
    card->GetSizer()->Add(outcome, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    confirmation.outcome = outcome;
    // What the model was shown to arrive at these options, for whoever wants to check it.
    if (const auto measured = measurements_text(); !measured.empty()) {
        add_rule(card);
        add_details(card, _L("The measurements behind this"), [this, measured](wxPanel* content) { add_text(content, measured); });
    }
    m_confirmation       = std::move(confirmation);
    if (!marked.empty()) {
        for (auto* canvas : {m_plater->get_view3D_canvas3D(), m_plater->get_preview_canvas3D()})
            if (canvas != nullptr)
                canvas->set_surface_marks(meshes);
        // The option that starts selected shows its places; the view is left where the user has it.
        show_marks(m_confirmation->marks.front(), false);
    }
    if (m_script) {
        m_script->buttons = labels;
        json texts        = json::array({question.question});
        for (const auto& option : question.options)
            texts.push_back(option.label + " | gains: " + option.gain + " | costs: " + option.cost);
        script_event({{"event", "card"}, {"title", to_utf8(_L("Your decision"))}, {"texts", std::move(texts)}, {"buttons", labels}, {"marked", marked}, {"located", located}});
    }
    update_activity(_L("Waiting for your answer..."));
    set_busy(true);
    m_status->SetLabel(_L("The assistant is waiting for your decision."));
    layout_chat();
    return true;
}

bool AIPrintAssistantPanel::request_defaults(const AI::ChatToolCall& call, const AI::Proposal& proposal)
{
    const auto context = current_context(nullptr, proposal.object_id);
    // display_proposal reports a stale proposal with its own message.
    if (proposal.context_id != context.id)
        return false;
    const auto keys = AI::keep_default_changes(context, proposal);
    if (keys.empty())
        return false;
    // Ask only about a proposal that would otherwise go through.
    AI::Transaction checked;
    AI::prepare_apply(context, proposal, checked, keys);
    check_change_notes(proposal);
    const wxString changes = change_list(context, proposal, keys);
    Confirmation confirmation;
    confirmation.call    = call;
    confirmation.stopped = {{"status", "stopped"}, {"message", "The user stopped the assistant without answering. No settings changed."}};
    confirmation.answer  = [this, proposal, keys](size_t choice, wxString& note) -> json {
        if (choice != 0) {
            note           = _L("You kept the defaults.");
            m_tool_summary = _L("Kept the defaults; nothing was changed.");
            return {{"status", "declined"},
                    {"kept_default", keys},
                    {"message", "The user kept these settings at their defaults, so this proposal changed nothing. Propose the other "
                                "changes again without them, and do not propose these settings again."}};
        }
        note = _L("You allowed the change.");
        end_preview_if_edited();
        display_proposal(proposal, keys);
        return m_last_tool_result;
    };
    ask(std::move(confirmation), _L("Change settings that normally keep their defaults?"),
        {_L("The defaults of these settings already print well, so the assistant changes them only with your approval:"), changes,
         from_utf8(proposal.explanation)},
        {_L("Allow the change"), _L("Keep the defaults")}, _L("The assistant is waiting for you to allow the change or keep the defaults."));
    return true;
}

// Records a finished tool call. The history entry comes first: every tool call
// in it needs a result, whatever happens to the card.
void AIPrintAssistantPanel::record_tool_result(const AI::ChatToolCall& call, json result, bool failed, const std::vector<AI::ImageInput>& images)
{
    // A user message cannot sit between tool calls and their results.
    if (m_project_edited && result.is_object()) {
        result["application_event"] = PROJECT_EDITED_EVENT;
        m_project_edited            = false;
    }
    json message;
    try {
        message = AI::chat_tool_result(m_provider, call, result, failed, images);
    } catch (const std::exception&) {
        // Text that is not valid UTF-8 cannot be sent to the provider.
        failed  = true;
        result  = {{"message", "The tool result could not be encoded for the assistant."}};
        message = AI::chat_tool_result(m_provider, call, result, failed);
    }
    m_history.push_back(std::move(message));
    add_tool_card(call, result, failed);
    if (m_script) {
        script_look("during " + call.name);
        // The whole result is in the history; here only what tells the calls apart.
        json event = {{"event", "tool"}, {"name", call.name}, {"arguments", call.arguments}, {"failed", failed}};
        if (failed || result.dump().size() <= 600)
            event["result"] = result;
        script_event(std::move(event));
    }
}

// A cached feature report answers at once; otherwise poll_features records the
// result and resumes the queue.
bool AIPrintAssistantPanel::start_features(const AI::ChatToolCall& call)
{
    auto detection = std::make_unique<AIFeatureDetection>(*m_plater, call.arguments);
    if (detection->done()) {
        m_last_tool_result = features_result(*detection);
        return false;
    }
    m_features = FeaturesWait{call, std::move(detection), std::chrono::steady_clock::now()};
    update_activity(_L("Analysing the model..."));
    set_busy(true);
    m_timer.Start(100);
    return true;
}

json AIPrintAssistantPanel::features_result(AIFeatureDetection& detection)
{
    auto result = detection.take();
    for (const auto& [kind, count] : result["counts"].items()) {
        auto name = from_utf8(kind);
        name.Replace("_", " ");
        m_tool_summary += wxString::Format("%s%d %s", m_tool_summary.empty() ? "" : ", ", count.get<int>(), name);
    }
    m_last_features = result;
    return result;
}

void AIPrintAssistantPanel::poll_features()
{
    if (!m_features)
        return;
    try {
        if (!m_features->run->done()) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_features->since);
            if (seconds.count() >= 2)
                update_activity(wxString::Format(_L("Analysing the model... %ds"), int(seconds.count())));
            return;
        }
        m_timer.Stop();
        const auto wait = std::move(*m_features);
        m_features.reset();
        m_tool_summary.clear();
        json result;
        bool failed = false;
        try {
            result = features_result(*wait.run);
        } catch (const std::exception& error) {
            failed = true;
            result = {{"message", error.what()}};
        }
        record_tool_result(wait.call, std::move(result), failed);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

void AIPrintAssistantPanel::poll_slice()
{
    if (!m_slice)
        return;
    try {
        auto&      plater  = *m_plater;
        const auto elapsed = std::chrono::steady_clock::now() - m_slice->since;
        const bool active  = plater.is_background_process_slicing() || plater.is_background_process_running() ||
                            !plater.get_ui_job_worker().is_idle();
        json       result;
        if (plater.get_partplate_list().get_curr_plate_index() != m_slice->plate)
            result = {{"status", "plate_changed"}, {"message", "The active plate changed while slicing. Read fresh context before continuing."}};
        else if (active && elapsed < std::chrono::minutes(30)) {
            m_slice->started  = true;
            const int percent = int(plater.get_partplate_list().get_curr_plate()->get_slicing_percent());
            update_activity(percent > 0 ? wxString::Format(_L("Slicing plate... %d%%"), percent) : _L("Slicing plate..."));
            return;
        } else if (active)
            result = {{"status", "still_slicing"},
                      {"message", "Slicing is still running. Check the slice status later instead of starting another slice."}};
        else {
            result            = ai_slice_outcome(plater);
            const auto status = result.value("status", "");
            if (!m_slice->started && (status == "needs_slice" || status == "stale")) {
                // The native action returns without slicing when a check or the user stops it.
                if (elapsed < std::chrono::seconds(2))
                    return;
                result["status"]  = "not_started";
                result["message"] = "Slicing did not start. Resolve the errors in pre_slice_checks, or ask the user to slice and answer "
                                    "any slicer prompts.";
            }
        }
        m_timer.Stop();
        const auto call = m_slice->call;
        m_slice.reset();
        if (result.value("status", "") == "sliced") {
            note_slice(result);
            const int seconds = int(result.value("estimated_time_seconds", 0.0));
            m_tool_summary    = wxString::Format(_L("Estimated print time: %dh %02dm"), seconds / 3600, seconds / 60 % 60);
            if (result.contains("compared_with_previous_slice")) {
                const int before = int(result["compared_with_previous_slice"]["estimated_time_seconds"].value("before", 0.0));
                m_tool_summary += " " + wxString::Format(_L("(was %dh %02dm)"), before / 3600, before / 60 % 60);
            }
            if (const size_t warnings = result["print_warnings"].size() + result["warnings"].size())
                m_tool_summary += "\n" + wxString::Format(_L("Slicing warnings: %d"), int(warnings));
        } else
            m_tool_summary = from_utf8(result.value("error", result.value("message", "")));
        record_tool_result(call, std::move(result), false);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

void AIPrintAssistantPanel::start_generation(const AI::ChatToolCall& call)
{
    auto        request = AI::parse_generate_model(call.arguments);
    std::string volume_id;
    if (!request.object_id.empty())
        volume_id = std::to_string(ai_generated_part(*m_plater, request.object_id).id().id);
    if (AI::find_openscad().empty())
        throw std::runtime_error("OpenSCAD is not installed with this copy of Snapmaker Orca, so models cannot be generated from code. "
                                 "Use the native model tools instead.");
    auto run     = std::make_unique<AI::OpenSCADRun>(request.code);
    m_generation = GenerationWait{call, std::move(request), std::move(volume_id), std::move(run), std::chrono::steady_clock::now()};
    update_activity(_L("Generating model..."));
    set_busy(true);
    m_timer.Start(250);
}

void AIPrintAssistantPanel::poll_generation()
{
    if (!m_generation)
        return;
    try {
        if (!m_generation->run->done()) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_generation->since);
            if (seconds.count() >= 2)
                update_activity(wxString::Format(_L("Generating model... %ds"), int(seconds.count())));
            return;
        }
        m_timer.Stop();
        const auto wait = std::move(*m_generation);
        m_generation.reset();
        auto                        outcome = wait.run->take();
        json                        result;
        bool                        failed = false;
        std::vector<AI::ImageInput> images;
        if (outcome.ok) {
            try {
                result = import_generated(wait, std::move(outcome), images);
            } catch (const std::exception& error) {
                failed         = true;
                result         = {{"status", "failed"}, {"message", error.what()}};
                m_tool_summary = from_utf8(error.what());
            }
        } else {
            failed = true;
            result = {{"status", "failed"}, {"message", outcome.error}};
            if (!outcome.messages.empty())
                result["openscad_output"] = outcome.messages;
            m_tool_summary = from_utf8(outcome.error);
        }
        record_tool_result(wait.call, std::move(result), failed, images);
        update_activity(_L("Thinking..."));
        run_tools();
    } catch (const std::exception& error) {
        cancel_request(_L("Interrupted"));
        show_error(error);
    }
}

json AIPrintAssistantPanel::import_generated(const GenerationWait& wait, AI::OpenSCADRun::Result&& outcome, std::vector<AI::ImageInput>& images)
{
    auto card  = std::make_shared<GeneratedCard>();
    card->name = wait.request.name;
    if (!wait.volume_id.empty()) {
        const auto& part = ai_generated_part(*m_plater, wait.request.object_id);
        if (std::to_string(part.id().id) != wait.volume_id)
            throw std::runtime_error("The model changed while OpenSCAD was running. Read get_model_context again.");
        card->previous_mesh = part.mesh();
        card->previous      = *ai_generated_models().find(part);
    }
    std::optional<Vec3d> plate_center;
    if (auto* plate = m_plater->get_partplate_list().get_curr_plate())
        plate_center = plate->get_center_origin();
    auto edit       = AI::prepare_generated_model(m_plater->model(), std::move(outcome.mesh), wait.request, wait.volume_id, plate_center);
    card->object_id = edit.result["object_id"].get<std::string>();
    card->volume_id = edit.result["volume_id"].get<std::string>();
    {
        wxBusyCursor busy;
        commit_generated(std::move(edit), wait.volume_id.empty() ? "Add generated model" : "Rebuild generated model");
    }
    const ModelObject* object = nullptr;
    const ModelVolume* volume = nullptr;
    for (const auto* candidate : m_plater->model().objects)
        if (std::to_string(candidate->id().id) == card->object_id)
            for (const auto* part : candidate->volumes)
                if (std::to_string(part->id().id) == card->volume_id) {
                    object = candidate;
                    volume = part;
                }
    if (!volume)
        throw std::runtime_error("The generated model was not found after importing it.");
    ai_generated_models().record(*volume, wait.request.name, wait.request.code);
    card->mesh       = AI::mesh_fingerprint(volume->mesh().its);
    const auto size  = object->instance_bounding_box(0).size();
    auto       tenth = [](double value) { return std::round(value * 10.) / 10.; };
    json       result = {{"status", wait.volume_id.empty() ? "imported" : "rebuilt"},
                         {"object_id", card->object_id},
                         {"volume_id", card->volume_id},
                         {"size_mm", {tenth(size.x()), tenth(size.y()), tenth(size.z())}},
                         {"triangles", volume->mesh().facets_count()},
                         {"openscad_seconds", tenth(outcome.seconds)},
                         {"next", "The model is in the slicer now and the user can Discard it. Read get_model_context before other model "
                                  "edits. To change this model, call generate_model again with its object_id."}};
    if (!outcome.messages.empty())
        result["openscad_output"] = outcome.messages;
    // OpenSCAD calls a closed, valid solid "simple".
    const auto simple = outcome.summary.is_object() ? outcome.summary.value(json::json_pointer("/geometry/simple"), true) : true;
    if (!simple)
        result["manifold"] = false;
    if (!outcome.view_png_base64.empty() && !AI::uses_chat_completions(m_provider)) {
        images.push_back({"image/png", std::move(outcome.view_png_base64), 512, 512});
        result["rendered_view"] = "Attached: the imported mesh seen from the front left and above.";
    }
    const auto dimensions = wxString::Format(L"%g × %g × %g mm", tenth(size.x()), tenth(size.y()), tenth(size.z()));
    m_tool_summary        = from_utf8(card->name) + "\n" + dimensions;
    // The card is outside the activity disclosure, so Discard stays in view.
    auto* panel = add_card(wait.volume_id.empty() ? _L("Added a generated model") : _L("Rebuilt a generated model"));
    add_text(panel, "**" + from_utf8(card->name) + L"** · " + dimensions);
    add_text(panel, wait.volume_id.empty() ? _L("It is on the plate now. Ask for changes and the assistant rebuilds it in place.") :
                                             _L("Rebuilt in place, keeping its position and filament."));
    auto* discard = assistant_button(panel, _L("Discard"));
    panel->GetSizer()->Add(discard, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    auto* outcome_label = add_label(panel, wxEmptyString, Label::Body_12, true);
    outcome_label->Hide();
    panel->GetSizer()->Add(outcome_label, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    card->discard = discard;
    card->outcome = outcome_label;
    discard->Enable(!busy());
    discard->Bind(wxEVT_BUTTON, [this, weak = std::weak_ptr<GeneratedCard>(card)](wxCommandEvent&) {
        if (const auto card = weak.lock())
            discard_generated(card);
    });
    m_generated.push_back(std::move(card));
    layout_chat();
    return result;
}

void AIPrintAssistantPanel::discard_generated(const std::shared_ptr<GeneratedCard>& card)
{
    if (busy() || !card->active)
        return;
    auto finish = [this, &card](const wxString& text) {
        card->active = false;
        if (card->discard)
            card->discard->Disable();
        if (card->outcome) {
            card->outcome->SetLabel(text);
            card->outcome->Show();
        }
        layout_chat(false);
    };
    try {
        const ModelObject* object = nullptr;
        const ModelVolume* volume = nullptr;
        for (const auto* candidate : m_plater->model().objects)
            if (std::to_string(candidate->id().id) == card->object_id)
                for (const auto* part : candidate->volumes)
                    if (std::to_string(part->id().id) == card->volume_id) {
                        object = candidate;
                        volume = part;
                    }
        if (!volume || AI::mesh_fingerprint(volume->mesh().its) != card->mesh) {
            finish(_L("This model changed after it was generated, so Discard is no longer available. Use Undo instead."));
            return;
        }
        std::string outcome;
        if (!card->previous_mesh) {
            AI::PreparedModelEdit edit;
            edit.model         = m_plater->model();
            edit.model_changed = true;
            edit.model.delete_object(object->id());
            commit_generated(std::move(edit), "Discard generated model");
            finish(_L("Discarded. The model was removed from the plate."));
            outcome = "removed it from the plate";
        } else {
            auto edit = AI::prepare_generated_model(m_plater->model(), *card->previous_mesh,
                                                    {card->previous.name, card->previous.code, card->object_id}, card->volume_id,
                                                    std::nullopt);
            const auto restored_id = edit.result["volume_id"].get<std::string>();
            commit_generated(std::move(edit), "Discard generated model");
            for (const auto* candidate : m_plater->model().objects)
                for (const auto* part : candidate->volumes)
                    if (std::to_string(part->id().id) == restored_id)
                        ai_generated_models().record(*part, card->previous.name, card->previous.code);
            finish(_L("Discarded. The previous version is back."));
            outcome = "restored the version it replaced";
        }
        m_history.push_back(AI::chat_user_message(m_provider, "[Application event] The user discarded the generated model \"" +
                                                                  card->name + "\" (object " + card->object_id + "), which " + outcome +
                                                                  ". Read get_model_context before other model edits."));
        m_status->SetLabel(_L("Generated model discarded."));
    } catch (const std::exception& error) {
        show_error(error);
    }
}

// generate_model and Discard change the project directly, each with its own Undo
// step. During a pending live preview the change joins the preview instead, so
// Dismiss still restores the state from before the preview.
void AIPrintAssistantPanel::commit_generated(AI::PreparedModelEdit&& edit, const std::string& snapshot)
{
    end_preview_if_edited();
    if (m_preview && m_preview->pending() && m_preview->steps() > 0) {
        begin_preview();
        {
            Plater::SuppressSnapshots suppress(m_plater);
            ai_commit_model_edit(*m_plater, std::move(edit), snapshot);
        }
        m_preview->record(ai_model_context(*m_plater, false).id);
        update_preview();
        return;
    }
    ai_commit_model_edit(*m_plater, std::move(edit), snapshot);
    // An applied preview cannot be reverted over later changes.
    if (m_preview) {
        m_preview.reset();
        update_preview();
    }
}

// Every tool call in the history needs a result, or the provider rejects the next request.
void AIPrintAssistantPanel::abandon_tools()
{
    if (m_slice) {
        m_history.push_back(AI::chat_tool_result(m_provider, m_slice->call,
                                                 {{"status", "stopped"},
                                                  {"message", "The user stopped the assistant before slicing finished. The slicer may "
                                                              "still be slicing."}},
                                                 true));
        m_slice.reset();
    }
    if (m_confirmation) {
        m_history.push_back(AI::chat_tool_result(m_provider, m_confirmation->call, m_confirmation->stopped, true));
        for (const auto& button : m_confirmation->buttons)
            if (button)
                button->Disable();
        if (!m_confirmation->marks.empty())
            clear_marks();
        for (const auto& option : m_confirmation->options)
            if (auto* box = option.get()) {
                paint_option(box, false);
                std::function<void(wxWindow*)> plain = [&](wxWindow* window) {
                    window->SetCursor(wxNullCursor);
                    for (auto* child : window->GetChildren())
                        plain(child);
                };
                plain(box);
            }
        m_confirmation.reset();
    }
    if (m_features) {
        m_features->run->cancel();
        m_history.push_back(AI::chat_tool_result(
            m_provider, m_features->call,
            {{"status", "stopped"}, {"message", "The user stopped the assistant while the model was being analysed."}}, true));
        m_features.reset();
    }
    if (m_generation) {
        m_generation->run->cancel();
        m_history.push_back(AI::chat_tool_result(
            m_provider, m_generation->call,
            {{"status", "stopped"}, {"message", "The user stopped the assistant while OpenSCAD was running. Nothing was imported."}},
            true));
        m_generation.reset();
    }
    for (const auto& call : m_tool_queue)
        m_history.push_back(AI::chat_tool_result(m_provider, call, {{"message", "Not run: the user stopped the assistant."}}, true));
    m_tool_queue.clear();
}

void AIPrintAssistantPanel::begin_preview()
{
    const auto id = project_id(false, "before own edit");
    m_held_contexts.sync(id);
    m_held_settings.sync(id);
    if (m_preview && m_preview->pending()) {
        m_preview->verify(id);
        return;
    }
    AI::PreviewCheckpoint before;
    before.state.model         = m_plater->model();
    auto& bundle               = *wxGetApp().preset_bundle;
    before.state.mixes         = bundle.mixed_filaments;
    before.state.model_changed = before.state.mixes_changed = true;
    const auto selected                                     = m_plater->get_selection().get_object_idx();
    if (selected >= 0 && size_t(selected) < m_plater->model().objects.size())
        before.state.result = {{"object_id", std::to_string(m_plater->model().objects[selected]->id().id)}};
    before.presets = {bundle.prints.get_edited_preset().config, bundle.filaments.get_edited_preset().config,
                      bundle.printers.get_edited_preset().config};
    auto preview   = std::make_unique<AI::LivePreview>(std::move(before), id);
    m_plater->take_snapshot("AI assistant changes");
    m_preview = std::move(preview);
    update_preview();
}

// Edits made outside the assistant end its preview instead of blocking the chat.
// Restoring the checkpoint would overwrite them, so both sets of changes stay,
// and Undo still steps back through them.
void AIPrintAssistantPanel::end_preview_if_edited()
{
    if (!m_preview || m_preview->current(project_id(false, "preview check")))
        return;
    const bool pending = m_preview->pending(), shown = m_preview->steps() > 0;
    m_preview.reset();
    update_preview();
    if (!shown)
        return;
    m_project_edited = true;
    add_message(_L("Changed manually"),
                pending ? _L("The project changed outside the assistant, so the live preview ended. Your edits and the assistant's "
                             "changes are both kept, and Undo steps back through model changes. Keep chatting to continue from the "
                             "current model and settings, or start a new chat.") :
                          _L("The project changed after you applied the assistant's changes, so Revert is no longer available. Undo "
                             "steps back through model changes."));
    m_status->SetLabel(_L("Changed manually. The assistant will use the current project."));
}

void AIPrintAssistantPanel::record_preview()
{
    const auto id = note_project("after own edit");
    m_preview->record(id);
    m_held_contexts.edited(id);
    m_held_settings.edited(id);
    script_event({{"event", "own_edit"}, {"project", id}});
    m_last_tool_result = {{"status", "preview_updated"},
                          {"visible_in_slicer", true},
                          {"committed", false},
                          {"preview_steps", m_preview->steps()},
                          {"next", "Continue all remaining requested steps; do not wait for Apply. The context IDs you hold stay "
                                   "valid after this edit."}};
    update_preview();
    m_status->SetLabel(_L("Preview updated. Apply keeps it; Dismiss removes it."));
}

void AIPrintAssistantPanel::update_preview()
{
    const bool pending = m_preview && m_preview->pending();
    m_preview_bar->Show(m_preview && m_preview->steps() > 0);
    m_apply->Show(pending);
    m_dismiss->Show(pending);
    m_revert->Show(m_preview && !pending);
    m_preview_label->SetLabel(
        m_preview ? wxString::Format(pending ? _L("Live preview (%d)") : _L("Applied (%d)"), int(m_preview->steps())) : _L("Live preview"));
    m_preview_bar->Layout();
    set_busy(busy());
}

void AIPrintAssistantPanel::accept_preview()
{
    try {
        if (!m_preview || busy())
            return;
        // Manual edits already ended the preview with every change kept.
        end_preview_if_edited();
        if (!m_preview)
            return;
        m_preview->accept(ai_model_context(*m_plater, false).id);
        update_preview();
        mark_change_record("applied");
        m_status->SetLabel(_L("Changes applied."));
        add_message(_L("Changes applied"), _L("Kept all preview changes. Slice to inspect the print result."));
        m_history.push_back(AI::chat_user_message(m_provider, "[Application event] The user applied the complete live preview. "
                                                              "All previewed model, color and setting edits are accepted."));
    } catch (const std::exception& error) {
        show_error(error);
    }
}

bool AIPrintAssistantPanel::restore_preview(bool notify)
{
    try {
        if (!m_preview)
            return true;
        cancel_request();
        end_preview_if_edited();
        if (!m_preview)
            return true;
        if (m_preview->steps() == 0) {
            m_preview.reset();
            update_preview();
            return true;
        }
        auto                                    before          = m_preview->before(ai_model_context(*m_plater, false).id);
        const bool                              pending         = m_preview->pending();
        auto&                                   bundle          = *wxGetApp().preset_bundle;
        const std::array<DynamicPrintConfig, 3> current         = {bundle.prints.get_edited_preset().config,
                                                                   bundle.filaments.get_edited_preset().config,
                                                                   bundle.printers.get_edited_preset().config};
        auto                                    restore_presets = [&](const std::array<DynamicPrintConfig, 3>& values) {
            const std::array<PresetCollection*, 3> collections = {&bundle.prints, &bundle.filaments, &bundle.printers};
            const std::array<Preset::Type, 3>      types = {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER};
            for (size_t i = 0; i < collections.size(); ++i) {
                if (collections[i]->get_edited_preset().config == values[i])
                    continue;
                collections[i]->get_edited_preset().config = values[i];
                auto* tab                                  = wxGetApp().get_tab(types[i]);
                tab->reload_config();
                tab->update_dirty();
            }
        };
        Plater::SuppressSnapshots suppress(m_plater);
        try {
            restore_presets(before.presets);
            ai_commit_model_edit(*m_plater, std::move(before.state), "Dismiss assistant preview");
        } catch (...) {
            restore_presets(current);
            m_plater->on_config_change(bundle.full_config());
            throw;
        }
        m_preview.reset();
        invalidate_proposal();
        update_preview();
        mark_change_record(pending ? "dismissed" : "reverted");
        m_status->SetLabel(pending ? _L("Preview dismissed.") : _L("Changes reverted."));
        if (notify) {
            add_message(pending ? _L("Preview dismissed") : _L("Changes reverted"),
                        _L("Restored the models, colors and settings from before the preview."));
            m_history.push_back(AI::chat_user_message(m_provider, "[Application event] The entire assistant preview was removed. "
                                                                  "Models, mixing recipes and settings were restored."));
        }
        return true;
    } catch (const std::exception& error) {
        show_error(error);
        return false;
    }
}

void AIPrintAssistantPanel::display_proposal(AI::Proposal proposal, const t_config_option_keys& confirmed_defaults)
{
    ModelObject* object  = nullptr;
    const auto   context = current_context(&object, proposal.object_id);
    if (proposal.context_id != context.id || proposal.object_id != context.public_context.at("object_id")) {
        // The refusal carries the ID as it is worked out here, so the next try matches it whatever made
        // the one that was sent differ.
        m_refusal = {{"settings_context",
                      {{"context_id", context.id}, {"object_id", context.public_context.at("object_id")}, {"edit_scope", AI::scope_name(context.scope)}}}};
        throw std::runtime_error("That settings context ID does not match the settings as they are now. The current one is attached as "
                                 "settings_context: repeat the change with its context_id and object_id, after get_print_context if you "
                                 "need the current values.");
    }
    if (proposal.outcome != "propose_changes") {
        m_last_tool_result = {{"status", "no_changes"}};
        m_tool_summary     = from_utf8(proposal.explanation);
        add_message(_L("Assistant"), from_utf8(proposal.explanation));
        return;
    }
    check_change_notes(proposal);
    AI::Transaction transaction;
    auto            candidate = AI::prepare_apply(context, proposal, transaction, confirmed_defaults);
    if (target_tab())
        validate_preset_candidate(candidate);
    begin_preview();
    {
        Plater::SuppressSnapshots suppress(m_plater);
        if (context.scope == AI::Scope::Object)
            commit(*object, std::move(candidate), _L("Preview AI print settings"));
        else
            commit_preset(std::move(candidate));
    }
    record_preview();
    invalidate_proposal();
    m_tool_summary = from_utf8(proposal.explanation);
    for (const auto& key : transaction.changed_keys) {
        const auto* def = print_config_def.get(key);
        m_tool_summary += "\n\n" + from_utf8(def->label + "\n" + AI::setting_value(context.effective, key).dump() + "  ->  " +
                                             AI::setting_value(proposal.changes, key).dump());
    }
    if (context.scope != AI::Scope::Object)
        m_tool_summary += "\n\n" + _L("This preview affects the edited preset and objects that use it.");
    json changes = json::array();
    for (const auto& key : transaction.changed_keys) {
        json change = {{"key", key}, {"before", AI::setting_value(context.effective, key)}, {"after", AI::setting_value(proposal.changes, key)}};
        if (const auto note = proposal.notes.find(key); note != proposal.notes.end())
            change.update({{"why", note->second.why},
                           {"basis", note->second.basis},
                           {"reference", note->second.reference},
                           {"impact", note->second.impact}});
        changes.push_back(std::move(change));
    }
    record_change({{"kind", "settings"},
                   {"scope", AI::scope_name(context.scope)},
                   {"object", object ? object->name : std::string()},
                   {"explanation", proposal.explanation},
                   {"changes", std::move(changes)}});
    // The same changes where the user sees them without opening the activity:
    // values, the reason for each and what the setting does.
    // A row per setting, with its values as the settings tabs show them; the keys, the stored
    // values and the slicer's own description are behind the line at the bottom.
    // One card for the turn: a second change to the same object or preset is folded into it.
    const auto& keys   = transaction.changed_keys;
    const auto  target = std::string(AI::scope_name(context.scope)) + ":" + (context.scope == AI::Scope::Object ? proposal.object_id : std::string());
    if (!m_turn_settings || !m_turn_settings->card || m_turn_settings->target != target) {
        m_turn_settings.emplace();
        m_turn_settings->target    = target;
        m_turn_settings->object_id = context.scope == AI::Scope::Object ? context.public_context.value("object_id", std::string()) : std::string();
        m_turn_settings->where  = context.scope != AI::Scope::Object ? _L("In the shared preset, for every object that uses it") :
                                  object                             ? wxString::Format(_L("On %s only"), from_utf8(object->name)) :
                                                                       _L("On this object only");
    }
    auto& turn = *m_turn_settings;
    for (const auto& key : keys) {
        auto row = turn.rows.find(key);
        if (row == turn.rows.end()) {
            turn.keys.push_back(key);
            row                = turn.rows.emplace(key, TurnSettings::Row{}).first;
            row->second.before = AI::setting_value(context.effective, key);
        }
        row->second.after = AI::setting_value(proposal.changes, key);
        if (const auto note = proposal.notes.find(key); note != proposal.notes.end()) {
            row->second.why    = from_utf8(note->second.why);
            row->second.effect = note->second.impact == "small" ? _L("Small effect on the print") :
                                 note->second.impact == "large" ? _L("Large effect on the print") :
                                                                  _L("Medium effect on the print");
        }
    }
    turn.details += (turn.details.empty() ? wxString() : wxString("\n---\n\n")) + change_list(context, proposal, keys);
    show_turn_settings();
}

// The turn's settings card, built again from everything the turn has changed so far. A setting
// that is back at the value the turn found is not a change: it is named in one line instead.
void AIPrintAssistantPanel::show_turn_settings()
{
    auto&                    turn = *m_turn_settings;
    std::vector<std::string> changed;
    wxString                 undone;
    for (const auto& key : turn.keys) {
        if (turn.rows.at(key).after != turn.rows.at(key).before)
            changed.push_back(key);
        else
            undone += (undone.empty() ? wxString() : wxString(", ")) + setting_title(key, *print_config_def.get(key));
    }
    const auto title = changed.empty()     ? _L("No settings changed") :
                       changed.size() == 1 ? _L("1 setting changed") :
                                             wxString::Format(_L("%d settings changed"), int(changed.size()));
    wxPanel* card = turn.card.get();
    Freeze();
    if (card == nullptr) {
        card      = add_card(title);
        turn.card = card;
    } else {
        forget_texts(card);
        card->GetSizer()->Clear(true);
        card->GetSizer()->Add(add_label(card, title, Label::Head_13), 0, wxEXPAND | wxALL, FromDIP(10));
        // Below whatever the turn has shown since, a decision for one: the changes follow what led to them.
        m_messages->Detach(card);
        m_messages->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    }
    card->GetSizer()->Add(add_label(card, turn.where, Label::Body_12, true), 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    for (const auto& key : changed) {
        const auto* def = print_config_def.get(key);
        const auto& row = turn.rows.at(key);
        add_setting_row(card, setting_title(key, *def), readable_setting_value(*def, row.before), readable_setting_value(*def, row.after),
                        row.why, row.effect, [this, key, object_id = turn.object_id](wxWindow* button) { point_at({"setting", key, object_id, {}}, button); });
    }
    if (!undone.empty()) {
        add_rule(card);
        card->GetSizer()->AddSpacer(FromDIP(8));
        add_text(card, wxString::Format(_L("Tried and put back: %s"), undone), true);
    }
    add_rule(card);
    add_details(card, _L("What these settings do"), [this, text = turn.details](wxPanel* content) { add_text(content, text); });
    Thaw();
    layout_chat();
}

// A change that cites a feature must cite one get_model_features reported, so a
// reason cannot be made up from an id the model never read.
void AIPrintAssistantPanel::check_change_notes(const AI::Proposal& proposal) const
{
    if (proposal.object_id.empty())
        return;
    for (const auto& [key, note] : proposal.notes) {
        if (note.basis != "feature")
            continue;
        std::vector<std::string> ids;
        boost::split(ids, note.reference, boost::is_any_of(", "), boost::token_compress_on);
        for (const auto& id : ids)
            if (!id.empty() && !ai_reported_feature(proposal.object_id, id))
                throw std::runtime_error("The change to " + key + " cites the feature " + id +
                                         ", which get_model_features has not reported for this object. Read it, then cite an id "
                                         "from its result, or give another basis.");
    }
}

void AIPrintAssistantPanel::display_model_operation(AI::ModelOperation operation)
{
    if (const auto current = project_id(true, "edit check"); operation.context_id != current) {
        // An id that only the assistant's own edits have made old still names a project it knows.
        const auto state = project_id(false, "edit check");
        if (m_script)
            script_event({{"event", "old_context_id"},
                          {"sent", operation.context_id},
                          {"current", current},
                          {"project", state},
                          {"held_for_project", m_held_contexts.state()},
                          {"held", m_held_contexts.ids()},
                          {"current_again", ai_model_context(*m_plater).id},
                          {"project_again", ai_model_context(*m_plater, false).id}});
        m_held_contexts.sync(state);
        const bool held = m_held_contexts.holds(operation.context_id);
        script_event({{"event", "old_context_id_verdict"}, {"accepted", held}});
        if (!held) {
            // For whoever reads the log afterwards: which pieces of the project differ from what the
            // assistant last read or left.
            AI::ContextParts now;
            ai_model_context(*m_plater, false, &now);
            const auto  changes = AI::changed_context_parts(m_known_parts, now);
            std::string named;
            for (size_t i = 0; i < changes.size() && i < 12; ++i)
                named += "\n  " + changes[i]["piece"].get<std::string>() + ": " + changes[i]["before"].dump() + " -> " + changes[i]["after"].dump();
            BOOST_LOG_TRIVIAL(warning) << "Print assistant: refused model context ID " << operation.context_id << " (current " << current
                                       << ", project " << state << "). Pieces of the project changed since the assistant last read or "
                                       << "edited it: " << changes.size() << named;
            script_event({{"event", "context_id_refused"}, {"pieces", changes.size()}, {"changes", changes}});
            // The refusal carries the project as it is, and its id is good for the next try.
            auto fresh = ai_model_context(*m_plater);
            m_held_contexts.issue(fresh.id, note_project("refusal"));
            if (m_script)
                m_script->model_id = fresh.id;
            m_refusal = {{"model_context", std::move(fresh.data)}};
            throw std::runtime_error(
                m_pending && operation.context_id == m_pending->id ?
                    "That is a print-settings context ID, which a model edit does not take. The current model context is attached: "
                    "repeat the edit with its context_id." :
                    "That context ID does not match the project as it is now: the models, settings or filaments were changed outside "
                    "this conversation, or the ID is of another kind. The current model context is attached: check that the IDs and "
                    "sizes you rely on still hold, then repeat the edit with its context_id.");
        }
        operation.context_id = current;
    }
    std::unique_ptr<AI::PreparedModelEdit> prepared;
    if (operation.operation != "open_editor" && operation.operation != "native_action") {
        wxBusyCursor busy;
        prepared = std::make_unique<AI::PreparedModelEdit>(ai_prepare_model_edit(*m_plater, operation));
        if (!operation.object_id.empty())
            prepared->result["object_id"] = operation.object_id;
    }
    if (!prepared && m_preview && m_preview->pending() && m_preview->steps() > 0)
        throw std::runtime_error("This tool requires interaction in the native workspace. Complete the automatic preview first; "
                                 "the user can Apply or Dismiss it before opening a native editor or action.");
    invalidate_proposal();
    wxString description;
    for (const auto* object : m_plater->model().objects)
        if (std::to_string(object->id().id) == operation.object_id) {
            description += from_utf8(object->name);
            for (const auto* volume : object->volumes)
                if (std::to_string(volume->id().id) == operation.volume_id)
                    description += " / " + from_utf8(volume->name);
            description += "\n\n";
        }
    auto review_parameters = operation.parameters;
    if (operation.operation == "add_text" || operation.operation == "edit_text") {
        review_parameters["mode"] = operation.parameters.value("mode", "raised");
        review_parameters["bold"] = operation.parameters.value("bold", true);
    }
    for (auto it = review_parameters.begin(); it != review_parameters.end(); ++it) {
        if (it.key() == "instance_id" || it.key() == "other_volume_id")
            continue;
        auto label = from_utf8(it.key());
        label.Replace("_mm", " (mm)");
        label.Replace("_percent", " (%)");
        label.Replace("_degrees", " (degrees)");
        label.Replace("_", " ");
        if (!label.empty())
            label[0] = wxToupper(label[0]);
        // Keep user-provided lettering and names exactly as entered.
        const auto value = (it.key() == "text" || it.key() == "name") ? from_utf8(it.value().get<std::string>()) :
                                                                        readable_model_value(it.value());
        description += label + ": " + value + "\n";
    }
    if (prepared && prepared->mixes_changed) {
        wxString    recipe = _L("Mixing recipe:");
        const auto& result = prepared->result;
        for (size_t i = 0; i < result["components"].size(); ++i)
            recipe += "\n" +
                      wxString::Format(_L("Filament %d: %d%%"), result["components"][i].get<int>(), result["percentages"][i].get<int>());
        recipe += "\n" + _L("Approximate preview color:") + " " + from_utf8(result.value("preview_color", ""));
        description += "\n" + recipe;
    }
    if (prepared) {
        begin_preview();
        const auto details = prepared->result;
        {
            Plater::SuppressSnapshots suppress(m_plater);
            ai_commit_model_edit(*m_plater, std::move(*prepared), "Preview assistant model changes");
        }
        record_preview();
        record_change({{"kind", "model"}, {"operation", operation.operation}, {"parameters", operation.parameters}});
        m_last_tool_result["operation_result"] = details;
        m_tool_summary                         = description + "\n\n" + _L("Visible in the live preview.");
    } else {
        // Interactive handoffs remain visible; the user must be able to act
        // without discovering a button buried inside the tool history.
        auto* card = add_card(model_action_label(operation.operation));
        add_text(card, description);
        add_text(card, _L("This step needs interaction in the workspace."));
        m_native_apply = assistant_button(card, operation.operation == "open_editor" ? _L("Open editor") : _L("Run workspace action"), true);
        auto* dismiss = assistant_button(card, _L("Dismiss"));
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        actions->Add(m_native_apply, 0, wxRIGHT, FromDIP(6));
        actions->Add(dismiss);
        card->GetSizer()->Add(actions, 0, wxALL, FromDIP(10));
        const auto* button = m_native_apply;
        m_native_apply->Bind(wxEVT_BUTTON, [this, button](wxCommandEvent&) {
            if (m_native_apply == button && m_model_operation)
                apply_model_operation();
        });
        dismiss->Bind(wxEVT_BUTTON, [this, button, dismiss](wxCommandEvent&) {
            if (m_native_apply == button)
                invalidate_proposal();
            dismiss->Disable();
        });
        m_model_operation  = std::move(operation);
        m_last_tool_result = {{"status", "requires_user_interaction"}, {"committed", false}};
        m_tool_summary     = _L("This step needs interaction in the workspace.");
    }
    set_busy(busy());
    layout_chat();
}

void AIPrintAssistantPanel::apply_model_operation()
{
    try {
        if (!m_model_operation)
            return;
        end_preview_if_edited();
        if (m_preview && m_preview->pending() && m_preview->steps() > 0)
            throw std::runtime_error("Apply or Dismiss the live preview before using a native workspace tool.");
        if (ai_model_context(*m_plater).id != m_model_operation->context_id)
            throw std::runtime_error("The model, selection or filaments changed. Ask for a fresh workspace action.");
        const auto result = ai_run_native_model_tool(*m_plater, *m_model_operation);
        m_preview.reset();
        update_preview();
        invalidate_proposal();
        add_message(_L("Workspace action"), result.value("status", "") == "cancelled" ?
                                                _L("Cancelled.") :
                                                _L("Continue in the workspace. Native dialogs or background work may still be active."));
        m_history.push_back(AI::chat_user_message(m_provider, "[Application event] " + result.dump()));
        layout_chat();
    } catch (const std::exception& error) {
        invalidate_proposal();
        show_error(error);
    }
}

AI::Scope AIPrintAssistantPanel::selected_scope() const
{
    switch (m_scope->GetSelection()) {
    case 1: return AI::Scope::Process;
    case 2: return AI::Scope::Filament;
    default: return AI::Scope::Object;
    }
}

Tab* AIPrintAssistantPanel::target_tab() const
{
    if (selected_scope() == AI::Scope::Object)
        return nullptr;
    auto* tab = wxGetApp().get_tab(selected_scope() == AI::Scope::Process ? Preset::TYPE_PRINT : Preset::TYPE_FILAMENT);
    if (!tab || !tab->get_config())
        throw std::runtime_error("The selected preset is unavailable.");
    return tab;
}

void AIPrintAssistantPanel::add_images()
{
    try {
        wxFileDialog dialog(this, _L("Attach screenshots or print photos"), wxEmptyString, wxEmptyString,
                            "PNG or JPEG images (*.png;*.jpg;*.jpeg)|*.png;*.jpg;*.jpeg", wxFD_OPEN | wxFD_FILE_MUST_EXIST | wxFD_MULTIPLE);
        if (dialog.ShowModal() != wxID_OK)
            return;
        wxArrayString paths;
        dialog.GetPaths(paths);
        if (m_images.size() + paths.size() > AI::MAX_IMAGES)
            throw std::runtime_error("Attach at most four images.");
        std::vector<AI::ImageInput> attachments;
        std::vector<wxBitmap>       thumbnails;
        for (const auto& path : paths) {
            wxFile file(path);
            if (!file.IsOpened() || file.Length() <= 0 || file.Length() > 20 * 1024 * 1024)
                throw std::runtime_error("Choose PNG or JPEG files smaller than 20 MiB.");
            std::string original(size_t(file.Length()), '\0');
            if (file.Read(original.data(), original.size()) != original.size())
                throw std::runtime_error("Could not read the image file.");
            AI::validate_image_file(original);
            wxMemoryInputStream input(original.data(), original.size());
            wxImage             decoded;
            if (!decoded.LoadFile(input) || (decoded.GetType() != wxBITMAP_TYPE_PNG && decoded.GetType() != wxBITMAP_TYPE_JPEG))
                throw std::runtime_error("Could not read a PNG or JPEG image.");
            if (int64_t(decoded.GetWidth()) * decoded.GetHeight() > 40000000)
                throw std::runtime_error("Choose images of at most 40 megapixels.");
            const double scale = std::min(1., 1568. / std::max(decoded.GetWidth(), decoded.GetHeight()));
            if (scale < 1.)
                decoded.Rescale(std::max(1, int(decoded.GetWidth() * scale)), std::max(1, int(decoded.GetHeight() * scale)),
                                wxIMAGE_QUALITY_HIGH);
            // A new RGB image strips EXIF, file paths, and other original metadata.
            wxImage    clean(decoded.GetWidth(), decoded.GetHeight());
            const auto pixels = size_t(clean.GetWidth()) * clean.GetHeight();
            std::memcpy(clean.GetData(), decoded.GetData(), pixels * 3);
            if (decoded.HasAlpha()) {
                for (size_t i = 0; i < pixels; ++i)
                    for (size_t channel = 0; channel < 3; ++channel)
                        clean.GetData()[3 * i + channel] = static_cast<unsigned char>(
                            (int(clean.GetData()[3 * i + channel]) * decoded.GetAlpha()[i] + 255 * (255 - decoded.GetAlpha()[i])) / 255);
            }
            clean.SetOption(wxIMAGE_OPTION_QUALITY, 85);
            wxMemoryOutputStream output;
            if (!clean.SaveFile(output, wxBITMAP_TYPE_JPEG))
                throw std::runtime_error("Could not prepare the image attachment.");
            std::string bytes(output.GetSize(), '\0');
            output.CopyTo(bytes.data(), bytes.size());
            attachments.push_back({"image/jpeg", to_utf8(wxBase64Encode(bytes.data(), bytes.size())), clean.GetWidth(), clean.GetHeight()});
            const double thumb_scale = std::min(double(FromDIP(80)) / clean.GetWidth(), double(FromDIP(54)) / clean.GetHeight());
            thumbnails.emplace_back(clean.Scale(std::max(1, int(clean.GetWidth() * thumb_scale)),
                                                std::max(1, int(clean.GetHeight() * thumb_scale)), wxIMAGE_QUALITY_HIGH));
        }
        AI::image_context(attachments);
        for (size_t i = 0; i < attachments.size(); ++i) {
            m_images.push_back(std::move(attachments[i]));
            m_thumbnails.push_back(std::move(thumbnails[i]));
            m_image_list->Append(wxFileName(paths[i]).GetFullName());
        }
        m_image_list->SetSelection(int(m_images.size()) - 1);
        invalidate_proposal();
        preview_image();

    } catch (const std::exception& error) {
        show_error(error);
    }
}

void AIPrintAssistantPanel::remove_image()
{
    const int index = m_image_list->GetSelection();
    if (index == wxNOT_FOUND)
        return;
    m_images.erase(m_images.begin() + index);
    m_thumbnails.erase(m_thumbnails.begin() + index);
    m_image_list->Delete(index);
    if (!m_images.empty())
        m_image_list->SetSelection(std::min(index, int(m_images.size()) - 1));
    invalidate_proposal();
    preview_image();
}

void AIPrintAssistantPanel::preview_image()
{
    const int index = m_image_list->GetSelection();
    m_image_preview->SetBitmap(index == wxNOT_FOUND ? wxNullBitmap : m_thumbnails[size_t(index)]);
    m_remove_image->Enable(!busy() && index != wxNOT_FOUND);
    m_attachments->Show(!m_images.empty());
    m_add_images->Enable(!busy() && m_images.size() < AI::MAX_IMAGES);
    m_composer->Layout();
    Layout();
}

void AIPrintAssistantPanel::validate_preset_candidate(const DynamicPrintConfig& config)
{
    // Compose filament vectors exactly as the slicer does, without touching the
    // live presets or the tabs' pointers into their edited configurations.
    PresetBundle staged(*wxGetApp().preset_bundle);
    auto&        presets               = selected_scope() == AI::Scope::Process ? staged.prints : staged.filaments;
    presets.get_edited_preset().config = config;
    const auto errors                  = staged.full_config().validate(true);
    if (!errors.empty())
        throw std::runtime_error("Preset validation failed for " + errors.begin()->first + ": " + errors.begin()->second);
}

void AIPrintAssistantPanel::commit_preset(DynamicPrintConfig config)
{
    validate_preset_candidate(config);
    auto*      tab             = target_tab();
    auto&      bundle          = *wxGetApp().preset_bundle;
    const auto before_print    = bundle.prints.get_edited_preset().config;
    const auto before_filament = bundle.filaments.get_edited_preset().config;
    const auto before_printer  = bundle.printers.get_edited_preset().config;
    const auto before_project  = bundle.project_config;
    auto       notify          = [&] {
        m_plater->on_config_change(bundle.full_config());
        if (auto* model_tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab()))
            model_tab->update_model_config();
        m_plater->schedule_background_process();
        m_plater->update_title_dirty_status();
    };
    try {
        tab->load_config(config);
        if (*tab->get_config() != config || bundle.project_config != before_project ||
            (selected_scope() != AI::Scope::Process && bundle.prints.get_edited_preset().config != before_print) ||
            (selected_scope() != AI::Scope::Filament && bundle.filaments.get_edited_preset().config != before_filament) ||
            bundle.printers.get_edited_preset().config != before_printer)
            throw std::runtime_error("These settings require additional dependent changes. The proposal was rolled back; include those "
                                     "changes in a new proposal.");
        notify();
    } catch (...) {
        bundle.prints.get_edited_preset().config    = before_print;
        bundle.filaments.get_edited_preset().config = before_filament;
        bundle.printers.get_edited_preset().config  = before_printer;
        bundle.project_config                       = before_project;
        for (const auto type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT, Preset::TYPE_PRINTER}) {
            auto* changed_tab = wxGetApp().get_tab(type);
            changed_tab->reload_config();
            changed_tab->update_dirty();
        }
        notify();
        throw;
    }
}

AI::Context AIPrintAssistantPanel::current_context(ModelObject** object, const std::string& object_id, bool inspect)
{
    if (m_plater->printer_technology() != ptFFF)
        throw std::runtime_error("The print assistant currently supports filament printing only.");
    auto* plate    = m_plater->get_partplate_list().get_curr_plate();
    auto* selected = selected_scope() == AI::Scope::Object ?
                         AI::resolve_settings_object(plate ? plate->get_objects_on_this_plate() : ModelObjectPtrs{}, object_id) :
                         nullptr;
    if (selected_scope() == AI::Scope::Object && !selected && !inspect)
        throw std::runtime_error("Specify object_id from the active plate inventory before changing object settings.");
    auto inherited = wxGetApp().preset_bundle->full_config();
    // Match the plate settings layered into the object's effective configuration.
    if (plate && selected_scope() == AI::Scope::Object)
        inherited.apply(*plate->config());
    auto*      tab      = target_tab();
    const auto identity = (tab ? tab->m_presets->get_edited_preset().name : std::string()) +
                          ":plate:" + std::to_string(m_plater->get_partplate_list().get_curr_plate_index());
    const auto  images = AI::image_context(m_turn_images);
    AI::Context context;
    if (tab)
        context = AI::capture_preset_context(inherited, selected_scope(), *tab->get_config(), identity, images);
    else if (selected) {
        try {
            context = AI::capture_context(inherited, *selected, selected_scope(), tab ? tab->get_config() : nullptr, identity, images);
        } catch (const std::runtime_error& error) {
            if (!inspect)
                throw;
            context = AI::capture_read_context(inherited, selected, selected_scope(), tab ? tab->get_config() : nullptr, identity, images);
            context.public_context["editing_unavailable"] = error.what();
        }
    } else
        context = AI::capture_read_context(inherited, nullptr, selected_scope(), tab ? tab->get_config() : nullptr, identity, images);
    context.public_context["plate_context"] = ai_plate_context(*m_plater);
    context.public_context["read_only"]     = context.read_only;
    if (object != nullptr)
        *object = selected;
    return context;
}

void AIPrintAssistantPanel::refresh_config_ui(ModelObject& object)
{
    wxGetApp().obj_list()->object_config_options_changed({&object, nullptr});
    if (auto* tab = dynamic_cast<TabPrintModel*>(wxGetApp().get_model_tab()))
        tab->update_model_config();
    wxGetApp().params_panel()->notify_object_config_changed();
    m_plater->schedule_background_process();
    m_plater->update_title_dirty_status();
}

void AIPrintAssistantPanel::commit(ModelObject& object, DynamicPrintConfig config, const wxString& description)
{
    const ModelConfig        before   = static_cast<const ModelConfig&>(object.config);
    const DynamicPrintConfig expected = config;
    m_plater->take_snapshot(to_utf8(description));
    object.config.assign_config(std::move(config));
    try {
        refresh_config_ui(object);
        if (object.config.get() != expected)
            throw std::runtime_error("Refreshing the settings changed additional values. The assistant changes were rolled back.");
    } catch (...) {
        object.config.assign_config(before);
        refresh_config_ui(object);
        throw;
    }
}

// Every change the assistant previewed in this conversation is kept in memory
// with its values and reasons, so a run can be compared with another run or
// with an expert's settings. It leaves the application only through this export.
// Notes a plate's slice and gives the result its comparison with the slice noted
// before, and with the first one of the conversation when that is another.
void AIPrintAssistantPanel::note_slice(json& result)
{
    const int  plate = result.value("plate_index", -1);
    const auto id    = result.value("slice_id", std::string());
    if (plate < 0 || id.empty())
        return;
    const auto last = m_last_slices.find(plate);
    if (last != m_last_slices.end() && last->second.value("slice_id", std::string()) == id)
        return;
    // How high the plate's objects stand: a print that got lower because an object was turned or
    // scaled has lost nothing.
    double objects_height = 0.;
    if (auto* current = m_plater->get_partplate_list().get_curr_plate())
        for (const auto* object : current->get_objects_on_this_plate())
            for (size_t i = 0; i < object->instances.size(); ++i)
                objects_height = std::max(objects_height, object->instance_bounding_box(i).max.z());
    result["objects_height_mm"] = std::round(objects_height * 100.) / 100.;
    if (last != m_last_slices.end()) {
        result["compared_with_previous_slice"] = AI::compare_slices(last->second, result);
        const auto& first = m_first_slices.at(plate);
        if (first.value("slice_id", std::string()) != last->second.value("slice_id", std::string()))
            result["compared_with_first_slice"] = AI::compare_slices(first, result);
    }
    json noted = {{"slice_id", id}, {"plate_index", plate}};
    for (const char* key : {"estimated_time_seconds", "filament_volume_mm3", "estimated_layer_count", "printed_height_mm", "objects_height_mm"})
        noted[key] = result.value(key, 0.);
    // For the cost card: the filament's weight where its density is known, and the time by kind of line.
    double mass = 0.;
    for (const auto& filament : result.value("filaments", json::array()))
        mass += filament.value("estimated_mass_g", 0.);
    noted["filament_mass_g"]      = mass;
    noted["time_by_role_seconds"] = result.value("time_by_role_seconds", json::array());
    m_first_slices.emplace(plate, noted);
    m_last_slices[plate] = noted;
    // The first slice of a turn is what its changes are measured against.
    if (!m_turn_slice)
        m_turn_slice = std::move(noted);
    else if (m_turn_slice->value("plate_index", -1) == plate && m_turn_slice->value("slice_id", std::string()) != id)
        show_cost(*m_turn_slice, noted);
}

namespace {
wxString exact_duration(double seconds)
{
    const long total = std::lround(seconds);
    return wxString::Format("%d:%02d:%02d", int(total / 3600), int(total % 3600 / 60), int(total % 60));
}
wxString signed_number(double value, const wxString& unit)
{
    const auto text = plain_number(std::round(value * 10.) / 10.);
    return (value > 0. && text != "0" ? wxString("+") : wxString()) + text + unit;
}
} // namespace

// What the turn's changes cost, in three numbers a beginner can read, with every
// number the two slices gave behind a line for whoever wants them. A later slice
// in the same turn fills the same card again.
void AIPrintAssistantPanel::show_cost(const json& before, const json& after)
{
    const double time_before = before.value("estimated_time_seconds", 0.), time_after = after.value("estimated_time_seconds", 0.);
    const double mass_before = before.value("filament_mass_g", 0.), mass_after = after.value("filament_mass_g", 0.);
    const double volume_before = before.value("filament_volume_mm3", 0.), volume_after = after.value("filament_volume_mm3", 0.);
    const double height_after = after.value("printed_height_mm", 0.);
    const bool   by_mass      = mass_before > 0. && mass_after > 0.;
    const auto   filament     = [&](double mass, double volume) {
        return by_mass ? plain_number(std::round(mass * 10.) / 10.) + " g" : plain_number(std::round(volume / 100.) / 10.) + wxString(L" cm³");
    };
    const auto comparison = AI::compare_slices(before, after);
    const bool lost       = !comparison["attention"].empty();

    wxPanel* card = m_cost_card.get();
    Freeze();
    if (card == nullptr) {
        card        = add_card(_L("What it costs"));
        m_cost_card = card;
    } else {
        forget_texts(card);
        card->GetSizer()->Clear(true);
        card->GetSizer()->Add(add_label(card, _L("What it costs"), Label::Head_13), 0, wxEXPAND | wxALL, FromDIP(10));
        // Below whatever the turn has shown since: the cost follows the changes it is the cost of.
        m_messages->Detach(card);
        m_messages->Add(card, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    }
    auto* tiles = new wxBoxSizer(wxHORIZONTAL);
    auto  tile  = [&](const wxString& name, const wxString& value, const wxString& change, bool worse) {
        auto* box = new StaticBox(card);
        box->SetCornerRadius(FromDIP(6));
        box->SetBackgroundColor(StateColor(wxColour("#F8F8F8")));
        box->SetBorderColor(StateColor(wxColour("#F8F8F8")));
        style_window(box, wxColour("#F8F8F8"));
        box->SetSizer(new wxBoxSizer(wxVERTICAL));
        box->GetSizer()->Add(add_label(box, name, Label::Body_12, true), 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(8));
        box->GetSizer()->Add(add_label(box, value, Label::Head_15), 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(8));
        auto* note = add_label(box, change, Label::Body_12, true);
        if (worse)
            style_window(note, wxColour("#F8F8F8"), wxColour("#FF842D"));
        box->GetSizer()->Add(note, 0, wxALL, FromDIP(8));
        tiles->Add(box, 1, wxEXPAND | (tiles->IsEmpty() ? 0 : wxLEFT), FromDIP(6));
    };
    const double more_time = time_after - time_before;
    tile(_L("Print time"), duration_text(time_after),
         std::abs(more_time) < 30. ? _L("No change") : wxString(more_time > 0. ? L"+" : L"−") + duration_text(more_time), more_time >= 30.);
    const double more = by_mass ? mass_after - mass_before : (volume_after - volume_before) / 1000.;
    tile(_L("Filament"), filament(mass_after, volume_after),
         std::abs(more) < 0.05 ? _L("No change") : signed_number(more, by_mass ? wxString(" g") : wxString(L" cm³")), more >= 0.05);
    tile(_L("Printed height"), plain_number(std::round(height_after * 10.) / 10.) + " mm",
         lost ? wxString::Format(_L("%s mm lost"), plain_number(std::round(-comparison["printed_height_mm"].value("change", 0.) * 100.) / 100.)) :
                _L("Nothing lost"),
         lost);
    card->GetSizer()->Add(tiles, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));
    card->GetSizer()->Add(add_label(card,
                                    wxString::Format(_L("Before these changes: %s, %s"), duration_text(time_before),
                                                     filament(mass_before, volume_before)),
                                    Label::Body_12, true),
                          0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(10));

    // Every number of the two slices, for whoever wants them.
    wxString table = "| | " + _L("Before") + " | " + _L("After") + " | " + _L("Change") + " |\n|---|---|---|---|\n";
    auto     row   = [&](const wxString& name, const wxString& a, const wxString& b, const wxString& change) {
        table += "| " + name + " | " + a + " | " + b + " | " + change + " |\n";
    };
    const auto percent = [](double a, double b) { return a > 0. ? " (" + signed_number((b - a) / a * 100., "%") + ")" : wxString(); };
    row(_L("Print time"), exact_duration(time_before), exact_duration(time_after),
        wxString(more_time < 0. ? L"−" : L"+") + exact_duration(std::abs(more_time)) + percent(time_before, time_after));
    if (by_mass)
        row(_L("Filament, g"), plain_number(std::round(mass_before * 100.) / 100.), plain_number(std::round(mass_after * 100.) / 100.),
            signed_number(mass_after - mass_before, "") + percent(mass_before, mass_after));
    row(_L("Filament, mm³"), plain_number(volume_before), plain_number(volume_after),
        signed_number(volume_after - volume_before, "") + percent(volume_before, volume_after));
    row(_L("Layers"), plain_number(before.value("estimated_layer_count", 0.)), plain_number(after.value("estimated_layer_count", 0.)),
        signed_number(after.value("estimated_layer_count", 0.) - before.value("estimated_layer_count", 0.), ""));
    row(_L("Printed height, mm"), plain_number(before.value("printed_height_mm", 0.)), plain_number(height_after),
        signed_number(height_after - before.value("printed_height_mm", 0.), ""));
    // Where the time goes, by kind of line: the kinds that take the most now, and what they took before.
    std::map<std::string, std::pair<double, double>> roles;
    for (const auto& item : before.value("time_by_role_seconds", json::array()))
        roles[item.value("role", std::string())].first = item.value("seconds", 0.);
    for (const auto& item : after.value("time_by_role_seconds", json::array()))
        roles[item.value("role", std::string())].second = item.value("seconds", 0.);
    std::vector<std::pair<std::string, std::pair<double, double>>> ordered(roles.begin(), roles.end());
    std::sort(ordered.begin(), ordered.end(), [](const auto& a, const auto& b) {
        return std::max(a.second.first, a.second.second) > std::max(b.second.first, b.second.second);
    });
    if (!ordered.empty()) {
        table += "\n**" + _L("Time by kind of line") + "**\n\n| | " + _L("Before") + " | " + _L("After") + " | " + _L("Change") + " |\n|---|---|---|---|\n";
        for (size_t i = 0; i < ordered.size() && i < 10; ++i) {
            const auto [a, b] = ordered[i].second;
            row(from_utf8(ordered[i].first), exact_duration(a), exact_duration(b),
                wxString(b < a ? L"−" : L"+") + exact_duration(std::abs(b - a)));
        }
    }
    add_rule(card);
    add_details(card, _L("All the numbers"), [this, table](wxPanel* content) { add_text(content, table); });
    Thaw();
    script_event({{"event", "cost_card"},
                  {"print_time", to_utf8(duration_text(time_after))},
                  {"filament", to_utf8(filament(mass_after, volume_after))},
                  {"lost", lost},
                  {"before", before.value("slice_id", std::string())},
                  {"after", after.value("slice_id", std::string())}});
    layout_chat();
}

// The feature report's support advice as tables: what a decision about supports rests on.
wxString AIPrintAssistantPanel::measurements_text() const
{
    if (!m_last_features.is_object() || !m_last_features.contains("advice") || !m_last_features["advice"].contains("supports"))
        return {};
    const auto& supports = m_last_features["advice"]["supports"];
    wxString    text;
    if (supports.contains("because") && !supports["because"].empty()) {
        text += "**" + _L("Why supports are advised") + "**\n\n| " + _L("Feature") + " | " + _L("Reason") + " | " + _L("Measured") + " | " +
                _L("Limit") + " |\n|---|---|---|---|\n";
        for (const auto& item : supports["because"]) {
            const auto reason = item.value("reason", std::string());
            text += "| " + from_utf8(item.value("feature", std::string())) + " | " +
                    (reason == "overhang_steeper_than_deg" ? _L("Overhang, degrees from vertical") :
                     reason == "bridge_longer_than_mm"     ? _L("Bridge span, mm") :
                                                             _L("Starts in mid-air")) +
                    " | " + (item.contains("value") ? plain_number(item["value"].get<double>()) : wxString(L"—")) + " | " +
                    (item.contains("limit") ? plain_number(item["limit"].get<double>()) : wxString(L"—")) + " |\n";
        }
        if (supports.contains("more_reasons"))
            text += "\n" + wxString::Format(_L("And %d more of the same kinds."), supports["more_reasons"].get<int>()) + "\n";
    }
    if (supports.contains("touches") && !supports["touches"].empty()) {
        text += "\n**" + _L("Undersides supports would mark") + "**\n\n| " + _L("Feature") + " | " + _L("Area, mm²") + " | " +
                _L("Height, mm") + " | " + _L("Kept clean by") + " |\n|---|---|---|---|\n";
        for (const auto& item : supports["touches"]) {
            const auto height = item.value("height_mm", json::array({0., 0.}));
            text += "| " + from_utf8(item.value("feature", std::string())) + " | " + plain_number(item.value("area_mm2", 0.)) + " | " +
                    level_range(height.at(0).get<double>(), height.at(1).get<double>()) + " | " +
                    (item.value("keep_clean", std::string()) == "turn_the_object" ? _L("Turning the object") : _L("Blocking supports there")) +
                    " |\n";
        }
    }
    if (supports.contains("small_overhangs_not_counted"))
        text += "\n" + wxString::Format(_L("%d overhangs are too small to need support and are not counted."),
                                        supports["small_overhangs_not_counted"].get<int>()) +
                "\n";
    return text;
}

void AIPrintAssistantPanel::record_change(json entry)
{
    entry["time"]     = to_utf8(wxDateTime::Now().FormatISOCombined());
    entry["provider"] = AI::provider_id(m_provider);
    entry["model"]    = m_model;
    entry["outcome"]  = "previewed";
    m_change_record.push_back(std::move(entry));
}

void AIPrintAssistantPanel::mark_change_record(const char* outcome)
{
    for (auto& entry : m_change_record)
        if (entry["outcome"] == "previewed" || (std::string(outcome) == "reverted" && entry["outcome"] == "applied"))
            entry["outcome"] = outcome;
}

void AIPrintAssistantPanel::export_change_record()
{
    try {
        if (m_change_record.empty())
            throw std::runtime_error("The assistant has not changed anything in this chat yet.");
        wxFileDialog dialog(this, _L("Save the assistant's change record"), wxEmptyString, "assistant-changes.json",
                            "JSON files (*.json)|*.json", wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (dialog.ShowModal() != wxID_OK)
            return;
        const auto text = json({{"schema_version", 1}, {"changes", m_change_record}}).dump(2);
        wxFile     file(dialog.GetPath(), wxFile::write);
        if (!file.IsOpened() || file.Write(text.data(), text.size()) != text.size())
            throw std::runtime_error("Could not write the change record.");
        m_status->SetLabel(_L("Change record saved."));
    } catch (const std::exception& error) {
        show_error(error);
    }
}

void AIPrintAssistantPanel::export_context()
{
    try {
        if (!m_images.empty())
            m_turn_images = m_images;
        json exported = {{"model_context", ai_model_context(*m_plater).data},
                         {"model_tools", ai_model_tools(*m_plater)},
                         {"model_operation_schema", AI::model_operation_schema()},
                         {"proposal_schema", AI::proposal_schema()}};
        try {
            exported["context"] = current_context(nullptr, {}, true).public_context;
        } catch (const std::exception& error) {
            exported["settings_unavailable"] = error.what();
        }
        wxFileDialog dialog(this, _L("Export assistant context"), wxEmptyString, "assistant-context.json", "JSON files (*.json)|*.json",
                            wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
        if (dialog.ShowModal() != wxID_OK)
            return;
        // Export exactly the context sent to the provider, plus the proposal
        // schema for reproducible offline experiments. Never export full config.
        const auto text = exported.dump(2);
        wxFile     file(dialog.GetPath(), wxFile::write);
        if (!file.IsOpened() || file.Write(text.data(), text.size()) != text.size())
            throw std::runtime_error("Could not write the assistant context file.");
        m_status->SetLabel(_L("Context exported. A proposal must echo its context ID and object ID."));
    } catch (const std::exception& error) {
        show_error(error);
    }
}

void AIPrintAssistantPanel::import_proposal()
{
    try {
        wxFileDialog dialog(this, _L("Load assistant proposal"), wxEmptyString, wxEmptyString, "JSON files (*.json)|*.json",
                            wxFD_OPEN | wxFD_FILE_MUST_EXIST);
        if (dialog.ShowModal() != wxID_OK)
            return;
        wxFile file(dialog.GetPath());
        if (!file.IsOpened() || file.Length() <= 0 || file.Length() > 64 * 1024)
            throw std::runtime_error("Choose a proposal JSON file smaller than 64 KiB.");
        std::string text(size_t(file.Length()), '\0');
        if (file.Read(text.data(), text.size()) != text.size())
            throw std::runtime_error("Could not read the proposal file.");
        const auto document = AI::parse_json(text);
        end_preview_if_edited();
        if (m_welcome)
            m_welcome->Hide();
        begin_activity();
        m_tool_summary.clear();
        const AI::ChatToolCall call{"offline", document.contains("operation") ? "propose_model_operation" : "propose_settings", document};
        try {
            if (document.contains("operation"))
                display_model_operation(AI::parse_model_operation(document));
            else
                display_proposal(AI::parse_proposal(text));
            add_tool_card(call, m_last_tool_result, false);
        } catch (const std::exception& error) {
            add_tool_card(call, {{"message", error.what()}}, true);
            finish_activity(_L("Activity"));
            throw;
        }
        finish_activity(_L("Activity"));
        layout_chat();
    } catch (const std::exception& error) {
        show_error(error);
    }
}

// A script is a JSON object: record, the file the run is written to; turns, each a prompt and the
// answers to its cards in order (a button's number from 0, or words from its label; the first
// button when none is given); project, a project file to open first, or models, files to add to a
// new project; and optionally scope, apply, save_project, limit_seconds, trace_ids and quit. A turn
// may give calls, a list of tool calls with name and arguments, in place of a prompt: they run in
// order with no provider, which makes a run repeat exactly.
void AIPrintAssistantPanel::run_script(const std::string& path)
{
    ScriptRun run;
    try {
        wxFile file(from_u8(path));
        if (!file.IsOpened() || file.Length() <= 0 || file.Length() > 1024 * 1024)
            throw std::runtime_error("the file cannot be read");
        std::string text(size_t(file.Length()), '\0');
        if (file.Read(text.data(), text.size()) != text.size())
            throw std::runtime_error("the file cannot be read");
        run.script = json::parse(text);
        if (!run.script.is_object() || !run.script.contains("record") || !run.script["record"].is_string() ||
            !run.script.contains("turns") || !run.script["turns"].is_array() || run.script["turns"].empty())
            throw std::runtime_error("it needs record, the file to write, and turns");
        for (const auto& turn : run.script["turns"])
            if (!turn.is_object() || !((turn.contains("prompt") && turn["prompt"].is_string()) || (turn.contains("calls") && turn["calls"].is_array())))
                throw std::runtime_error("every turn needs a prompt, or calls to run without a provider");
    } catch (const std::exception& error) {
        BOOST_LOG_TRIVIAL(error) << "Print assistant script " << path << ": " << error.what();
        return;
    }
    run.since = run.step_since = std::chrono::steady_clock::now();
    m_script                   = std::move(run);
    m_script_timer.tick        = [this] { script_tick(); };
    m_script_timer.Start(500);
}

std::string AIPrintAssistantPanel::project_id(bool selection, const char* where)
{
    auto id = ai_model_context(*m_plater, selection).id;
    if (m_script && m_script->script.value("trace_ids", false))
        script_event({{"event", "id"}, {"where", where}, {"selection", selection}, {"id", id}});
    return id;
}

std::string AIPrintAssistantPanel::note_project(const char* where)
{
    AI::ContextParts parts;
    auto             id = ai_model_context(*m_plater, false, &parts).id;
    m_known_parts       = std::move(parts);
    if (m_script && m_script->script.value("trace_ids", false))
        script_event({{"event", "id"}, {"where", where}, {"selection", false}, {"id", id}});
    return id;
}

// The settings context just read is held under its object, so that an id read for one
// object does not pass for another.
void AIPrintAssistantPanel::hold_settings_context(const std::string& project)
{
    if (m_pending)
        m_held_settings.issue((m_pending->object_id.valid() ? std::to_string(m_pending->object_id.id) : std::string()) + ":" + m_pending->id,
                              project);
}

// A settings context id that only the assistant's own edits have made old is as good as the
// current one: the proposal goes on with the current id.
void AIPrintAssistantPanel::renew_settings_context(AI::Proposal& proposal)
{
    try {
        const auto context = current_context(nullptr, proposal.object_id);
        if (proposal.context_id == context.id)
            return;
        m_held_settings.sync(project_id(false, "settings check"));
        const bool held = m_held_settings.holds(proposal.object_id + ":" + proposal.context_id);
        script_event({{"event", "old_settings_id"}, {"accepted", held}});
        if (held)
            proposal.context_id = context.id;
        else if (m_pending) {
            // For whoever reads the log afterwards: what differs between the settings context the
            // assistant last read and the one its change is checked against.
            json        fields = json::array();
            const auto& read   = m_pending->public_context;
            const auto& now    = context.public_context;
            auto        brief  = [](const json& value) { return value.dump().substr(0, 240); };
            for (auto it = now.begin(); it != now.end(); ++it)
                if (it.key() != "plate_context" && (!read.contains(it.key()) || read[it.key()] != it.value()))
                    fields.push_back({{"field", it.key()}, {"read", read.contains(it.key()) ? brief(read[it.key()]) : "(none)"}, {"now", brief(it.value())}});
            for (auto it = read.begin(); it != read.end(); ++it)
                if (!now.contains(it.key()))
                    fields.push_back({{"field", it.key()}, {"read", brief(it.value())}, {"now", "(none)"}});
            json details = {{"event", "settings_id_refused"},
                            {"sent", proposal.context_id},
                            {"read", m_pending->id},
                            {"now", context.id},
                            {"fields", std::move(fields)},
                            {"inherited_settings", m_pending->inherited.diff(context.inherited)},
                            {"object_settings", m_pending->overrides.diff(context.overrides)}};
            BOOST_LOG_TRIVIAL(warning) << "Print assistant: refused settings context ID. " << details.dump().substr(0, 3000);
            script_event(std::move(details));
        }
    } catch (const std::exception&) {
        // display_proposal says what is wrong with the proposal.
    }
}

// The next call of a turn given as tool calls. Arguments may name what only the run knows:
// "$model" is the model context id last given, "$settings" the settings context id last read,
// "$object" the first object on the plate and "$instance" that object's first instance.
void AIPrintAssistantPanel::replay_next()
{
    auto&       run   = *m_script;
    const auto& calls = run.script["turns"][run.turn]["calls"];
    if (run.call == 0) {
        // What a turn does before its first request.
        end_preview_if_edited();
        invalidate_proposal();
        m_pending.reset();
        try {
            m_pending = current_context(nullptr, {}, true);
        } catch (const std::exception&) {}
        if (m_welcome)
            m_welcome->Hide();
        m_turn_slice.reset();
        m_cost_card  = nullptr;
        m_turn_settings.reset();
        run.model_id = project_id(true, "turn start");
        m_held_contexts.issue(run.model_id, note_project("turn start"));
        hold_settings_context(m_held_contexts.state());
        script_event({{"event", "context_id_given"}, {"with", "the turn"}, {"id", run.model_id}, {"project", m_held_contexts.state()}});
        begin_activity();
    }
    if (run.call >= calls.size()) {
        run.replaying = false;
        finish_activity(_L("Activity"), true);
        set_busy(false);
        m_status->SetLabel(m_preview && m_preview->pending() ? _L("Preview ready. Apply keeps it; Dismiss removes it.") : _L("Ready"));
        layout_chat();
        return;
    }
    const auto& call      = calls[run.call];
    json        arguments = call.value("arguments", json::object());
    std::string object, instance;
    if (auto* plate = m_plater->get_partplate_list().get_curr_plate())
        if (const auto objects = plate->get_objects_on_this_plate(); !objects.empty()) {
            object = std::to_string(objects.front()->id().id);
            if (!objects.front()->instances.empty())
                instance = std::to_string(objects.front()->instances.front()->id().id);
        }
    const std::function<void(json&)> fill = [&](json& value) {
        if (value.is_string()) {
            const auto& text = value.get_ref<const std::string&>();
            if (text == "$model")
                value = run.model_id;
            else if (text == "$settings")
                value = m_pending ? m_pending->id : std::string();
            else if (text == "$object")
                value = object;
            else if (text == "$instance")
                value = instance;
        } else if (value.is_structured())
            for (auto& item : value)
                fill(item);
    };
    fill(arguments);
    m_tool_queue.push_back(AI::ChatToolCall{"replay-" + std::to_string(run.call), call.at("name").get<std::string>(), std::move(arguments)});
    ++run.call;
    // The queue's end asks for the next request, which in a replay sets the time of the next call.
    run_tools();
}

void AIPrintAssistantPanel::script_event(json event)
{
    if (!m_script)
        return;
    event["at_s"] = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - m_script->since).count();
    m_script->events.push_back(std::move(event));
}

// Notes which pieces of the project differ from the last look.
void AIPrintAssistantPanel::script_look(const std::string& when)
{
    if (!m_script)
        return;
    AI::ContextParts parts;
    const auto       project = ai_model_context(*m_plater, false, &parts).id;
    if (m_script->has_parts) {
        auto changes = AI::changed_context_parts(m_script->parts, parts);
        if (!changes.empty() || project != m_script->project) {
            const auto count = changes.size();
            if (count > 40)
                changes.erase(changes.begin() + 40, changes.end());
            script_event({{"event", "project_changed"}, {"when", when}, {"pieces", count}, {"project", project}, {"changes", std::move(changes)}});
        }
    }
    m_script->parts     = std::move(parts);
    m_script->project   = project;
    m_script->has_parts = true;
}

void AIPrintAssistantPanel::script_tick()
{
    // A step that opens a native dialog runs the event loop, and with it this timer.
    if (!m_script || m_script->stepping)
        return;
    m_script->stepping = true;
    try {
        auto&      run     = *m_script;
        const auto now     = std::chrono::steady_clock::now();
        const auto waited  = std::chrono::duration_cast<std::chrono::milliseconds>(now - run.step_since).count();
        const auto& turns  = run.script["turns"];
        if (std::chrono::duration_cast<std::chrono::seconds>(now - run.since).count() > run.script.value("limit_seconds", 1800)) {
            finish_script("timed_out");
        } else if (!run.loaded) {
            // The window settles first: presets, the plate and the canvas finish loading after start-up.
            if (waited >= 4000) {
                if (run.script.contains("project"))
                    m_plater->load_project(from_u8(run.script["project"].get<std::string>()));
                else if (run.script.contains("models"))
                    m_plater->load_files(run.script["models"].get<std::vector<std::string>>(), LoadStrategy::LoadModel, false);
                if (run.script.contains("scope"))
                    for (const auto scope : {AI::Scope::Object, AI::Scope::Process, AI::Scope::Filament})
                        if (run.script["scope"] == AI::scope_name(scope))
                            m_scope->SetSelection(int(scope));
                run.loaded     = true;
                run.step_since = std::chrono::steady_clock::now();
            }
        } else if (m_confirmation) {
            size_t choice = 0;
            if (const auto& turn = turns[std::min(run.turn, turns.size() - 1)]; turn.contains("answers") && run.answer < turn["answers"].size()) {
                const auto& wanted = turn["answers"][run.answer];
                if (wanted.is_number_unsigned())
                    choice = wanted.get<size_t>();
                else if (wanted.is_string())
                    for (size_t i = 0; i < run.buttons.size(); ++i)
                        if (boost::algorithm::icontains(run.buttons[i], wanted.get<std::string>())) {
                            choice = i;
                            break;
                        }
            }
            ++run.answer;
            // The card as it waits, before the answer changes it.
            if (run.script.contains("screenshots") && run.script["screenshots"].is_string()) {
                const auto prefix = run.script["screenshots"].get<std::string>() + "_ask" + std::to_string(run.answer);
                save_screenshots(prefix, true);
                // And the model as each option shows it, when the options mark places on it.
                if (!m_confirmation->marks.empty()) {
                    // The view that is showing, which selecting an option can change.
                    const auto frame = [&](const std::string& path) {
                        if (auto* canvas = m_plater->get_current_canvas3D(); canvas != nullptr)
                            canvas->save_frame(path);
                    };
                    frame(prefix + "_view.png");
                    const auto serial = m_confirmation->serial;
                    for (size_t i = 0; i < m_confirmation->marks.size() && m_confirmation; ++i)
                        if (!m_confirmation->marks[i].empty()) {
                            select_option(serial, i);
                            frame(prefix + "_view_option" + std::to_string(i + 1) + ".png");
                        }
                }
            }
            script_event({{"event", "answer"}, {"choice", choice}, {"button", choice < run.buttons.size() ? run.buttons[choice] : ""}});
            answer_confirmation(choice);
        } else if (busy()) {
            // The assistant is working.
        } else if (run.replaying) {
            if (now >= run.next_at)
                replay_next();
        } else if (run.sent) {
            script_look("at the end of the turn");
            script_event({{"event", "turn_end"}, {"turn", run.turn}, {"status", to_utf8(m_status->GetLabel())}});
            run.sent = false;
            run.answer = 0;
            ++run.turn;
            run.step_since = now;
        } else if (waited >= 2000) {
            if (run.turn >= turns.size())
                finish_script("finished");
            else if (turns[run.turn].contains("calls")) {
                script_look("before the turn");
                run.sent      = true;
                run.replaying = true;
                run.call      = 0;
                replay_next();
            } else if (m_key.empty())
                finish_script("no_api_key");
            else {
                script_look("before the turn");
                m_prompt->SetValue(from_u8(turns[run.turn]["prompt"].get<std::string>()));
                run.sent = true;
                request_proposal();
            }
        }
    } catch (const std::exception& error) {
        finish_script(std::string("failed: ") + error.what());
    }
    if (m_script)
        m_script->stepping = false;
}

// The arrow as it is when it lands, painted into a picture whose top left corner is at origin on
// the screen: the arrow has a window of its own, which a picture of another window leaves out.
void AIPrintAssistantPanel::paint_arrow(wxDC& dc, const wxPoint& origin)
{
    wxRect     place;
    const auto arrow = m_highlight.arrow_picture(&place);
    if (arrow.IsOk())
        dc.DrawBitmap(wxBitmap(arrow), place.GetPosition() - origin, true);
}

// The window the highlight is in as it draws itself, with the veil painted on at its place: the
// veil is a window of its own, which a picture of the window does not include.
bool AIPrintAssistantPanel::save_pointing(const std::string& path)
{
#ifdef _WIN32
    auto* top = m_highlight.window();
    if (top == nullptr || m_highlight.shown().IsEmpty())
        top = wxGetTopLevelParent(this);
    // A tinted line is in the window of the group that draws it, which may be a settings dialog.
    if (auto* tinted = m_highlight.tinted(); tinted != nullptr)
        top = wxGetTopLevelParent(tinted);
    const auto window = static_cast<HWND>(top->GetHWND());
    ::RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
    // A settings page puts its fields in place as it paints: the highlight is where the field is after that.
    wxYield();
    m_highlight.refresh();
    script_event({{"event", "frame_at"}, {"frame", {m_highlight.shown().x, m_highlight.shown().y, m_highlight.shown().width, m_highlight.shown().height}}});
    RECT bounds;
    ::GetWindowRect(window, &bounds);
    wxBitmap picture(bounds.right - bounds.left, bounds.bottom - bounds.top, 24);
    {
        wxMemoryDC dc(picture);
        ::PrintWindow(window, static_cast<HDC>(dc.GetHDC()), 0);
        if (const auto veil = m_highlight.shown(); !veil.IsEmpty() && m_highlight.veiled()) {
            // The veil as it is at its strongest, painted on where it lies.
            const auto colour = m_highlight.veil_colour();
            wxGCDC     paint(dc);
            paint.SetPen(*wxTRANSPARENT_PEN);
            paint.SetBrush(wxBrush(wxColour(colour.Red(), colour.Green(), colour.Blue(), (unsigned char) m_highlight.veil_strength())));
            paint.DrawRectangle(wxRect(veil).Inflate(FromDIP(2)).GetPosition() - wxPoint(bounds.left, bounds.top),
                                wxRect(veil).Inflate(FromDIP(2)).GetSize());
        }
        wxGCDC paint(dc);
        paint_arrow(paint, wxPoint(bounds.left, bounds.top));
    }
    return picture.SaveFile(from_utf8(path), wxBITMAP_TYPE_PNG);
#else
    (void) path;
    return false;
#endif
}

// Saves the panel as pictures, one per screenful of the transcript from the top, or of its
// last two screenfuls only, and says how many: what a scripted run leaves for whoever checks
// how the cards look.
int AIPrintAssistantPanel::save_screenshots(const std::string& prefix, bool end_only)
{
#ifdef _WIN32
    layout_chat(false);
    int unit_x = 0, unit_y = 0;
    m_body->GetScrollPixelsPerUnit(&unit_x, &unit_y);
    const int page  = std::max(1, m_body->GetClientSize().y - FromDIP(40));
    const int total = m_body->GetVirtualSize().y;
    // The transcript alone: the header and the composer around it are the same on every page.
    const auto panel = static_cast<HWND>(m_body->GetHWND());
    const auto size  = m_body->GetClientSize();
    int        count = 0;
    for (int top = end_only ? std::max(0, total - 2 * page) : 0; top < total && count < 16; top += page) {
        m_body->Scroll(-1, unit_y > 0 ? top / unit_y : 0);
        ::RedrawWindow(panel, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN);
        wxBitmap picture(size.x, size.y, 24);
        {
            // The window's own picture, without the compositor: that one comes back black while
            // a screen saver runs or the display is off, which is when unattended runs happen.
            wxMemoryDC dc(picture);
            ::PrintWindow(panel, static_cast<HDC>(dc.GetHDC()), 0);
        }
        if (picture.SaveFile(from_utf8(prefix + "_" + std::to_string(count + 1) + ".png"), wxBITMAP_TYPE_PNG))
            ++count;
    }
    return count;
#else
    (void) prefix;
    return 0;
#endif
}

void AIPrintAssistantPanel::finish_script(const std::string& status)
{
    if (!m_script)
        return;
    m_script_timer.Stop();
    const auto script = m_script->script;
    json       record = {{"status", status}, {"provider", AI::provider_info(m_provider).name}, {"model", m_model}, {"script", script}};
    try {
        if (script.value("apply", false) && !busy() && m_preview && m_preview->pending() && m_preview->steps() > 0)
            accept_preview();
        else if (script.value("dismiss", false) && !busy() && m_preview && m_preview->pending())
            record["dismissed"] = restore_preview(true);
        if (script.contains("save_project")) {
            const auto saved        = m_plater->export_3mf(boost::filesystem::path(from_u8(script["save_project"].get<std::string>()).ToStdWstring()),
                                                           SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::ShareMesh);
            record["project_saved"] = saved >= 0;
        }
        record["project"] = ai_model_context(*m_plater).data;
    } catch (const std::exception& error) {
        record["finish_error"] = error.what();
    }
    if (script.contains("screenshots") && script["screenshots"].is_string()) {
        try {
            // The panel as the user sees it, then with every details line opened.
            const auto prefix = script["screenshots"].get<std::string>();
            int        shots  = save_screenshots(prefix);
            for (const auto& toggle : m_detail_toggles)
                if (toggle) {
                    wxCommandEvent press(wxEVT_BUTTON, toggle->GetId());
                    press.SetEventObject(toggle.get());
                    toggle->GetEventHandler()->ProcessEvent(press);
                }
            shots                 += save_screenshots(prefix + "_open");
            record["screenshots"] = shots;
        } catch (const std::exception& error) {
            record["screenshot_error"] = error.what();
        }
    }
    record["slices"] = json::object();
    for (const auto& [plate, slice] : m_last_slices)
        record["slices"][std::to_string(plate)] = {{"first", m_first_slices.at(plate)}, {"last", slice}};
    record["events"]  = std::move(m_script->events);
    record["changes"] = m_change_record;
    record["history"] = m_history;
    m_script.reset();
    const auto text = record.dump(1, ' ', false, json::error_handler_t::replace);
    wxFile     file(from_u8(script["record"].get<std::string>()), wxFile::write);
    if (!file.IsOpened() || file.Write(text.data(), text.size()) != text.size())
        BOOST_LOG_TRIVIAL(error) << "Print assistant script: could not write the record.";
    file.Close();
    if (script.value("quit", true)) {
        if (busy())
            cancel_request();
        // A forced close asks nothing about the unsaved test project.
        wxGetApp().CallAfter([] { wxGetApp().mainframe->Close(true); });
    }
}

} // namespace
wxWindow* create_ai_print_assistant(wxWindow* parent, Plater* plater, std::function<void()> close)
{
    return new AIPrintAssistantPanel(parent, plater, std::move(close));
}
void run_ai_print_assistant_script(wxWindow* panel, const std::string& path) { static_cast<AIPrintAssistantPanel*>(panel)->run_script(path); }
void suspend_ai_print_assistant(wxWindow* panel) { static_cast<AIPrintAssistantPanel*>(panel)->suspend(); }
void update_ai_print_assistant_theme(wxWindow* panel)
{
    if (panel)
        static_cast<AIPrintAssistantPanel*>(panel)->update_theme();
}
} // namespace Slic3r::GUI
