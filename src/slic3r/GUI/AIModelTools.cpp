#include "AIModelTools.hpp"
#include "slic3r/Utils/FixModelByWin10.hpp"
#include "libslic3r/AIPrintAssistant.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "FilamentGroupDialog.hpp"
#include "FlowTypeHelper.hpp"
#include "GLCanvas3D.hpp"
#include "GLToolbar.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "Selection.hpp"
#include "Gizmos/GLGizmosManager.hpp"
#include "Jobs/Worker.hpp"
#include "MixedColorMatchHelpers.hpp"
#include "MixedFilamentDialog.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/AIKnowledgeBase.hpp"
#include "libslic3r/AIModelFeatures.hpp"
#include "libslic3r/AISliceTools.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Utils.hpp"
#include "I18N.hpp"
#include <boost/format.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <algorithm>
#include <memory>
#include <numeric>
#include <stdexcept>

namespace Slic3r::GUI {
namespace {
namespace AI                                       = AIPrintAssistant;
} // namespace
// Defined below; the plate context reads it.
std::vector<AIPrintAssistant::PrintRisk> ai_print_risks(Plater& plater, const ModelObject& object);
namespace {
using json                                         = nlohmann::json;
using Gizmos                                       = GLGizmosManager;
const std::map<std::string, Gizmos::EType> editors = {{"move", Gizmos::Move},
                                                      {"rotate", Gizmos::Rotate},
                                                      {"scale", Gizmos::Scale},
                                                      {"lay_flat", Gizmos::Flatten},
                                                      {"cut", Gizmos::Cut},
                                                      {"boolean", Gizmos::MeshBoolean},
                                                      {"supports", Gizmos::FdmSupports},
                                                      {"seam", Gizmos::Seam},
                                                      {"fuzzy_skin", Gizmos::FuzzySkin},
                                                      {"color_paint", Gizmos::MmSegmentation},
                                                      {"text", Gizmos::Emboss},
                                                      {"svg", Gizmos::Svg},
                                                      {"measure", Gizmos::Measure},
                                                      {"assembly", Gizmos::Assembly},
                                                      {"simplify", Gizmos::Simplify},
                                                      {"brim_ears", Gizmos::BrimEars}};

// The settings an object prints with: the presets, then its own overrides.
DynamicPrintConfig object_settings(const ModelObject& object)
{
    auto config = wxGetApp().preset_bundle->full_config();
    config.apply(object.config.get());
    return config;
}

// Latest feature report per object ID, for add_feature_modifier.
std::map<std::string, AIPrintAssistant::FeatureReport>& feature_reports()
{
    static std::map<std::string, AIPrintAssistant::FeatureReport> reports;
    return reports;
}
std::string printer_model()
{
    const auto* model = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionString>("printer_model");
    return model ? model->value : std::string();
}
std::vector<std::string> physical_colors()
{
    const auto* option = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    return option ? option->values : std::vector<std::string>{};
}
void ready(Plater& plater)
{
    if (!plater.get_ui_job_worker().is_idle())
        throw std::runtime_error("Wait for the current model operation to finish.");
    // slice_plate shows Preview like the Slice plate button; edits return to Prepare.
    if (plater.is_preview_shown())
        plater.select_view_3D("3D");
    if (!plater.is_view3D_shown())
        throw std::runtime_error("Switch to Prepare before editing the model.");
}
void select_target(Plater& plater, const AI::ModelOperation& operation)
{
    if (operation.object_id.empty())
        return;
    auto& selection = plater.canvas3D()->get_selection();
    for (size_t i = 0; i < plater.model().objects.size(); ++i) {
        const auto* object = plater.model().objects[i];
        if (std::to_string(object->id().id) != operation.object_id)
            continue;
        const auto wanted         = operation.parameters.is_object() ? operation.parameters.value("instance_id", "") : std::string();
        int        instance_index = -1;
        if (!wanted.empty()) {
            for (size_t j = 0; j < object->instances.size(); ++j)
                if (std::to_string(object->instances[j]->id().id) == wanted)
                    instance_index = int(j);
            if (instance_index < 0)
                throw std::runtime_error("The requested instance no longer exists.");
        } else if (object->instances.size() == 1)
            instance_index = 0;
        else {
            const auto current = selection.get_content().find(int(i));
            if (current != selection.get_content().end() && current->second.size() == 1)
                instance_index = *current->second.begin();
        }
        if (operation.volume_id.empty()) {
            if (!wanted.empty())
                selection.add_instance(unsigned(i), unsigned(instance_index));
            else
                selection.add_object(unsigned(i));
        } else {
            if (instance_index < 0)
                throw std::runtime_error("Choose an instance before opening this part's editor.");
            for (size_t v = 0; v < object->volumes.size(); ++v)
                if (std::to_string(object->volumes[v]->id().id) == operation.volume_id) {
                    selection.add_volume(unsigned(i), unsigned(v), instance_index);
                    wxGetApp().obj_list()->update_selections();
                    return;
                }
            throw std::runtime_error("The selected part no longer exists.");
        }
        wxGetApp().obj_list()->update_selections();
        return;
    }
    throw std::runtime_error("The selected object no longer exists.");
}
} // namespace

json ai_slice_status(Plater& plater)
{
    // These checks run on the UI thread. Do not inspect a processor result while
    // a worker can reset or append to it (not all processor writes take its mutex).
    auto* plate = plater.get_partplate_list().get_curr_plate();
    if (!plate || plater.printer_technology() != ptFFF)
        return {{"status", "unavailable"}, {"message", "No active FFF plate."}};
    if (plater.is_background_process_slicing() || plater.is_background_process_running() || !plater.get_ui_job_worker().is_idle())
        return {{"status", "processing"}, {"message", "A slice or model operation is running. Wait until it finishes."}};
    if (plater.is_background_process_update_scheduled())
        return {{"status", "stale"}, {"message", "Model or settings updates are pending. Do not use the previous slice."}};
    const int plate_index = plater.get_partplate_list().get_curr_plate_index();
    if (!plate->is_slice_result_valid()) {
        // A failure stays current until the model or settings change, as for the native Slice button.
        const auto last = plater.last_slicing_result();
        if (last.plate_index == plate_index && last.status == "error")
            return {{"status", "failed"},
                    {"error", last.error},
                    {"message", "The last slice of this plate failed. Fix the reported problem before slicing again."}};
        return {{"status", "needs_slice"},
                {"message", "No current slice is available for this plate. Use slice_plate, or ask the user to slice, before inspecting "
                            "toolpaths."}};
    }
    auto* result = plate->get_slice_result();
    if (!result || result->moves.empty())
        return {{"status", "not_loaded"}, {"message", "A saved slice exists but its toolpaths are not loaded. Open Preview to load it."}};
    std::lock_guard<std::mutex> lock(result->result_mutex);
    // Native warnings are re-sent with every turn while this slice stays current.
    auto warnings = AI::print_warnings(plater.get_partplate_list().get_current_fff_print(), 20);
    for (auto& issue : AI::gcode_issues(*result, 20))
        warnings.push_back(std::move(issue));
    return {{"status", "available"},
            {"slice_id", AI::slice_identity(*result, plate_index)},
            {"warnings", std::move(warnings)},
            {"message", "Use get_slice_context to inspect the existing slice, optionally at a height_mm, and read_gcode for excerpts."}};
}

void ai_start_slice(Plater& plater)
{
    // What the Slice button does (MainFrame): settle nozzle flow types, asking for the filament
    // grouping on high-flow setups, then the native Slice plate action with its confirmations
    // and the switch to Preview.
    if (FlowType::any_nozzle_high_flow()) {
        FilamentGroupDialog dlg(&plater, FlowType::distinct_nozzle_flow_type_count() < 2);
        if (dlg.ShowModal() != wxID_OK)
            return;
    } else {
        FlowType::sync_filament_volume_types_for_slice();
    }
    plater.exit_gizmo();
    plater.update(true, true);
    SimpleEvent event(EVT_GLTOOLBAR_SLICE_PLATE);
    plater.GetEventHandler()->ProcessEvent(event);
}

json ai_slice_outcome(Plater& plater)
{
    auto status           = ai_slice_status(plater);
    const int plate_index = plater.get_partplate_list().get_curr_plate_index();
    if (status["status"] != "available") {
        status["plate_index"]      = plate_index;
        status["pre_slice_checks"] = ai_plate_context(plater)["pre_slice_checks"];
        return status;
    }
    auto*                       result = plater.get_partplate_list().get_curr_plate()->get_slice_result();
    std::lock_guard<std::mutex> lock(result->result_mutex);
    auto                        summary = AI::summarize_slice(*result, plate_index, json::object());
    summary["status"]                   = "sliced";
    summary["print_warnings"]           = AI::print_warnings(plater.get_partplate_list().get_current_fff_print());
    return summary;
}

bool ai_print_guidance_enabled() { return wxGetApp().app_config->get("ai_print_assistant", "print_guidance") != "0"; }

bool ai_risk_check_enabled()
{
    return ai_print_guidance_enabled() && wxGetApp().app_config->get("ai_print_assistant", "risk_check") != "0";
}

json ai_search_knowledge(const json& arguments)
{
    AI::validate_knowledge_query(arguments);
    // Loaded once on first use; tool calls run on the UI thread.
    static std::unique_ptr<AI::KnowledgeBase> knowledge;
    if (!knowledge)
        knowledge = std::make_unique<AI::KnowledgeBase>(AI::KnowledgeBase::load(resources_dir() + "/ai_knowledge/snapmaker_knowledge.json"));
    return knowledge->search(arguments, AI::knowledge_machine(printer_model()));
}

json ai_read_slice_tool(Plater& plater, const std::string& name, const json& arguments)
{
    if (name == "get_slice_context")
        AI::validate_slice_query(arguments);
    else if (name == "read_gcode")
        AI::validate_gcode_query(arguments);
    else
        throw std::runtime_error("Unknown slice tool.");
    auto status           = ai_slice_status(plater);
    status["plate_index"] = plater.get_partplate_list().get_curr_plate_index();
    if (status["status"] != "available")
        return status;
    const auto*                 result      = plater.get_partplate_list().get_curr_plate()->get_slice_result();
    const int                   plate_index = plater.get_partplate_list().get_curr_plate_index();
    std::lock_guard<std::mutex> lock(result->result_mutex);
    if (name == "get_slice_context") {
        auto summary              = AI::summarize_slice(*result, plate_index, arguments);
        summary["print_warnings"] = AI::print_warnings(plater.get_partplate_list().get_current_fff_print());
        return summary;
    }
    // The path comes exclusively from the application's current processor result.
    boost::nowide::ifstream file(result->filename, std::ios::binary);
    return AI::read_slice_gcode(file, *result, plate_index, arguments);
}

namespace {
// The slicer's own pre-slice verdict for the active plate: native validation,
// slice blockers and the per-object issues collected in plate context.
json pre_slice_checks(Plater& plater, PartPlate& plate, const json& objects)
{
    json       checks = {{"status", "ok"}, {"errors", json::array()}, {"warnings", json::array()}};
    const int  index  = plater.get_partplate_list().get_curr_plate_index();
    const auto add    = [&](const char* list, const char* code, const std::string& message) {
        checks[list].push_back({{"code", code}, {"message", message}});
    };
    if (!plate.has_printable_instances())
        add("errors", "no_printable_objects", "The active plate has no printable objects.");
    // Print::validate() runs after the background update; a scheduled update makes this verdict stale.
    const auto validation = plater.last_validation_result();
    if (validation.plate_index == index) {
        if (!validation.error.empty())
            add("errors", "validation_error", validation.error);
        if (!validation.warning.empty())
            add("warnings", "validation_warning", validation.warning);
    }
    if (plater.is_plate_blocked_by_filament_temp_mixing(index))
        add("errors", "filament_temperature_mixing", "High- and low-temperature filaments on this plate cannot be printed together.");
    if (plater.is_plate_blocked_by_cold_plate(index))
        add("errors", "cold_plate_incompatible", "A filament on this plate is not supported by the selected cold plate.");
    if (plater.is_plate_blocked_by_flow_ratio_zero(index))
        add("errors", "flow_ratio_zero", "A filament used on this plate has a flow ratio of 0.");
    if (plater.has_incompatible_mixed_filament_in_use())
        add("errors", "incompatible_mixed_filament", "Mixed filaments contain incompatible material types.");
    json with_errors = json::array(), with_warnings = json::array();
    for (const auto& object : objects) {
        bool error = false, warning = false;
        for (const auto& issue : object["issues"]) {
            error   = error || issue["severity"] == "error";
            warning = warning || issue["severity"] == "warning";
        }
        if (error)
            with_errors.push_back(object["id"]);
        else if (warning)
            with_warnings.push_back(object["id"]);
    }
    checks["objects_with_errors"]   = std::move(with_errors);
    checks["objects_with_warnings"] = std::move(with_warnings);
    if (plater.is_background_process_update_scheduled())
        checks["status"] = "pending";
    else if (!checks["errors"].empty() || !checks["objects_with_errors"].empty())
        checks["status"] = "errors";
    else if (!checks["warnings"].empty() || !checks["objects_with_warnings"].empty())
        checks["status"] = "warnings";
    return checks;
}
} // namespace

// What the user changed from the presets they started from, and each filament's
// temperatures against its recommended range. User preset names stay local:
// only the name of the system preset underneath is given.
static json settings_review()
{
    auto& bundle = *wxGetApp().preset_bundle;
    json  review = {{"process", nullptr},
                    {"filaments", json::array()},
                    {"note", "Settings that differ from the preset underneath; far marks a number at least double or at most half "
                             "the preset's. A difference is not a mistake by itself."}};
    if (const auto* parent = bundle.prints.get_selected_preset_parent()) {
        review["process"]             = AI::changed_from_preset(bundle.prints.get_edited_preset().config, parent->config, AI::Scope::Process);
        review["process"]["based_on"] = parent->name;
    }
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        const auto&   name   = bundle.filament_presets[i];
        const Preset* preset = name == bundle.filaments.get_selected_preset_name() ? &bundle.filaments.get_edited_preset() :
                                                                                    bundle.filaments.find_preset(name);
        if (!preset)
            continue;
        json        item  = {{"filament", i + 1}, {"temperature", AI::filament_temperature_check(preset->config)}};
        const auto* types = preset->config.option<ConfigOptionStrings>("filament_type");
        if (types && !types->values.empty())
            item["type"] = types->values.front();
        if (const auto* parent = bundle.filaments.get_preset_parent(*preset)) {
            item["based_on"] = parent->name;
            item.update(AI::changed_from_preset(preset->config, parent->config, AI::Scope::Filament, 8));
        }
        review["filaments"].push_back(std::move(item));
    }
    return review;
}

