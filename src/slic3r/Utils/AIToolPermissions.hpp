#pragma once

#include "AIPrintAssistantChat.hpp"
#include <algorithm>
#include <set>
#include <stdexcept>
#include <string>

namespace Slic3r::AIPrintAssistant::Permissions {

enum class Mode { ReadOnly, AskFirst, ApproveForMe, FullAccess, AgentManaged };

inline std::string mode_name(Mode mode)
{
    switch (mode) {
    case Mode::AskFirst: return "ask_first";
    case Mode::ApproveForMe: return "approve_for_me";
    case Mode::FullAccess: return "full_access";
    case Mode::AgentManaged: return "agent_managed";
    default: return "read_only";
    }
}

inline const nlohmann::json* definition(const std::string& name)
{
    const auto& tools = shared_tool_registry();
    const auto  it    = std::find_if(tools.begin(), tools.end(), [&](const auto& entry) { return entry.at("name") == name; });
    return it == tools.end() ? nullptr : &*it;
}

struct Policy
{
    Mode                  mode     = Mode::ApproveForMe;
    Mode                  mcp_mode = Mode::AgentManaged;
    std::set<std::string> blocked, ask;
    // Session view of a separate preference. Never merge it into the user's saved blocks.
    bool print_guidance = true;

    bool allows(const std::string& name) const
    {
        const auto* entry = definition(name);
        if (!entry || blocked.count(name) || (!print_guidance && name == "search_knowledge"))
            return false;
        const bool read = entry->at("annotations").value("readOnlyHint", false);
        if (name == "preview_resolve" && mode != Mode::AgentManaged)
            return false;
        if (mode != Mode::AskFirst && mode != Mode::ApproveForMe && mode != Mode::FullAccess &&
            mode != Mode::AgentManaged && !read && name != "tool_call")
            return false;

        // These pairs execute the same command under either spelling.
        const auto pair_blocked = [&](const char* a, const char* b) {
            return (name == a && blocked.count(b)) || (name == b && blocked.count(a));
        };
        if (pair_blocked("slice_plate", "plate_slice") || pair_blocked("get_slice_context", "plate_slice_stats") ||
            pair_blocked("propose_settings", "settings_set"))
            return false;
        if (name == "preset_export" && blocked.count("window_open"))
            return false;
        if (name == "printer_list_models" && blocked.count("preset_list"))
            return false;
        // Both replies include the full status, even when there was no draft.
        if ((name == "app_state" || name == "discard_design_draft") && blocked.count("get_assistant_status"))
            return false;
        if (read)
            return true;
        if (blocked.count("generate_model") && (name == "edit_model_code" || name == "repair_model"))
            return false;
        if (blocked.count("propose_model_operation") &&
            (is_model_alias(name) || name == "action_run" || name == "object_center" || name == "object_assemble"))
            return false;
        if (blocked.count("object_transform") && (name == "object_mirror" || name == "object_center"))
            return false;
        if (blocked.count("action_run") && (name == "object_arrange" || name == "object_auto_orient" || name == "object_assemble" ||
                                            name == "object_separate_instances" || name == "object_scale_to_fit"))
            return false;
        return true;
    }

