#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

namespace Slic3r::AIPrintAssistant::McpCommands {

struct ToolRisk
{
    std::string level;
    std::string effect;

    bool sensitive() const { return level == "high" || level == "critical"; }

    std::string guidance() const
    {
        if (level == "critical")
            return effect + " Require an unambiguous user-specified target and effect. Never guess from a name, empty state, "
                            "selection or index. If unclear, ask the user in your client and wait, even in auto mode.";
        if (level == "high")
            return effect + " If scope or intent is unclear, ask the user in your client and wait.";
        return effect;
    }
};

inline ToolRisk tool_risk(std::string_view id)
{
    const auto is = [id](std::initializer_list<std::string_view> names) {
        return std::find(names.begin(), names.end(), id) != names.end();
    };

    if (is({"search_knowledge", "list_model_tools", "search_design_references", "list_design_components", "tool_list",
            "tool_describe", "action_list", "app_wait", "preferences_get", "window_list", "settings_list_pages"}))
        return {"low", "Reads local reference data, capabilities or public UI state."};
    if (is({"get_print_context", "search_settings", "get_slice_context", "get_assistant_status", "app_state", "plate_list",
            "plate_get_settings", "plate_slice_stats", "project_get_settings", "preset_list", "printer_list_models",
            "settings_list", "settings_get", "object_list", "filament_list"}))
        return {"medium", "Results can reveal project or profile details. Request only the data needed."};
    if (is({"ask_user", "show_in_app", "request_edit_scope", "settings_set_mode", "object_select", "plate_select",
            "view_set", "window_set", "object_measure"}))
        return {"medium", "Can affect the current interaction, view or edit scope."};
    if (is({"slice_plate", "plate_slice"}))
        return {"medium", "Slicing includes pending preview edits. Check the active plate first."};
    if (is({"plate_add", "plate_duplicate", "plate_lock", "plate_rename", "object_center", "object_set_printable",
            "object_add_primitive", "object_rename", "object_drop", "object_mirror", "object_transform", "object_clone",
            "object_lay_on_face", "object_set_brim_ears"}))
        return {"medium", "Changes the workspace. Check the target and inspect the result."};

    if (id == "window_screenshot")
        return {"high", "The image can disclose the entire plate, including unrelated objects."};
    if (id == "read_gcode")
        return {"high", "G-code can disclose toolpaths and machine commands. Read only the required lines."};
    if (id == "get_model_source")
        return {"high", "Returns the design's source code. Limit use and sharing to the requested task."};
    if (is({"get_model_context", "get_model_features"}))
        return {"high", "Results can disclose detailed geometry. Limit access to the requested task."};
    if (is({"project_export", "project_save", "preset_export", "preset_save", "window_open"}))
        return {"high", "Saving or exporting can expose project or preset data and overwrite files. Verify the destination."};
    if (is({"project_import", "preset_import"}))
        return {"high", "Importing external files can change project content or installed presets. Verify the source."};
    if (is({"generate_model", "repair_model", "edit_model_code"}))
        return {"high", "Runs local CAD and may update an existing design. Verify the target and share views only when needed."};
    if (is({"propose_settings", "settings_set", "plate_set_settings", "preset_select", "preferences_set"}))
        return {"high", "Shared settings can affect other objects or future sessions. Check the scope and intended changes."};
    if (is({"filament_add", "filament_add_mixed", "object_paint"}))
        return {"high", "Material assignments can affect multiple objects. Verify slots and material mapping."};
    if (is({"object_arrange", "object_auto_orient", "object_scale_to_fit"}))
        return {"high", "Native actions can change placement, dimensions or quantity. Check the selection and resulting plate."};
    if (is({"object_split", "object_simplify", "part_boolean", "object_fix", "object_assemble", "object_separate_instances",
            "part_change_type", "part_add", "object_add_text", "object_set_variable_layer_height"}))
        return {"high", "Can alter geometry, parts or print properties. Verify the object, part and intended result."};

    if (id == "plate_delete")
        return {"critical", "Deletes a plate and its contents outside the preview. Read plate_list again to verify the exact "
                            "plate identity, current index and contents. If several plates could match, stop and ask which one."};
    if (id == "object_delete")
        return {"critical", "Removes an object or part in the live preview. Recheck its ID, plate and contents in object_list."};
    if (id == "object_cut")
        return {"critical", "A cut can discard geometry. Check the object, cutting plane and pieces to keep."};
    if (id == "filament_delete")
        return {"critical", "Removes a filament slot. Recheck the slot and affected material assignments."};
    if (id == "discard_design_draft")
        return {"critical", "Discards the rejected design's repair state. Check get_assistant_status first."};
    if (is({"undo", "redo"}))
        return {"critical", "History can include the user's own edits. Check the intended step and verify before retrying."};
    if (is({"project_new", "project_open"}))
        return {"critical", "Replacing the current project can lose unsaved work. Check the current project first."};
    if (is({"part_replace", "object_reload_from_disk"}))
        return {"critical", "External file contents can replace existing geometry. Verify the selection and source."};
    if (id == "tool_call")
        return {"critical", "A delegated call can delete work. Review tool_describe and follow the target tool's checks first."};
    if (id == "preview_resolve")
        return {"critical", "Applies or discards all pending changes. Review get_assistant_status and confirm the entire preview."};
    if (id == "propose_model_operation")
        return {"critical", "Can remove geometry or run a native action. Refresh get_model_context and verify the operation and IDs."};
    if (id == "action_run")
        return {"critical", "Native actions can rearrange, split or merge outside the preview. Recheck the selection and effects."};
    return {"critical", "Unclassified operation. Review all effects before calling."};
}

// MCP annotations describe the broadest effect of any legal argument set.
// Sensitivity is separate: even a read can disclose a private design.
inline void describe_risks(nlohmann::json& tool, bool print_guidance = true)
{
    const auto& id = tool.at("name").get_ref<const std::string&>();
    auto& hints = tool.at("annotations");
    const bool read = hints.at("readOnlyHint").get<bool>();
    const auto is = [&id](std::initializer_list<std::string_view> names) {
        return std::find(names.begin(), names.end(), std::string_view(id)) != names.end();
    };

    // File pickers can reach outside the current project. Dispatchers inherit
    // the most permissive target, including native repair and preset export.
    const bool external = is({"tool_call", "propose_model_operation", "object_fix", "part_replace", "object_reload_from_disk",
                              "project_new", "project_open", "project_save", "project_import", "project_export",
                              "preset_save", "preset_import", "preset_export", "window_open"});
    const bool additive = is({"ask_user", "show_in_app", "window_screenshot", "plate_add", "plate_duplicate", "object_clone",
                              "object_add_primitive", "filament_add", "filament_add_mixed", "object_measure", "project_import",
                              "request_edit_scope", "settings_set_mode", "plate_select", "object_select", "view_set", "window_set"});
    const bool repeatable = is({"discard_design_draft", "request_edit_scope", "window_screenshot", "settings_set_mode",
                                "preferences_set", "plate_select", "plate_lock", "object_set_printable", "view_set", "window_set"});
    hints["destructiveHint"] = !read && !additive;
    hints["idempotentHint"]  = read || repeatable;
    hints["openWorldHint"]   = external;

    // Keep instructions for the external agent separate from the built-in
    // chat's user questions, in-slicer confirmations and model-view policy.
    auto& description = tool.at("description").get_ref<std::string&>();
    if (id == "ask_user")
        description = "Return a question and options to the calling agent. Ask the user in your client and wait for their answer.";
    else if (id == "request_edit_scope")
        description = "Switch to object, process or filament scope. Check the returned scope and read get_print_context again.";
    else if (id == "propose_settings" && print_guidance)
        description = "Validate changes and update the live preview. Give the basis, reference and expected impact of each change. "
                      "Check keep_default settings carefully. Apply keeps the preview and Dismiss restores the previous state.";
    else if (id == "tool_call")
        description = "Invoke one listed tool by name with its regular arguments. No chaining.";
    else if (id == "action_run")
        description = "Run an action_list ID on the current selection. Confirm intent in your client before dispatch.";
    else if (id == "window_screenshot")
        description = "Return an isometric PNG of printable objects on the active plate. Requires Prepare and at least one "
                      "printable object. Excludes the bed, windows and chat.";
    else if (id == "project_new")
        description = "Start a new project using the native unsaved-change workflow.";
    else if (id == "window_open")
        description = "Open Preferences or the native preset export dialog.";
    else if (is({"object_arrange", "object_auto_orient", "object_scale_to_fit", "object_separate_instances"})) {
        const std::string old = " Requires user interaction.";
        const auto pos = description.find(old);
        if (pos != std::string::npos)
            description.replace(pos, old.size(), " Check the workspace after dispatch.");
    }

    const auto risk     = tool_risk(id);
    const auto guidance = risk.guidance();
    tool["_meta"] = {{"com.snapmaker/sensitive", risk.sensitive()}, {"com.snapmaker/risk", guidance},
                     {"com.snapmaker/riskLevel", risk.level}};
    if (risk.sensitive())
        description = "Sensitive: " + risk.level + ". " + guidance + " " + description;
    else
        description.insert(0, risk.level == "medium" ? "Medium: " : "Low: ");
}

} // namespace Slic3r::AIPrintAssistant::McpCommands