DynamicPrintConfig ai_design_config(Plater& plater, const ModelVolume* generated_part)
{
    auto        config = wxGetApp().preset_bundle->full_config();
    auto&       plates = plater.get_partplate_list();
    auto*       plate  = plates.get_curr_plate();
    const auto* object = generated_part ? generated_part->get_object() : nullptr;
    // Parts of a design may have been moved to another plate. Prefer the active instance
    // when an object is printed on more than one plate.
    if (object) {
        const auto& objects = plater.model().objects;
        const auto  found   = std::find(objects.begin(), objects.end(), object);
        if (found != objects.end()) {
            const int oi = int(found - objects.begin());
            int       chosen = -1;
            for (size_t ii = 0; ii < object->instances.size(); ++ii) {
                const int index = plates.find_instance(oi, int(ii));
                if (index >= 0 && (chosen < 0 || index == plates.get_curr_plate_index()))
                    chosen = index;
                if (chosen == plates.get_curr_plate_index())
                    break;
            }
            if (chosen >= 0)
                plate = plates.get_plate(chosen);
        }
    }
    if (plate)
        config.apply(*plate->config());
    if (object) {
        config.apply(object->config.get());
        config.apply(generated_part->config.get());
        if (const int filament = generated_part->extruder_id(); filament > 0)
            config.set_key_value("extruder", new ConfigOptionInt(filament));
    }
    return config;
}