    // Check both the requested name and the operation it maps to. This is a
    // policy check, not a substitute for native argument and context validation.
    bool allows_call(const std::string& name, const nlohmann::json& args) const
    {
        if (!allows(name) || !args.is_object())
            return false;
        if (name == "tool_call") {
            const auto target = field(args, "tool");
            if (target.empty() || target == "tool_call" || args.size() != 1 + args.count("args"))
                return false;
            return allows_call(target, args.contains("args") ? args.at("args") : nlohmann::json::object());
        }
        if (name == "generate_model" && !field(args, "object_id").empty() && !allows("edit_model_code"))
            return false;
        if (name == "window_open" && field(args, "window") == "preset_bundle")
            return allows("preset_export");
        if (name == "preset_list" && field(args, "type") == "printer")
            return allows("printer_list_models");
        if (name == "object_split" && field(args, "into") == "objects")
            return allows("action_run");
        if (name == "object_transform" && (!args.contains("drop_to_bed") || args.at("drop_to_bed") == true))
            return allows("object_drop");
        if (name == "action_run")
            return allows_action(field(args, "id"));
        if (name != "propose_model_operation")
            return true;

        const auto  op = field(args, "operation");
        const auto& p  = args.contains("parameters") ? args.at("parameters") : args;
        if (!p.is_object())
            return false;
        if (op == "native_action")
            return allows("action_run") && allows_action(field(p, "action"));
        if (op == "open_editor")
            return allows_editor(field(p, "editor"));
        if (op == "transform")
            return allows("object_transform") && (field(p, "mode") != "mirror" || allows("object_mirror")) &&
                   (!p.contains("drop_to_bed") || p.at("drop_to_bed") != true || allows("object_drop"));
        if (op == "add_primitive")
            return allows(field(args, "object_id").empty() ? "object_add_primitive" : "part_add");
        if (op == "add_text" || op == "edit_text")
            return allows("object_add_text");
        if (op == "duplicate")
            return allows("object_clone");
        if (op == "delete")
            return allows("object_delete");
        if (op == "rename")
            return allows("object_rename");
        if (op == "set_part_type")
            return allows("part_change_type");
        if (op == "drop_to_bed")
            return allows("object_drop");
        if (op == "reset_layer_heights")
            return allows("object_set_variable_layer_height");
        if (op == "paint_surface")
            return allows("object_paint");
        if (op == "split_parts")
            return allows("object_split");
        if (op == "boolean")
            return allows("part_boolean");
        if (op == "simplify")
            return allows("object_simplify");
        if (op == "cut")
            return allows("object_cut");
        if (op == "create_mix" || op == "match_color")
            return allows("filament_add_mixed");
        if (op == "add_feature_modifier")
            return allows("part_add") && (!p.contains("settings") || allows("settings_set"));
        if (op == "set_modifier_settings")
            return allows("settings_set");
        return op == "assign_filament";
    }

private:
    static std::string field(const nlohmann::json& args, const char* key)
    {
        const auto it = args.find(key);
        return it != args.end() && it->is_string() ? it->get<std::string>() : std::string();
    }

    bool allows_action(const std::string& action) const
    {
        if (action == "arrange" || action == "fill_bed")
            return allows("object_arrange");
        if (action == "orient")
            return allows("object_auto_orient");
        if (action == "split_objects")
            return allows("object_split");
        if (action == "merge_objects")
            return allows("object_assemble");
        if (action == "split_instances")
            return allows("object_separate_instances");
        if (action == "fit_to_bed")
            return allows("object_scale_to_fit");
        return false;
    }

