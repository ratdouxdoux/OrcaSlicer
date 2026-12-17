#pragma once

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/Label.hpp"
#include "slic3r/Utils/AIPrintAssistantChat.hpp"
#include "slic3r/Utils/AIToolPermissions.hpp"

#include <algorithm>
#include <array>
#include <map>
#include <string>
#include <vector>
#include <wx/button.h>
#include <wx/choice.h>
#include <wx/dialog.h>
#include <wx/display.h>
#include <wx/listctrl.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/wupdlock.h>

namespace Slic3r::GUI {

static inline wxString permission_mode_label(AIPrintAssistant::Permissions::Mode mode)
{
    using Mode = AIPrintAssistant::Permissions::Mode;
    switch (mode) {
    case Mode::ReadOnly:     return _L("Read-only");
    case Mode::AskFirst:     return _L("Ask first");
    case Mode::ApproveForMe: return _L("Approve for me");
    case Mode::FullAccess:   return _L("Full access");
    case Mode::AgentManaged: return _L("Agent-managed");
    }
    return _L("Read-only");
}

class AIToolPermissionsDialog final : public wxDialog
{
    using Policy = AIPrintAssistant::Permissions::Policy;
    using Mode   = AIPrintAssistant::Permissions::Mode;
    static constexpr std::array<Mode, 4> chat_modes{Mode::ReadOnly, Mode::AskFirst, Mode::ApproveForMe, Mode::FullAccess};
    static constexpr std::array<Mode, 2> mcp_modes{Mode::ReadOnly, Mode::AgentManaged};

public:
    AIToolPermissionsDialog(wxWindow* parent, const Policy& value)
        : wxDialog(parent, wxID_ANY, _L("Advanced tool permissions"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER),
          m_value(value)
    {
        SetFont(Label::Body_13);
        const int gap = FromDIP(8);
        auto* body = new wxBoxSizer(wxVERTICAL);
        auto* selectors = new wxFlexGridSizer(3, gap, 2 * gap);
        selectors->AddGrowableCol(2);
        add_mode(*selectors, _L("Chat permissions"), &Policy::mode, chat_modes);
        add_mode(*selectors, _L("MCP permissions"), &Policy::mcp_mode, mcp_modes);
        body->Add(selectors, 0, wxEXPAND | wxBOTTOM, 2 * gap);

        auto* heading = new wxBoxSizer(wxHORIZONTAL);
        heading->Add(new Label(this, Label::Head_14, _L("Tool rules")), 0, wxALIGN_CENTER_VERTICAL);
        heading->AddStretchSpacer();
        m_counts = new wxStaticText(this, wxID_ANY, "");
        heading->Add(m_counts, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, gap);
        body->Add(heading, 0, wxEXPAND | wxBOTTOM, gap);

        auto* find = new wxBoxSizer(wxHORIZONTAL);
        find->Add(new wxStaticText(this, wxID_ANY, _L("Search tools")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        m_search = new wxTextCtrl(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxTE_PROCESS_ENTER);
        m_search->SetName(_L("Search tools"));
        m_search->SetHint(_L("Search by tool ID or description"));
        find->Add(m_search, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        m_filter = new wxChoice(this, wxID_ANY);
        m_filter->SetName(_L("Filter tools"));
        m_filter->Append(_L("All tools"));
        m_filter->Append(_L("Required chat confirmations"));
        m_filter->Append(_L("Custom rules"));
        m_filter->SetSelection(0);
        find->Add(m_filter, 0, wxALIGN_CENTER_VERTICAL);
        body->Add(find, 0, wxEXPAND | wxBOTTOM, gap);

        m_list = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxLC_REPORT | wxLC_SINGLE_SEL);
        m_list->SetName(_L("Tool permissions"));
        m_list->SetMinSize(FromDIP(wxSize(650, 108)));
        m_list->AppendColumn(_L("Tool description"));
        m_list->AppendColumn(_L("Tool ID"));
        m_list->AppendColumn(_L("Rule"));
        m_list->AppendColumn(_L("Chat"));
        m_list->AppendColumn(_L("MCP"));
        body->Add(m_list, 1, wxEXPAND | wxBOTTOM, gap);

        auto* edit = new wxBoxSizer(wxHORIZONTAL);
        m_selected = new wxStaticText(this, wxID_ANY, "", wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
        edit->Add(m_selected, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        edit->Add(new wxStaticText(this, wxID_ANY, _L("Rule")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        m_rule = new wxChoice(this, wxID_ANY);
        m_rule->SetName(_L("Rule for selected tool"));
        m_rule->Append(_L("Use default"));
        m_rule->Append(_L("Block"));
        // Reserve room for the longest entry before conditionally removing it.
        m_rule->Append(_L("Ask first"));
        m_rule->SetMinSize(m_rule->GetBestSize());
        edit->Add(m_rule, 0, wxALIGN_CENTER_VERTICAL);
        body->Add(edit, 0, wxEXPAND | wxBOTTOM, 2 * gap);

        auto* notice = new wxStaticText(this, wxID_ANY,
            _L("Block applies to both chat and MCP. Ask first applies only to chat. "
               "For MCP, the connected agent handles approvals. Orca will not ask again before individual commands."));
        notice->Wrap(FromDIP(640));
        body->Add(notice, 0, wxEXPAND | wxBOTTOM, gap);
        auto* buttons = new wxStdDialogButtonSizer();
        buttons->AddButton(new wxButton(this, wxID_OK, _L("Save")));
        buttons->AddButton(new wxButton(this, wxID_CANCEL, _L("Cancel")));
        buttons->Realize();
        auto* footer = new wxBoxSizer(wxHORIZONTAL);
        auto* reset = new wxButton(this, wxID_ANY, _L("Reset rules"));
        footer->Add(reset, 0, wxALIGN_CENTER_VERTICAL);
        footer->AddStretchSpacer();
        footer->Add(buttons, 0, wxALIGN_CENTER_VERTICAL);
        body->Add(footer, 0, wxEXPAND | wxTOP, gap);
        auto* outer = new wxBoxSizer(wxVERTICAL);
        outer->Add(body, 1, wxEXPAND | wxALL, 2 * gap);

        load_tools();
        refresh_rows();
        SetSizerAndFit(outer);
        const wxSize area = wxDisplay(parent).GetClientArea().GetSize();
        const wxSize preferred = FromDIP(wxSize(940, 640));
        SetSize((std::max)(GetSize().x, (std::min)(area.x - 2 * gap, preferred.x)),
                (std::max)(GetSize().y, (std::min)(area.y - 2 * gap, preferred.y)));
        wxGetApp().UpdateDlgDarkUI(this);
        CentreOnParent();

        m_search->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { refresh_rows(); });
        m_filter->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { refresh_rows(); });
        m_search->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) {
            if (m_list->GetItemCount())
                m_list->SetFocus();
        });
        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
            if (event.CmdDown() && event.GetKeyCode() == 'F') {
                m_search->SetFocus();
                m_search->SelectAll();
            } else
                event.Skip();
        });
        m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent&) { update_editor(); });
        m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent&) { update_editor(); });
        m_list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent&) { m_rule->SetFocus(); });
        m_list->Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
            event.Skip();
            size_columns();
        });
        size_columns();
        m_rule->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) { change_rule(); });
        reset->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (wxMessageBox(_L("Remove all individual tool rules? The chat and MCP modes will stay the same."),
                             _L("Reset rules"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, this) != wxYES)
                return;
            m_value.blocked.clear();
            m_value.ask.clear();
            m_filter->SetSelection(0);
            m_search->ChangeValue("");
            refresh_rows();
        });
        m_search->SetFocus();
    }

    const Policy& permissions() const { return m_value; }