json ai_plate_context(Plater& plater)
{
    const auto model  = printer_model();
    json       result = {{"printer", {{"model", model}, {"knowledge_machine", AI::knowledge_machine(model)}}},
                         {"active_plate", nullptr},
                         {"objects", json::array()},
                         {"slice", ai_slice_status(plater)}};
    auto*      plate  = plater.get_partplate_list().get_curr_plate();
    if (!plate)
        return result;
    const auto center      = plate->get_center_origin();
    const auto size        = plate->get_size();
    result["active_plate"] = {{"index", plater.get_partplate_list().get_curr_plate_index()},
                              {"surface_center_mm", {center.x(), center.y(), center.z()}},
                              {"size_xy_mm", {size.x(), size.y()}}};
    const auto& objects    = plater.model().objects;
    for (size_t oi = 0; oi < objects.size(); ++oi) {
        const auto* object    = objects[oi];
        json        instances = json::array();
        json        issues    = AI::mesh_issues(object->get_object_stl_stats());
        for (size_t ii = 0; ii < object->instances.size(); ++ii) {
            if (!plate->contain_instance(int(oi), int(ii)))
                continue;
            const auto box = object->instance_bounding_box(ii);
            const auto id  = std::to_string(object->instances[ii]->id().id);
            instances.push_back({{"id", id},
                                 {"size_mm", {box.size().x(), box.size().y(), box.size().z()}},
                                 {"center_mm", {box.center().x(), box.center().y(), box.center().z()}},
                                 {"printable", object->instances[ii]->printable}});
            // The same placement checks that drive the plate's boundary warning.
            if (plate->check_outside(int(oi), int(ii)))
                issues.push_back({{"code", "outside_plate"},
                                  {"severity", "error"},
                                  {"instance_id", id},
                                  {"message", "Crosses the plate boundary or an exclusion area, or exceeds the build height. Move it fully "
                                              "onto the plate or make it smaller."}});
            if (box.min.z() < SINKING_Z_THRESHOLD)
                issues.push_back({{"code", "below_bed"},
                                  {"severity", "info"},
                                  {"instance_id", id},
                                  {"message", "Part of this instance is below the bed and will not be printed."}});
        }
        if (instances.empty())
            continue;
        json entry = {{"id", std::to_string(object->id().id)},
                      {"name", object->name},
                      {"part_count", object->volumes.size()},
                      {"instances", std::move(instances)},
                      {"issues", std::move(issues)}};
        // What the application's fixed rules find wrong with the object as it would print now.
        if (plater.printer_technology() == ptFFF)
            if (const auto risks = ai_print_risks(plater, *object); !risks.empty())
                entry["print_risks"] = AI::print_risks_json(risks);
        result["objects"].push_back(std::move(entry));
    }
    if (plater.printer_technology() == ptFFF) {
        result["design_profile"]   = AI::design_profile(ai_design_config(plater), plater.build_volume().printable_height());
        result["pre_slice_checks"] = pre_slice_checks(plater, *plate, result["objects"]);
        if (ai_print_guidance_enabled())
            result["settings_review"] = settings_review();
    }
    return result;
}