    bool allows_editor(const std::string& editor) const
    {
        if (editor == "move" || editor == "rotate" || editor == "scale")
            return allows("object_transform");
        if (editor == "lay_flat")
            return allows("object_lay_on_face");
        if (editor == "cut")
            return allows("object_cut");
        if (editor == "boolean")
            return allows("part_boolean");
        if (editor == "supports" || editor == "seam" || editor == "color_paint" || editor == "fuzzy_skin")
            return allows("object_paint");
        if (editor == "text")
            return allows("object_add_text");
        if (editor == "measure")
            return allows("object_measure");
        if (editor == "assembly")
            return allows("object_assemble");
        if (editor == "simplify")
            return allows("object_simplify");
        if (editor == "brim_ears")
            return allows("object_set_brim_ears");
        if (editor == "variable_layers")
            return allows("object_set_variable_layer_height");
        if (editor == "color_mixing")
            return allows("filament_add_mixed");
        if (editor == "repair")
            return allows("object_fix");
        return editor == "svg";
    }
};

inline bool allows(const Policy& policy, const std::string& name) { return policy.allows(name); }

// Classify by the operation, never by the prompt or the provider's explanation.
// An unclassified write always retains a confirmation, even with full access.
enum class Rule { Read, Interactive, Routine, Review, Conditional, Mandatory };

inline Rule rule_for(const std::string& name)
{
    const auto* entry = definition(name);
    if (!entry)
        return Rule::Mandatory;
    if (entry->at("annotations").value("readOnlyHint", false))
        return Rule::Read;
    if (name == "ask_user")
        return Rule::Interactive;
    static const std::set<std::string> routine = {
        "slice_plate", "plate_slice", "show_in_app", "object_center", "object_select", "plate_select", "plate_add", "plate_lock",
        "plate_rename", "view_set", "window_set", "object_add_primitive", "part_add", "object_add_text", "object_rename",
        "object_drop", "object_mirror", "object_transform", "object_clone", "object_auto_orient"};
    static const std::set<std::string> review = {
        "edit_model_code", "discard_design_draft", "settings_set_mode", "preset_select", "filament_add", "filament_delete",
        "plate_set_settings", "preferences_set", "object_assemble", "object_set_printable", "plate_duplicate", "plate_delete",
        "undo", "redo", "filament_add_mixed", "part_change_type", "object_delete", "object_set_variable_layer_height", "object_cut",
        "object_split", "object_paint", "object_measure", "object_simplify", "part_boolean", "object_lay_on_face", "object_set_brim_ears",
        "object_fix", "object_separate_instances", "object_scale_to_fit"};
    static const std::set<std::string> conditional = {
        "tool_call", "propose_settings", "settings_set", "request_edit_scope", "propose_model_operation", "action_run",
        "generate_model", "repair_model", "object_arrange", "window_open"};
    if (routine.count(name))
        return Rule::Routine;
    if (review.count(name))
        return Rule::Review;
    if (conditional.count(name))
        return Rule::Conditional;
    return Rule::Mandatory;
}

inline bool mandatory(const std::string& name) { return rule_for(name) == Rule::Mandatory; }
inline bool conditional(const std::string& name) { return rule_for(name) == Rule::Conditional; }

inline bool can_ask(const std::string& name)
{
    const auto rule = rule_for(name);
    return rule == Rule::Routine || rule == Rule::Review || rule == Rule::Conditional;
}

inline bool needs_confirmation(const Policy& policy, const std::string& name, const nlohmann::json& args, bool global_scope = false)
{
    // require_allowed is still mandatory. A denial must never become an approval prompt.
    if (!policy.allows_call(name, args))
        return true;
    // The local client owns approvals only while MCP controls the panel.
    // Explicit blocks and target checks above still apply, even through dispatch.
    if (policy.mode == Mode::AgentManaged)
        return false;
    const auto rule = rule_for(name);
    if (rule == Rule::Read || rule == Rule::Interactive)
        return false;
    if (name == "tool_call") {
        const auto target = args.at("tool").get<std::string>();
        if (policy.ask.count(name) && can_ask(target))
            return true;
        return needs_confirmation(policy, target, args.contains("args") ? args.at("args") : nlohmann::json::object(), global_scope);
    }
    if (policy.mode == Mode::AskFirst || rule == Rule::Mandatory)
        return true;
    // Reuse the same alias, editor and nested-operation mapping as Block. A
    // rule on either spelling must follow the call through canonicalization.
    if (!policy.ask.empty()) {
        Policy overrides;
        overrides.blocked = policy.ask;
        if (!overrides.allows_call(name, args))
            return true;
    }
    if (name == "window_open" && args.value("window", "") != "preferences")
        return true; // Exporting presets always needs the user.
    if (policy.mode == Mode::FullAccess)
        return false;
    if (rule != Rule::Conditional)
        return rule != Rule::Routine;
    if (name == "propose_settings" || name == "settings_set")
        return global_scope;
    if (name == "request_edit_scope")
        return args.value("scope", "") != "object";
    if (name == "generate_model" || name == "repair_model")
        return (name == "repair_model" && global_scope) || !args.value("object_id", "").empty();
    if (name == "object_arrange")
        return args.contains("fill_object") || args.contains("fill_object_id") || args.contains("fill_with");
    const auto review_action = [](const std::string& action) { return action != "arrange" && action != "orient"; };
    if (name == "action_run")
        return review_action(args.value("id", ""));
    if (name == "propose_model_operation") {
        const auto op = args.at("operation").get<std::string>();
        if (op == "native_action") {
            const auto& params = args.contains("parameters") ? args.at("parameters") : args;
            return review_action(params.value("action", ""));
        }
        return op != "transform" && op != "add_primitive" && op != "add_text" && op != "duplicate" && op != "rename" &&
               op != "drop_to_bed" && op != "assign_filament" && op != "add_feature_modifier" && op != "set_modifier_settings";
    }
    return true;
}

// The status list deliberately excludes calls that need arguments to judge.
inline bool automatic(const Policy& policy, const std::string& name)
{
    const auto rule = rule_for(name);
    return (rule == Rule::Routine || rule == Rule::Review) && !needs_confirmation(policy, name, nlohmann::json::object());
}

struct Denied : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

inline void require_allowed(const Policy& policy, const std::string& name, const nlohmann::json& args)
{
    if (!policy.allows_call(name, args))
        throw Denied(
            policy.mode == Mode::ReadOnly ?
                "Read-only mode or a tool restriction prevents this action. Do not retry it." :
                "Assistant tool permissions prevent this action. Do not retry it or use another tool to bypass the restriction.");
}

inline Policy parse(const std::string& encoded, bool mcp = false)
{
    using Json = nlohmann::json;
    Policy policy;
    if (encoded.empty()) {
        if (mcp)
            policy.mode = policy.mcp_mode;
        return policy;
    }
    // A corrupt saved policy may have included restrictions on reads.
    // Only a genuinely absent setting receives the first-run defaults.
    const auto closed = [] {
        Policy result;
        result.mode = result.mcp_mode = Mode::ReadOnly;
        for (const auto& entry : shared_tool_registry())
            result.blocked.insert(entry.at("name").get<std::string>());
        return result;
    };
    if (encoded.size() > 65536)
        return closed();
    try {
        std::set<std::string> keys;
        const auto            check = [&](int depth, Json::parse_event_t event, Json& value) {
            if (depth > 2 || (event == Json::parse_event_t::key && !keys.insert(value.get<std::string>()).second))
                throw std::invalid_argument("Invalid permission setting.");
            return true;
        };
        const auto data = Json::parse(encoded, check);
        if (!data.is_object())
            return closed();
        const auto saved_mode = [](const Json& value) {
            if (value == "read_only")
                return Mode::ReadOnly;
            if (value == "ask_first" || value == "full_access")
                return Mode::AskFirst; // Full access is a session grant, never a saved preference.
            if (value == "approve_for_me")
                return Mode::ApproveForMe;
            throw std::invalid_argument("Invalid permission mode.");
        };
        const bool legacy = data.size() == 3 && data.contains("allowed");
        if (legacy) {
            // Previous plate grants must not imply consent to broader automation.
            const auto& mode = data.at("mode");
            if (mode != "read_only" && mode != "assisted" && mode != "autonomous")
                return closed();
            policy.mode     = mode == "read_only" ? Mode::ReadOnly : Mode::AskFirst;
            policy.mcp_mode = mode == "read_only" ? Mode::ReadOnly : Mode::AgentManaged;
        } else {
            if (data.size() != 4)
                return closed();
            policy.mode     = saved_mode(data.at("mode"));
            const auto& remote = data.at("mcp_mode");
            // Preserve explicit read restrictions. A fresh connection always
            // requires local consent to delegate approvals to the client.
            policy.mcp_mode = remote == "agent_managed" ? Mode::AgentManaged :
                              saved_mode(remote) == Mode::ReadOnly ? Mode::ReadOnly : Mode::AgentManaged;
        }
        for (const std::string key : {"blocked", legacy ? "allowed" : "ask"}) {
            const auto& names = data.at(key);
            if (!names.is_array())
                return closed();
            for (const auto& item : names) {
                if (!item.is_string())
                    return closed();
                const auto& name = item.get_ref<const std::string&>();
                if (!definition(name))
                    continue; // An older version may have advertised a tool that no longer exists.
                if (key == "blocked")
                    policy.blocked.insert(name);
                else if (!legacy && can_ask(name) && !policy.blocked.count(name))
                    policy.ask.insert(name);
            }
        }
    } catch (const std::exception&) {
        return closed();
    }
    if (mcp)
        policy.mode = policy.mcp_mode;
    return policy;
}

inline std::string serialize(const Policy& policy)
{
    const auto chat = policy.mode == Mode::FullAccess || policy.mode == Mode::AgentManaged ? Mode::AskFirst : policy.mode;
    const auto mcp  = policy.mcp_mode == Mode::ReadOnly ? Mode::ReadOnly : Mode::AgentManaged;
    std::set<std::string> restrictions, confirmations;
    for (const auto& name : policy.blocked)
        if (definition(name))
            restrictions.insert(name);
    for (const auto& name : policy.ask)
        if (can_ask(name) && !restrictions.count(name))
            confirmations.insert(name);
    return nlohmann::json{{"mode", mode_name(chat)}, {"mcp_mode", mode_name(mcp)},
                          {"blocked", restrictions}, {"ask", confirmations}}.dump();
}

} // namespace Slic3r::AIPrintAssistant::Permissions