private:
    struct Tool {
        std::string name;
        wxString    description;
        bool        read_only;
    };

    Policy            m_value;
    std::vector<Tool> m_tools;
    wxStaticText*     m_counts;
    wxTextCtrl*       m_search;
    wxChoice*         m_filter;
    wxListCtrl*       m_list;
    wxStaticText*     m_selected;
    wxChoice*         m_rule;
    bool              m_rebuilding = false;

    static wxString explanation(Mode mode)
    {
        switch (mode) {
        case Mode::ReadOnly:     return _L("Inspect the project without making changes.");
        case Mode::AskFirst:     return _L("Ask before making changes.");
        case Mode::ApproveForMe: return _L("Approve routine changes and ask about higher-risk actions.");
        case Mode::FullAccess:   return _L("Skip routine prompts for one session. Required checks stay on.");
        case Mode::AgentManaged: return _L("The connected agent decides when to ask you.");
        }
        return {};
    }

    template<size_t N>
    void add_mode(wxFlexGridSizer& grid, const wxString& title, Mode Policy::*field, const std::array<Mode, N>& modes)
    {
        grid.Add(new wxStaticText(this, wxID_ANY, title), 0, wxALIGN_CENTER_VERTICAL);
        auto* choice = new wxChoice(this, wxID_ANY);
        choice->SetName(title);
        for (Mode mode : modes) {
            const int index = choice->Append(permission_mode_label(mode));
            if (m_value.*field == mode)
                choice->SetSelection(index);
        }
        grid.Add(choice, 0, wxEXPAND);
        auto* detail = new wxStaticText(this, wxID_ANY, explanation(m_value.*field), wxDefaultPosition, wxDefaultSize,
                                        wxST_ELLIPSIZE_END | wxALIGN_CENTER_VERTICAL);
        detail->SetToolTip(detail->GetLabel());
        grid.Add(detail, 0, wxEXPAND);
        choice->Bind(wxEVT_CHOICE, [this, choice, detail, field, modes](wxCommandEvent&) {
            const int index = choice->GetSelection();
            if (index == wxNOT_FOUND)
                return;
            m_value.*field = modes[index];
            detail->SetLabel(explanation(m_value.*field));
            detail->SetToolTip(detail->GetLabel());
            refresh_rows();
        });
    }

    void size_columns()
    {
        const int width = m_list->GetClientSize().GetWidth();
        if (width <= 0)
            return;
        const int rule   = FromDIP(88);
        const int access = FromDIP(136);
        const int detail = (std::max)(FromDIP(286), width - rule - 2 * access - FromDIP(4));
        const int id     = (std::min)(FromDIP(232), detail * 47 / 100);
        const int widths[] = {detail - id, id, rule, access, access};
        for (int col = 0; col < 5; ++col)
            if (m_list->GetColumnWidth(col) != widths[col])
                m_list->SetColumnWidth(col, widths[col]);
    }

    int rule_for(const std::string& name) const
    {
        if (m_value.blocked.count(name))
            return 1;
        return m_value.ask.count(name) ? 2 : 0;
    }

    static wxString access_for(const Tool& tool, const Policy& policy)
    {
        namespace P = AIPrintAssistant::Permissions;
        const auto& name = tool.name;
        if (!policy.print_guidance && name == "search_knowledge")
            return _L("Print guidance off");
        if (policy.blocked.count(name))
            return _L("Blocked");
        if (!policy.allows(name))
            return policy.mode == Mode::ReadOnly && !tool.read_only ? _L("Blocked by mode") : _L("Related tool blocked");
        if (name == "tool_call")
            return _L("Check target");
        if (tool.read_only)
            return _L("Read access");
        if (policy.mode == Mode::AgentManaged)
            return permission_mode_label(policy.mode);
        if (name == "ask_user")
            return _L("Interactive");
        if (P::mandatory(name))
            return _L("Always ask");
        if (policy.mode == Mode::AskFirst || policy.ask.count(name))
            return _L("Ask first");
        if (P::automatic(policy, name))
            return _L("Automatic");
        return P::conditional(name) ? _L("Depends on action") : _L("Ask first");
    }

    const Tool* selected_tool() const
    {
        const long row = m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
        if (row < 0)
            return nullptr;
        const auto index = m_list->GetItemData(row);
        return index < m_tools.size() ? &m_tools[index] : nullptr;
    }

    void update_editor()
    {
        if (m_rebuilding)
            return;
        const Tool* tool = selected_tool();
        const bool can_ask = tool && AIPrintAssistant::Permissions::can_ask(tool->name);
        if (can_ask && m_rule->GetCount() == 2)
            m_rule->Append(_L("Ask first"));
        else if (!can_ask && m_rule->GetCount() == 3)
            m_rule->Delete(2);
        m_rule->Enable(tool != nullptr);
        m_rule->SetSelection(tool ? rule_for(tool->name) : wxNOT_FOUND);
        m_selected->SetLabel(tool ? wxString::FromUTF8(tool->name) :
                             m_list->GetItemCount() ? _L("Select a tool") : _L("No matching tools"));
        Layout();
    }

    void change_rule()
    {
        const auto* tool = selected_tool();
        if (!tool)
            return;
        const int selection = m_rule->GetSelection();
        const auto& name = tool->name;
        if (selection < 0 || (selection == 2 && !AIPrintAssistant::Permissions::can_ask(name)))
            return;
        m_value.blocked.erase(name);
        m_value.ask.erase(name);
        if (selection == 1)
            m_value.blocked.insert(name);
        else if (selection == 2)
            m_value.ask.insert(name);
        refresh_rows();
    }

    void refresh_rows()
    {
        wxWindowUpdateLocker lock(m_list);
        const Tool* selected = selected_tool();
        const wxString query = m_search->GetValue().Trim().Trim(false).Lower();
        const int filter = m_filter->GetSelection();
        m_rebuilding = true;
        m_list->DeleteAllItems();
        long keep = -1;
        Policy mcp = m_value;
        mcp.mode = m_value.mcp_mode;
        int blocked = 0, ask = 0;
        for (size_t i = 0; i < m_tools.size(); ++i) {
            const Tool& tool = m_tools[i];
            const int rule = rule_for(tool.name);
            blocked += rule == 1;
            ask += rule == 2;
            const bool mcp_only = tool.name == "preview_resolve";
            if ((filter == 1 && (mcp_only || !AIPrintAssistant::Permissions::mandatory(tool.name))) || (filter == 2 && !rule))
                continue;
            const wxString id = wxString::FromUTF8(tool.name);
            if (!query.empty() && !id.Contains(query) && !tool.description.Lower().Contains(query))
                continue;
            const long row = m_list->InsertItem(m_list->GetItemCount(), tool.description);
            m_list->SetItemData(row, i);
            m_list->SetItem(row, 1, id);
            m_list->SetItem(row, 2, rule == 1 ? _L("Block") : rule == 2 ? _L("Ask first") : _L("Default"));
            m_list->SetItem(row, 3, mcp_only ? _L("MCP only") : access_for(tool, m_value));
            m_list->SetItem(row, 4, access_for(tool, mcp));
            if (selected == &tool)
                keep = row;
        }
        m_counts->SetLabel(_L("Blocked tools") + wxString::Format(" %d     ", blocked) +
                           _L("Ask first") + wxString::Format(" %d", ask));
        if (m_list->GetItemCount()) {
            const long row = keep < 0 ? 0 : keep;
            const long state = wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED;
            m_list->SetItemState(row, state, state);
            m_list->EnsureVisible(row);
        }
        m_rebuilding = false;
        size_columns();
        update_editor();
    }