AI::ModelToolContext ai_model_context(Plater& plater, bool include_selection, AI::ContextParts* parts)
{
    std::vector<std::string> selected;
    for (const auto& [index, instances] : plater.get_selection().get_content())
        if (include_selection && index >= 0 && size_t(index) < plater.model().objects.size())
            selected.push_back(std::to_string(plater.model().objects[index]->id().id));
    // Config values participate only in the local fingerprint. Credentials and
    // file paths are not exposed in the model context.
    const auto config       = wxGetApp().preset_bundle->full_config();
    json       fingerprint  = json::object();
    json       active_plate = nullptr;
    if (auto* plate = plater.get_partplate_list().get_curr_plate()) {
        const auto center = plate->get_center_origin();
        const auto bounds = plate->get_bounding_box();
        active_plate      = {{"index", plater.get_partplate_list().get_curr_plate_index()},
                             {"surface_center_mm", {center.x(), center.y(), center.z()}},
                             {"size_xy_mm", {bounds.size().x(), bounds.size().y()}}};
    }
    for (const auto& key : config.keys())
        fingerprint[key] = config.opt_serialize(key);
    // Preset identities and edited values also guard preview rollback, even
    // when a particular edited filament is masked in the composed config.
    for (const auto* presets :
         std::array<const PresetCollection*, 3>{&wxGetApp().preset_bundle->prints, &wxGetApp().preset_bundle->filaments,
                                                &wxGetApp().preset_bundle->printers}) {
        const auto& preset = presets->get_edited_preset();
        json        values;
        for (const auto& key : preset.config.keys())
            values[key] = preset.config.opt_serialize(key);
        fingerprint["edited_presets"].push_back({{"name", preset.name}, {"values", values}});
    }
    if (include_selection) {
        fingerprint["active_plate"]       = active_plate;
        fingerprint["plate"]              = plater.get_partplate_list().get_curr_plate_index();
        fingerprint["selected_volumes"]   = plater.get_selection().get_volume_idxs();
        fingerprint["selected_instances"] = json::array();
        for (const auto& [index, instances] : plater.get_selection().get_content())
            fingerprint["selected_instances"].push_back({{"object_index", index}, {"instances", instances}});
    }
    auto context = AI::capture_model_tool_context(plater.model(), selected, physical_colors(), wxGetApp().preset_bundle->mixed_filaments,
                                                  fingerprint.dump(), parts);
    context.data["active_plate"]  = active_plate;
    context.data["plate_context"] = ai_plate_context(plater);
    for (size_t oi = 0; oi < plater.model().objects.size(); ++oi)
        for (size_t ii = 0; ii < plater.model().objects[oi]->instances.size(); ++ii) {
            const int plate_index                                           = plater.get_partplate_list().find_instance(int(oi), int(ii));
            context.data["objects"][oi]["instances"][ii]["plate_index"]     = plate_index;
            context.data["objects"][oi]["instances"][ii]["on_active_plate"] = plate_index >= 0 &&
                                                                              plate_index ==
                                                                                  plater.get_partplate_list().get_curr_plate_index();
        }
    for (size_t oi = 0; oi < plater.model().objects.size(); ++oi)
        for (size_t vi = 0; vi < plater.model().objects[oi]->volumes.size(); ++vi)
            if (ai_generated_models().find(*plater.model().objects[oi]->volumes[vi]))
                context.data["objects"][oi]["volumes"][vi]["generated_with_openscad"] = true;
    context.data["selected_parts"] = json::array();
    for (const auto index : plater.get_selection().get_volume_idxs()) {
        const auto* selected_volume = plater.get_selection().get_volume(index);
        if (!selected_volume || selected_volume->object_idx() < 0 || selected_volume->volume_idx() < 0 ||
            size_t(selected_volume->object_idx()) >= plater.model().objects.size())
            continue;
        const auto* object = plater.model().objects[size_t(selected_volume->object_idx())];
        if (size_t(selected_volume->volume_idx()) >= object->volumes.size() || selected_volume->instance_idx() < 0 ||
            size_t(selected_volume->instance_idx()) >= object->instances.size())
            continue;
        context.data["selected_parts"].push_back(
            {{"object_id", std::to_string(object->id().id)},
             {"volume_id", std::to_string(object->volumes[size_t(selected_volume->volume_idx())]->id().id)},
             {"instance_id", std::to_string(object->instances[size_t(selected_volume->instance_idx())]->id().id)}});
    }
    return context;
}

static bool repair_available(Plater& plater)
{
    const auto& selection = plater.get_selection();
    return is_windows10() && !plater.model().objects.empty() && !selection.is_empty() && !selection.is_wipe_tower() &&
           plater.can_fix_through_netfabb();
}

json ai_model_tools(Plater& plater)
{
    json  available = json::array();
    auto& gizmos    = plater.canvas3D()->get_gizmos_manager();
    for (const auto& [name, type] : editors) {
        const auto* tool = gizmos.get_gizmo(type);
        available.push_back({{"editor", name}, {"available_for_current_selection", tool && tool->is_activable()}});
    }
    available.push_back(
        {{"editor", "variable_layers"}, {"available_for_current_selection", plater.canvas3D()->is_layers_editing_allowed()}});
    available.push_back({{"editor", "color_mixing"}, {"available_for_current_selection", physical_colors().size() >= 2}});
    available.push_back({{"editor", "repair"}, {"available_for_current_selection", repair_available(plater)}});
    return {{"operations", AI::model_tool_catalog()},
            {"native_editors", available},
            {"notes",
             "Parameterized edits update a cumulative live preview. Native editors require a separate interactive handoff. Printing and "
             "file uploads are not model tools."}};
}

namespace {
void editable(Plater& plater)
{
    ready(plater);
    if (plater.canvas3D()->is_layers_editing_enabled())
        throw std::runtime_error("Close variable layer height editing before preparing an assistant edit.");
    if (plater.canvas3D()->get_gizmos_manager().get_current_type() != Gizmos::Undefined)
        throw std::runtime_error("Finish or close the active model editor before applying an assistant edit.");
}
} // namespace

std::unique_ptr<AIEditMeshWork> AIEditMeshWork::start(Plater& plater, const AI::ModelOperation& operation)
{
    editable(plater);
    auto work = AI::mesh_work(plater.model(), operation);
    return work ? std::unique_ptr<AIEditMeshWork>(new AIEditMeshWork(std::move(*work))) : nullptr;
}

AIEditMeshWork::AIEditMeshWork(AI::MeshWork work) : m_work(std::move(work))
{
    m_thread = std::thread([this] {
        const auto since = std::chrono::steady_clock::now();
        try {
            m_worked = AI::work_mesh(m_work, [this] {
                if (m_cancel.load())
                    throw std::runtime_error("Stopped by the user.");
            });
        } catch (const std::exception& error) {
            m_error = error.what();
        } catch (...) {
            m_error = "The mesh operation failed.";
        }
        m_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - since).count();
        m_done.store(true);
    });
}

AIEditMeshWork::~AIEditMeshWork()
{
    cancel();
    if (m_thread.joinable())
        m_thread.join();
}

const AI::WorkedMesh& AIEditMeshWork::worked() const
{
    if (!m_done.load())
        throw std::runtime_error("The mesh operation is still running.");
    if (!m_worked)
        throw std::runtime_error(m_error.empty() ? "The mesh operation failed." : m_error);
    return *m_worked;
}

AI::PreparedModelEdit ai_prepare_model_edit(Plater& plater, const AI::ModelOperation& operation, const AI::WorkedMesh* worked)
{
    editable(plater);
    auto       resolved = operation;
    const auto colors   = physical_colors();
    const auto display  = build_mixed_filament_display_context(colors);
    if (resolved.operation == "match_color") {
        wxColour target;
        if (!try_parse_color_match_hex(wxString::FromUTF8(resolved.parameters.at("color").get<std::string>()), target))
            throw std::runtime_error("Use a target color in #RRGGBB format.");
        const auto recipe = build_best_color_match_recipe(colors, target, resolved.parameters.value("min_component_percent", 0),
                                                          resolved.parameters.value("max_component_percent", 100), true, &display);
        if (!recipe.valid)
            throw std::runtime_error("No compatible mixing recipe was found with the loaded filaments.");
        const auto                weights = expand_color_match_recipe_weights(recipe, colors.size());
        std::vector<unsigned int> ids;
        std::vector<int>          percentages;
        for (size_t i = 0; i < weights.size(); ++i)
            if (weights[i] > 0) {
                ids.push_back(unsigned(i + 1));
                percentages.push_back(weights[i]);
            }
        if (ids.size() == 1) {
            if (resolved.object_id.empty())
                throw std::runtime_error(
                    "The closest color is an existing physical filament. Assign that filament instead of creating a mix.");
            resolved.operation  = "assign_filament";
            resolved.parameters = {{"filament_id", ids.front()}};
        } else {
            resolved.operation  = "create_mix";
            resolved.parameters = {{"components", ids}, {"percentages", percentages}};
        }
    }
    if (resolved.operation == "create_mix") {
        const auto ids = resolved.parameters.at("components").get<std::vector<unsigned int>>();
        for (unsigned int a : ids)
            for (unsigned int b : ids) {
                if (a == 0 || b == 0 || a > colors.size() || b > colors.size())
                    throw std::runtime_error("Choose loaded physical filament IDs.");
                if (a != b && a <= display.compatible_filaments.size() && b <= display.compatible_filaments[a - 1].size() &&
                    !display.compatible_filaments[a - 1][b - 1])
                    throw std::runtime_error("These filaments are not compatible for this mixing recipe.");
            }
    }
    std::optional<Vec3d> plate_center;
    if (auto* plate = plater.get_partplate_list().get_curr_plate())
        plate_center = plate->get_center_origin();
    std::optional<DynamicPrintConfig> settings;
    const AI::FeatureReport*          features = nullptr;
    for (const auto* object : plater.model().objects)
        if (std::to_string(object->id().id) == resolved.object_id) {
            settings      = object_settings(*object);
            const auto it = feature_reports().find(resolved.object_id);
            if (it != feature_reports().end())
                features = &it->second;
        }
    auto result = AI::prepare_model_edit(plater.model(), wxGetApp().preset_bundle->mixed_filaments, colors, resolved, resources_dir(),
                                         plate_center, settings ? &*settings : nullptr, features, worked, ai_print_guidance_enabled());
    if (result.mixes_changed) {
        // Use the same calibrated preview pipeline as the native mixing dialog.
        auto&                       mix = result.mixes.mixed_filaments().back();
        MixedColorMatchRecipeResult recipe;
        recipe.valid                      = true;
        recipe.component_a                = mix.component_a;
        recipe.component_b                = mix.component_b;
        recipe.mix_b_percent              = mix.mix_b_percent;
        recipe.gradient_component_ids     = mix.gradient_component_ids;
        recipe.gradient_component_weights = mix.gradient_component_weights;
        mix.display_color = compute_color_match_recipe_display_color(recipe, display).GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
        result.result["preview_color"] = mix.display_color;
        result.result["components"]    = resolved.parameters["components"];
        result.result["percentages"]   = resolved.parameters["percentages"];
    }
    return result;
}

void ai_commit_model_edit(Plater& plater, AI::PreparedModelEdit&& edit, const std::string& name)
{
    ready(plater);
    auto& bundle = *wxGetApp().preset_bundle;
    if (edit.model_changed && plater.canvas3D()->get_gizmos_manager().get_current_type() != Gizmos::Undefined)
        throw std::runtime_error("Finish or close the active model editor before applying this edit.");
    if (edit.model_changed && plater.canvas3D()->is_layers_editing_enabled())
        throw std::runtime_error("Close variable layer height editing before applying this edit.");
    Model before;
    if (edit.model_changed)
        before = plater.model();
    auto       mixes_before   = bundle.mixed_filaments;
    const auto project_before = bundle.project_config;
    plater.take_snapshot(name);
    try {
        if (edit.model_changed) {
            plater.deselect_all();
            plater.model().replace_objects(std::move(edit.model));
            plater.get_partplate_list().reload_all_objects();
        }
        if (edit.mixes_changed) {
            bundle.mixed_filaments = std::move(edit.mixes);
            bundle.project_config.set_key_value("mixed_filament_definitions",
                                                new ConfigOptionString(bundle.mixed_filaments.serialize_custom_entries()));
            plater.on_filaments_change(physical_colors().size());
            plater.sidebar().update_color_mix_panel();
        }
        plater.on_config_change(bundle.full_config());
        plater.update(false, true);
        wxGetApp().obj_list()->update_after_undo_redo();
        if (edit.result.contains("object_id")) {
            AI::ModelOperation target;
            target.object_id = edit.result["object_id"];
            try {
                select_target(plater, target);
            } catch (const std::exception&) {}
        }
        plater.object_list_changed();
        plater.post_slice_state_change_update();
        plater.update_title_dirty_status();
        if (edit.model_changed)
            for (auto* object : plater.model().objects)
                Slic3r::save_object_mesh(*object);
    } catch (...) {
        if (edit.model_changed) {
            plater.deselect_all();
            plater.model().replace_objects(std::move(before));
            plater.get_partplate_list().reload_all_objects();
        }
        if (edit.mixes_changed) {
            bundle.mixed_filaments = std::move(mixes_before);
            bundle.project_config  = project_before;
        }
        // Restore model data even if a UI refresh failed. Preserve the original error.
        try {
            if (edit.mixes_changed) {
                plater.on_filaments_change(physical_colors().size());
                plater.sidebar().update_color_mix_panel();
            }
            plater.on_config_change(bundle.full_config());
            plater.update(false, true);
            wxGetApp().obj_list()->update_after_undo_redo();
        } catch (...) {}
        throw;
    }
}

json ai_run_native_model_tool(Plater& plater, const AI::ModelOperation& operation)
{
    ready(plater);
    if (plater.canvas3D()->is_layers_editing_enabled() || plater.canvas3D()->get_gizmos_manager().get_current_type() != Gizmos::Undefined)
        throw std::runtime_error("Finish or close the current model editor before starting another workspace action.");
    select_target(plater, operation);
    if (operation.operation == "open_editor") {
        const auto editor = operation.parameters.at("editor").get<std::string>();
        auto&      gizmos = plater.canvas3D()->get_gizmos_manager();
        const auto found  = editors.find(editor);
        if (found != editors.end()) {
            if (gizmos.get_current_type() != found->second && !gizmos.open_gizmo(found->second))
                throw std::runtime_error("This editor is unavailable for the current selection.");
        } else if (editor == "variable_layers") {
            if (!plater.canvas3D()->is_layers_editing_allowed())
                throw std::runtime_error("Select an object that supports variable layer heights.");
            plater.canvas3D()->enable_layers_editing(true);
        } else if (editor == "repair") {
            if (!repair_available(plater))
                throw std::runtime_error("Select an object or part that supports repair.");
            wxGetApp().obj_list()->fix_through_netfabb();
        } else if (editor == "color_mixing") {
            const auto colors = physical_colors();
            if (colors.size() < 2)
                throw std::runtime_error("Add at least two physical filaments first.");
            MixedFilamentDialog dialog(&plater, colors);
            if (dialog.ShowModal() != wxID_OK)
                return {{"status", "cancelled"}, {"applied", false}};
            AI::PreparedModelEdit edit;
            edit.mixes            = wxGetApp().preset_bundle->mixed_filaments;
            const auto&  chosen   = dialog.GetResult();
            const size_t old_size = edit.mixes.mixed_filaments().size();
            edit.mixes.add_custom_filament(chosen.component_a, chosen.component_b, chosen.mix_b_percent, colors);
            if (edit.mixes.mixed_filaments().size() == old_size)
                throw std::runtime_error("The mixed filament could not be added.");
            const auto stable_id                          = edit.mixes.mixed_filaments().back().stable_id;
            edit.mixes.mixed_filaments().back()           = chosen;
            edit.mixes.mixed_filaments().back().stable_id = stable_id;
            edit.mixes.mixed_filaments().back().custom    = true;
            edit.mixes_changed                            = true;
            ai_commit_model_edit(plater, std::move(edit), "Add mixed filament");
            return {{"status", "applied_in_native_dialog"}, {"applied", true}};
        } else
            throw std::runtime_error("Unknown native editor.");
        plater.canvas3D()->set_as_dirty();
        return {{"status", "editor_opened"}, {"editor", editor}, {"requires_interaction", true}};
    }
    const auto action = operation.parameters.at("action").get<std::string>();
    if (action == "arrange") {
        if (!plater.can_arrange())
            throw std::runtime_error("Arrange is unavailable.");
        plater.arrange();
    } else if (action == "orient")
        plater.orient();
    else if (action == "split_objects") {
        if (!plater.can_split_to_objects())
            throw std::runtime_error("This selection cannot be split into objects.");
        wxGetApp().obj_list()->split();
    } else if (action == "merge_objects") {
        if (!wxGetApp().obj_list()->can_merge_to_multipart_object())
            throw std::runtime_error("Select multiple objects to merge.");
        wxGetApp().obj_list()->merge(true);
    } else if (action == "split_instances") {
        if (!wxGetApp().obj_list()->can_split_instances())
            throw std::runtime_error("This selection has no instances to separate.");
        wxGetApp().obj_list()->split_instances();
    } else if (action == "fill_bed")
        plater.fill_bed_with_instances();
    else if (action == "fit_to_bed")
        plater.scale_selection_to_fit_print_volume();
    else
        throw std::runtime_error("Unknown native action.");
    return {{"status", "native_action_dispatched"},
            {"action", action},
            {"note", "Inspect the workspace; native jobs or dialogs may still be active."}};
}