public:
    static wxString tool_label(const std::string& name)
    {
        static const std::map<std::string, wxString> descriptions = {
            {"get_print_context", _L("Read objects and print settings")},
            {"search_settings", _L("Find print settings")},
            {"get_slice_context", _L("Inspect the current slice")},
            {"slice_plate", _L("Slice the active plate")},
            {"search_knowledge", _L("Search the printing knowledge base")},
            {"read_gcode", _L("Read part of the current G-code")},
            {"propose_settings", _L("Preview setting changes")},
            {"preview_resolve", _L("Apply or dismiss the current MCP preview")},
            {"ask_user", _L("Ask you to choose an option")},
            {"show_in_app", _L("Show steps in the slicer")},
            {"request_edit_scope", _L("Ask to switch the editing scope")},
            {"get_model_context", _L("Inspect models, parts and instances")},
            {"list_model_tools", _L("List available model operations")},
            {"propose_model_operation", _L("Preview model or color changes")},
            {"search_design_references", _L("Search local design examples")},
            {"list_design_components", _L("Find reusable design components")},
            {"generate_model", _L("Build a model from OpenSCAD code")},
            {"repair_model", _L("Correct a rejected design")},
            {"edit_model_code", _L("Edit a generated model's code")},
            {"get_model_source", _L("Read a generated model's code")},
            {"get_model_features", _L("Inspect printable features")},
            {"get_assistant_status", _L("Check preview and draft status")},
            {"discard_design_draft", _L("Discard a rejected design draft")},
            {"tool_list", _L("Search tools and model operations")},
            {"tool_describe", _L("Inspect a tool's parameters")},
            {"tool_call", _L("Call another tool by name")},
            {"action_list", _L("List actions for the selection")},
            {"action_run", _L("Run an action on the selection")},
            {"app_state", _L("Check workspace and preset status")},
            {"app_wait", _L("Wait for the workspace to be ready")},
            {"preferences_get", _L("Read public interface preferences")},
            {"settings_set_mode", _L("Switch simple or advanced settings")},
            {"window_open", _L("Open preferences or preset export")},
            {"preset_select", _L("Switch the process preset")},
            {"preset_save", _L("Save a process or filament preset")},
            {"preset_import", _L("Open the preset import dialog")},
            {"preset_export", _L("Open the preset export dialog")},
            {"filament_add", _L("Add a physical filament slot")},
            {"filament_delete", _L("Remove a physical filament slot")},
            {"plate_list", _L("List plates and their status")},
            {"plate_get_settings", _L("Read build plate settings")},
            {"plate_slice", _L("Slice and check the active plate")},
            {"plate_slice_stats", _L("Read slice estimates and warnings")},
            {"project_get_settings", _L("Read project settings")},
            {"plate_set_settings", _L("Open build plate settings")},
            {"preferences_set", _L("Change startup tips or splash screen")},
            {"object_center", _L("Preview centering an instance")},
            {"object_assemble", _L("Merge selected objects as parts")},
            {"object_set_printable", _L("Toggle an object's printability")},
            {"part_replace", _L("Replace a part from an STL file")},
            {"object_reload_from_disk", _L("Reload the selection from disk")},
            {"object_select", _L("Select objects, instances or parts")},
            {"plate_select", _L("Switch the active plate")},
            {"plate_add", _L("Add and activate a build plate")},
            {"plate_duplicate", _L("Copy a plate and its contents")},
            {"plate_delete", _L("Delete a build plate")},
            {"plate_lock", _L("Lock or unlock a build plate")},
            {"plate_rename", _L("Rename a build plate")},
            {"undo", _L("Undo a workspace change")},
            {"redo", _L("Redo a workspace change")},
            {"project_new", _L("Start a new project")},
            {"project_open", _L("Open the project picker")},
            {"project_import", _L("Import models from files")},
            {"project_save", _L("Save the project to a file")},
            {"project_export", _L("Export a model as STL")},
            {"view_set", _L("Switch tabs or camera direction")},
            {"window_list", _L("Read the slicer window state")},
            {"window_set", _L("Change the slicer window state")},
            {"window_screenshot", _L("Share an image of the build plate")},
            {"preset_list", _L("List available presets")},
            {"printer_list_models", _L("List printers and nozzle sizes")},
            {"settings_list", _L("Browse settings and values")},
            {"settings_list_pages", _L("List setting categories")},
            {"settings_get", _L("Read specific setting values")},
            {"settings_set", _L("Preview requested settings")},
            {"object_list", _L("List objects and instances by plate")},
            {"filament_list", _L("List physical and mixed filaments")},
            {"filament_add_mixed", _L("Preview a filament mix")},
            {"object_add_primitive", _L("Preview a new basic shape")},
            {"part_add", _L("Preview adding a part")},
            {"part_change_type", _L("Preview changing a part's type")},
            {"object_add_text", _L("Preview text on an object")},
            {"object_rename", _L("Preview renaming an object or part")},
            {"object_delete", _L("Preview deleting an object or part")},
            {"object_drop", _L("Preview placing instances on the bed")},
            {"object_mirror", _L("Preview mirroring a part or instance")},
            {"object_transform", _L("Preview moving, rotating or scaling")},
            {"object_clone", _L("Preview copies of an object")},
            {"object_set_variable_layer_height", _L("Preview restoring uniform layers")},
            {"object_cut", _L("Cut a model or open the Cut tool")},
            {"object_split", _L("Split a model into parts or objects")},
            {"object_paint", _L("Open the painting tool")},
            {"object_measure", _L("Open the measurement tool")},
            {"object_simplify", _L("Open the mesh simplification tool")},
            {"part_boolean", _L("Open the mesh Boolean tool")},
            {"object_lay_on_face", _L("Open the Lay on Face tool")},
            {"object_set_brim_ears", _L("Open the Brim Ears tool")},
            {"object_fix", _L("Start mesh repair")},
            {"object_separate_instances", _L("Separate one object's instances")},
            {"object_scale_to_fit", _L("Scale an object to the build volume")},
            {"object_auto_orient", _L("Automatically orient an object")},
            {"object_arrange", _L("Arrange objects or fill the bed")},
        };
        const auto label = descriptions.find(name);
        return label == descriptions.end() ? wxString::FromUTF8(name) : label->second;
    }

private:
    void load_tools()
    {
        for (const auto& entry : AIPrintAssistant::shared_tool_registry()) {
            const auto& name = entry.at("name").get_ref<const std::string&>();
            m_tools.push_back({name, tool_label(name), entry.at("annotations").value("readOnlyHint", false)});
        }
        std::sort(m_tools.begin(), m_tools.end(), [](const Tool& a, const Tool& b) { return a.name < b.name; });
    }
};

inline bool edit_tool_permissions(wxWindow* parent, AIPrintAssistant::Permissions::Policy& policy)
{
    AIToolPermissionsDialog dialog(parent, policy);
    if (dialog.ShowModal() != wxID_OK)
        return false;
    policy = dialog.permissions();
    return true;
}

} // namespace Slic3r::GUI