AI::GeneratedModels& ai_generated_models()
{
    static AI::GeneratedModels models;
    return models;
}

const ModelVolume& ai_generated_part(Plater& plater, const std::string& object_id)
{
    for (const auto* object : plater.model().objects) {
        if (std::to_string(object->id().id) != object_id)
            continue;
        const ModelVolume* found = nullptr;
        for (const auto* volume : object->volumes)
            if (ai_generated_models().find(*volume)) {
                if (found)
                    throw std::runtime_error("This object has several generated parts and cannot be rebuilt. Leave object_id empty to "
                                             "create a new object.");
                found = volume;
            }
        if (!found)
            throw std::runtime_error("This object was not made by generate_model in this session, or its mesh changed since. Leave "
                                     "object_id empty to create a new object, or use the native model tools.");
        return *found;
    }
    throw std::runtime_error("The object no longer exists. Read get_model_context again.");
}

std::vector<AI::PlacedPart> ai_generated_set(Plater& plater, const std::string& object_id)
{
    const auto& part   = ai_generated_part(plater, object_id);
    const auto* source = ai_generated_models().find(part);
    // A design from before designs had parts is alone.
    if (source->set == 0)
        return {{source->part, object_id, std::to_string(part.id().id)}};
    std::vector<AI::PlacedPart> set;
    for (const auto* object : plater.model().objects)
        for (const auto* volume : object->volumes)
            if (const auto* other = ai_generated_models().find(*volume); other && other->set == source->set) {
                if (other->code != source->code || other->design != source->design || other->parts != source->parts)
                    throw std::runtime_error("These parts belong to different design revisions. Restore a consistent revision before rebuilding.");
                set.push_back({other->part, std::to_string(object->id().id), std::to_string(volume->id().id)});
            }
    return set;
}

bool ai_reported_feature(const std::string& object_id, const std::string& feature_id)
{
    const auto report = feature_reports().find(object_id);
    return report != feature_reports().end() &&
           std::any_of(report->second.features.begin(), report->second.features.end(),
                       [&](const AIPrintAssistant::ModelFeature& feature) { return feature.id == feature_id; });
}

namespace {
// The object a cached report is of and the instance it was read at, while both are as the report found
// them; the object is null once it or its settings have changed.
struct ReportedObject
{
    const AI::FeatureReport* report   = nullptr;
    const ModelObject*       object   = nullptr;
    size_t                   instance = 0;
};
ReportedObject reported_object(Plater& plater, const std::string& object_id)
{
    const auto report = feature_reports().find(object_id);
    if (report == feature_reports().end())
        return {};
    const auto& objects = plater.model().objects;
    const auto  object  = std::find_if(objects.begin(), objects.end(), [&](const ModelObject* o) { return std::to_string(o->id().id) == object_id; });
    if (object == objects.end())
        return {};
    const auto& instances = (*object)->instances;
    const auto  instance  = std::find_if(instances.begin(), instances.end(),
                                         [&](const ModelInstance* i) { return std::to_string(i->id().id) == report->second.instance_id; });
    if (instance == instances.end() ||
        AI::feature_geometry_key(**object, size_t(instance - instances.begin()), object_settings(**object)) != report->second.geometry_key)
        return {};
    return {&report->second, *object, size_t(instance - instances.begin())};
}
} // namespace

size_t ai_feature_triangle_limit() { return AI::MAX_FEATURE_TRIANGLES; }

const AI::FeatureReport* ai_fresh_feature_report(Plater& plater, const std::string& object_id)
{
    return reported_object(plater, object_id).report;
}

AI::RiskInputs ai_support_state(Plater& plater, const ModelObject& object, const DynamicPrintConfig* changes, bool shared)
{
    auto config = wxGetApp().preset_bundle->full_config();
    if (changes && shared)
        config.apply(*changes);
    if (auto* plate = plater.get_partplate_list().get_curr_plate())
        config.apply(*plate->config());
    config.apply(object.config.get());
    if (changes && !shared)
        config.apply(*changes);
    AI::RiskInputs inputs;
    AI::read_support_state(inputs, object, config);
    return inputs;
}

std::vector<std::string> ai_open_cavities(Plater& plater, const std::string& object_id)
{
    const auto reported = reported_object(plater, object_id);
    return reported.report ? AI::open_cavities(*reported.report, *reported.object, reported.instance) : std::vector<std::string>{};
}

std::vector<AI::PrintRisk> ai_print_risks(Plater& plater, const ModelObject& object)
{
    if (!ai_print_guidance_enabled())
        return {};
    auto           inputs  = ai_support_state(plater, object);
    const auto&    objects = plater.model().objects;
    const auto     index   = std::find(objects.begin(), objects.end(), &object) - objects.begin();
    auto*          plate   = plater.get_partplate_list().get_curr_plate();
    inputs.printable_height = plater.build_volume().printable_height();
    // The tallest of its instances on the active plate.
    for (size_t ii = 0; ii < object.instances.size(); ++ii)
        if (!plate || plate->contain_instance(int(index), int(ii))) {
            // From the convex hulls, which are kept: this runs at every check of the plate, and the top
            // of a hull is the top of its mesh.
            const auto bounds = object.instance_convex_hull_bounding_box(ii);
            if (!bounds.defined)
                continue;
            inputs.object_height = std::max(inputs.object_height, bounds.max.z());
            if (object.instances[ii]->printable && AI::avoid_loop_wipe(bounds.size(), inputs.printable_height))
                inputs.avoid_wipe = true;
        }
    const auto reported     = reported_object(plater, std::to_string(object.id().id));
    if (reported.report)
        inputs.open_cavities = AI::open_cavities(*reported.report, object, reported.instance);
    return AI::print_risks(reported.report, inputs);
}

indexed_triangle_set ai_feature_mark(Plater& plater, const std::string& object_id, const std::string& feature_id, bool* underside)
{
    if (underside)
        *underside = false;
    // Only while the object is as the report found it: a mark in the wrong place is worse than none.
    const auto* report = ai_fresh_feature_report(plater, object_id);
    if (!report)
        return {};
    const auto feature = std::find_if(report->features.begin(), report->features.end(),
                                      [&](const AIPrintAssistant::ModelFeature& item) { return item.id == feature_id; });
    if (feature == report->features.end() || !feature->box.defined)
        return {};
    try {
        const bool overhang = feature->kind == "overhang" || feature->kind == "bridge";
        if (underside)
            *underside = overhang;
        // An overhang is marked as a blocker would cover it, the whole underside; other features as they are, a little proud.
        return feature->kind == "overhang" ? AI::support_blocker_mesh(*report, {&*feature}, true, 0.) :
                                             AI::feature_modifier_mesh(*feature, true, 0.4);
    } catch (const std::exception&) {
        return {};
    }
}

AIFeatureDetection::AIFeatureDetection(Plater& plater, const json& arguments)
{
    if (!arguments.is_object() || !arguments.contains("object_id") || !arguments["object_id"].is_string())
        throw std::runtime_error("Give the object_id of an object on the active plate.");
    for (auto it = arguments.begin(); it != arguments.end(); ++it)
        if (it.key() != "object_id" && it.key() != "kinds" && it.key() != "limit")
            throw std::runtime_error("Unknown argument: " + it.key());
    m_object_id = arguments["object_id"].get<std::string>();
    if (arguments.contains("kinds"))
        m_kinds = arguments["kinds"].get<std::vector<std::string>>();
    if (const auto limit = arguments.find("limit"); limit != arguments.end()) {
        if (!limit->is_number_integer() || *limit < 1 || *limit > 50)
            throw std::runtime_error("Use an integer limit from 1 to 50.");
        m_limit = limit->get<size_t>();
    }
    // An unknown kind is refused before any work, not after detection.
    AI::feature_report_json({}, m_kinds, m_limit);
    if (plater.printer_technology() != ptFFF)
        throw std::runtime_error("Feature detection supports filament printing only.");
    // Reports of objects that no longer exist can never be asked for again.
    auto&       reports = feature_reports();
    const auto& objects = plater.model().objects;
    for (auto it = reports.begin(); it != reports.end();)
        it = std::any_of(objects.begin(), objects.end(), [&](const ModelObject* o) { return std::to_string(o->id().id) == it->first; }) ?
                 std::next(it) :
                 reports.erase(it);
    auto* plate = plater.get_partplate_list().get_curr_plate();
    for (size_t oi = 0; plate && oi < objects.size(); ++oi) {
        const auto& object = *objects[oi];
        if (std::to_string(object.id().id) != m_object_id)
            continue;
        size_t instance = object.instances.size();
        for (size_t ii = 0; ii < object.instances.size() && instance == object.instances.size(); ++ii)
            if (plate->contain_instance(int(oi), int(ii)))
                instance = ii;
        if (instance == object.instances.size())
            break;
        // Modifiers and blockers are not read, so they do not count.
        if (const auto triangles = AI::solid_triangles(object); triangles > ai_feature_triangle_limit())
            throw std::runtime_error("This object has " + std::to_string(triangles) + " triangles, and its features are read "
                                     "up to " + std::to_string(ai_feature_triangle_limit()) + ". Tell the user to simplify it first "
                                     "(right-click the object, Simplify Model), then read it again.");
        auto       settings = object_settings(object);
        const auto cached   = reports.find(m_object_id);
        if (cached != reports.end() && cached->second.geometry_key == AI::feature_geometry_key(object, instance, settings) &&
            cached->second.instance_id == std::to_string(object.instances[instance]->id().id)) {
            m_done.store(true);
            return;
        }
        // The copy keeps the object's IDs and shares its meshes, which are never
        // modified in place, so the worker cannot race with edits in the window.
        m_model  = plater.model();
        m_thread = std::thread([this, oi, instance, settings = std::move(settings)] {
            try {
                m_report = AI::detect_model_features(*m_model.objects[oi], instance, settings, [this] {
                    if (m_cancel.load())
                        throw std::runtime_error("Stopped by the user.");
                });
            } catch (const std::exception& error) {
                m_error = error.what();
            }
            m_done.store(true);
        });
        return;
    }
    throw std::runtime_error("That object is not on the active plate. Read get_model_context for current IDs.");
}

AIFeatureDetection::~AIFeatureDetection()
{
    cancel();
    if (m_thread.joinable())
        m_thread.join();
}

void AIFeatureDetection::store()
{
    if (m_thread.joinable())
        m_thread.join();
    if (!m_error.empty())
        throw std::runtime_error(m_error);
    if (m_report) {
        // Where the time went, for the application's log: a reading that takes long is traced from there.
        double      total = 0.;
        std::string stages;
        for (const auto& [stage, ms] : m_report->phase_ms) {
            // The parts of the layer stage are counted within it.
            if (stage.rfind("layers: ", 0) != 0)
                total += ms;
            if (ms >= 50.)
                stages += (stages.empty() ? "" : ", ") + stage + " " + std::to_string(int(ms)) + " ms";
        }
        BOOST_LOG_TRIVIAL(info) << "Print assistant: features of object " << m_object_id << " read in " << int(total) << " ms ("
                                << m_report->triangles << " triangles, layer height " << m_report->params.layer_height
                                << (stages.empty() ? "" : "; " + stages) << ")";
        feature_reports()[m_object_id] = std::move(*m_report);
    }
    m_report.reset();
}

json AIFeatureDetection::take()
{
    store();
    const auto cached = feature_reports().find(m_object_id);
    if (cached == feature_reports().end())
        throw std::runtime_error("The feature report is no longer available. Read get_model_features again.");
    return AI::feature_report_json(cached->second, m_kinds, m_limit, ai_print_guidance_enabled());
}

namespace {
bool& monitor_in_scripts()
{
    static bool allowed = false;
    return allowed;
}
// The state an object's report depends on, or 0 when the object is not on the active plate.
std::uint64_t object_state(Plater& plater, const ModelObject& object, size_t index)
{
    auto* plate = plater.get_partplate_list().get_curr_plate();
    for (size_t ii = 0; plate && ii < object.instances.size(); ++ii)
        if (plate->contain_instance(int(index), int(ii)))
            return AI::feature_geometry_key(object, ii, object_settings(object));
    return 0;
}
} // namespace

AIPrintRiskMonitor::AIPrintRiskMonitor(Plater& plater) : m_plater(plater)
{
    m_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { tick(); });
}

AIPrintRiskMonitor::~AIPrintRiskMonitor()
{
    m_timer.Stop();
    // Every worker is told to stop before any is waited for.
    if (m_run)
        m_run->cancel();
    for (auto& run : m_stopped)
        run->cancel();
}

void AIPrintRiskMonitor::allow_in_scripts(bool allow) { monitor_in_scripts() = allow; }

bool AIPrintRiskMonitor::allowed() const
{
    if (m_plater.printer_technology() != ptFFF || !ai_risk_check_enabled())
        return false;
    // As GUI_App reads it: a session that was started with a script to run.
    const char* script = boost::nowide::getenv("SNAPMAKER_ORCA_AI_SCRIPT");
    return monitor_in_scripts() || script == nullptr || *script == 0;
}

void AIPrintRiskMonitor::update()
{
    // A project that is being edited is read once it has stood still for a moment.
    m_changed    = true;
    m_not_before = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    if (!m_timer.IsRunning())
        m_timer.Start(400);
}

void AIPrintRiskMonitor::stop_run()
{
    if (!m_run)
        return;
    m_run->cancel();
    m_stopped.push_back(std::move(m_run));
    m_object.clear();
}

void AIPrintRiskMonitor::pause()
{
    stop_run();
    m_changed = true;
    if (!m_timer.IsRunning())
        m_timer.Start(400);
}

void AIPrintRiskMonitor::tick()
{
    m_stopped.erase(std::remove_if(m_stopped.begin(), m_stopped.end(), [](const auto& run) { return run->done(); }), m_stopped.end());
    const auto& objects = m_plater.model().objects;
    auto        find    = [&](const std::string& id) {
        return std::find_if(objects.begin(), objects.end(), [&](const ModelObject* o) { return std::to_string(o->id().id) == id; });
    };
    if (m_run) {
        if (m_run->done()) {
            auto run = std::move(m_run);
            try {
                run->store();
            } catch (const std::exception& error) {
                BOOST_LOG_TRIVIAL(info) << "Print assistant: the features of object " << m_object << " were not read: " << error.what();
                m_failed[m_object] = m_state;
            }
            // A report that does not hold for the object it was just read from would be read again for ever.
            if (const auto object = find(m_object);
                object != objects.end() && object_state(m_plater, **object, size_t(object - objects.begin())) == m_state &&
                ai_fresh_feature_report(m_plater, m_object) == nullptr)
                m_failed[m_object] = m_state;
            m_object.clear();
            m_changed = true;
            // Shows what the report says; this calls update(), which is harmless here.
            m_plater.sync_ai_print_risks();
        } else if (const auto object = find(m_object);
                   m_changed && (object == objects.end() || object_state(m_plater, **object, size_t(object - objects.begin())) != m_state))
            // The object changed under the reading, whose report would describe what is no longer there.
            stop_run();
        if (m_run)
            return;
    }
    if (!allowed()) {
        // Switched off: nothing to do until the next change asks again.
        if (m_stopped.empty())
            m_timer.Stop();
        return;
    }
    // While the plate is sliced or the sliced view is open, and while the project is still being edited,
    // this is looked at again at the next tick.
    if (m_plater.is_background_process_slicing() || m_plater.is_preview_shown() || std::chrono::steady_clock::now() < m_not_before)
        return;
    m_changed = false;
    for (size_t index = 0; index < objects.size(); ++index) {
        const auto& object = *objects[index];
        const auto  id     = std::to_string(object.id().id);
        const auto  state  = object_state(m_plater, object, index);
        if (state == 0 || object.volumes.empty() || AI::solid_triangles(object) > ai_feature_triangle_limit())
            continue;
        if (const auto failed = m_failed.find(id); failed != m_failed.end() && failed->second == state)
            continue;
        if (ai_fresh_feature_report(m_plater, id) != nullptr)
            continue;
        try {
            m_run    = std::make_unique<AIFeatureDetection>(m_plater, json{{"object_id", id}});
            m_object = id;
            m_state  = state;
            return;
        } catch (const std::exception& error) {
            BOOST_LOG_TRIVIAL(info) << "Print assistant: the features of object " << id << " cannot be read: " << error.what();
            m_failed[id] = state;
        }
    }
    // Nothing left to read, and nothing winding down.
    if (m_stopped.empty())
        m_timer.Stop();
}

std::string ai_print_risk_text(const std::string& object_name, const std::vector<AI::PrintRisk>& risks)
{
    auto number = [](double value) {
        const double rounded = std::round(value * 10.) / 10.;
        return (boost::format(rounded == std::floor(rounded) ? "%.0f" : "%.1f") % rounded).str();
    };
    std::string text;
    auto        add = [&](const std::string& sentence) { text += (text.empty() ? "" : " ") + sentence; };
    for (const auto& risk : risks) {
        if (risk.code == "too_tall")
            add((boost::format(risk.value > risk.limit ?
                                   _u8L("%1% is %2% mm tall, more than the %3% mm this printer can print.") :
                                   _u8L("%1% is %2% mm tall, close to the %3% mm this printer can print. Tall prints wobble and come "
                                        "loose from the plate more easily. Check that the space below the bed is clear and the first "
                                        "layer sticks well.")) %
                 object_name % number(risk.value) % number(risk.limit))
                    .str());
        else if (risk.code == "supports_needed" && !risk.automatic_support_type.empty())
            add((boost::format(_u8L("%1% needs supports. Manual mode has no support enforcers.")) % object_name).str());
        else if (risk.code == "supports_needed")
            add((boost::format(risk.floating > 0 ? _u8L("%1% has areas that start in mid-air, and supports are off.") :
                               risk.overhangs > 0 ? _u8L("%1% has overhangs too steep to print in the air, and supports are off.") :
                                                    _u8L("%1% has bridges too long to print in the air, and supports are off.")) %
                 object_name)
                    .str());
        else if (risk.code == "supports_in_cavity")
            add((boost::format(_u8L("Supports would grow inside a closed cavity of %1%, where they cannot be taken out.")) % object_name).str());
    }
    return text;
}

json ai_model_source(Plater& plater, const json& arguments)
{
    if (!arguments.is_object() || arguments.size() != 1 || !arguments.contains("object_id") || !arguments["object_id"].is_string())
        throw std::runtime_error("get_model_source takes only object_id.");
    const auto  object_id = arguments["object_id"].get<std::string>();
    const auto& part      = ai_generated_part(plater, object_id);
    const auto* source    = ai_generated_models().find(part);
    json result = {{"object_id", object_id}, {"volume_id", std::to_string(part.id().id)}, {"name", source->name}, {"code", source->code}};
    if (source->design.is_object())
        result["design"] = source->design;
    if (plater.printer_technology() == ptFFF)
        result["design_profile"] = AI::design_profile(ai_design_config(plater, &part), plater.build_volume().printable_height());
    if (!source->parts.empty()) {
        // One program draws every part of the design; this object is the one it draws when part holds its name.
        result["part"]    = source->part;
        result["parts"]   = source->parts;
        result["objects"] = json::array();
        for (const auto& placed : ai_generated_set(plater, object_id))
            result["objects"].push_back({{"part", placed.part}, {"object_id", placed.object_id}});
    }
    return result;
}
} // namespace Slic3r::GUI
