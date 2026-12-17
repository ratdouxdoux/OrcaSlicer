#include "AIModelTools.hpp"
#include "AIModelFeatures.hpp"
#include "AIPrintAssistant.hpp"
#include "AIPrintRisks.hpp"
#include "Emboss.hpp"
#include "MeshBoolean.hpp"
#include "QuadricEdgeCollapse.hpp"
#include <openssl/sha.h>
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <boost/nowide/convert.hpp>
#include <cereal/types/vector.hpp>

namespace Slic3r::AIPrintAssistant {
namespace {
using json = nlohmann::json;
json str(const char* description = "") { return {{"type", "string"}, {"description", description}}; }
json number(double min, double max) { return {{"type", "number"}, {"minimum", min}, {"maximum", max}}; }
json enumeration(std::initializer_list<const char*> values) { return {{"type", "string"}, {"enum", values}}; }
json vector_schema(double min, double max, int size = 3)
{
    return {{"type", "array"}, {"items", number(min, max)}, {"minItems", size}, {"maxItems", size}};
}
json object_schema(json properties, json required = json::array())
{
    return {{"type", "object"}, {"properties", std::move(properties)}, {"required", std::move(required)}, {"additionalProperties", false}};
}
json        vec(const Vec3d& v) { return json::array({v.x(), v.y(), v.z()}); }
std::string id(ObjectID value) { return std::to_string(value.id); }

void validate(const json& value, const json& schema, const std::string& path)
{
    const auto type  = schema.value("type", "");
    bool       valid = type == "object"  ? value.is_object() :
                       type == "array"   ? value.is_array() :
                       type == "string"  ? value.is_string() :
                       type == "boolean" ? value.is_boolean() :
                       type == "integer" ? value.is_number_integer() :
                                           value.is_number();
    if (!valid)
        throw std::runtime_error("Invalid type for " + path + ".");
    if (schema.contains("enum") && std::find(schema["enum"].begin(), schema["enum"].end(), value) == schema["enum"].end())
        throw std::runtime_error("Unsupported value for " + path + ".");
    if (value.is_number()) {
        const double n = value.get<double>();
        if (!std::isfinite(n) || (schema.contains("minimum") && n < schema["minimum"].get<double>()) ||
            (schema.contains("maximum") && n > schema["maximum"].get<double>()))
            throw std::runtime_error("Out-of-range value for " + path + ".");
    } else if (value.is_string()) {
        if (value.get_ref<const std::string&>().size() > 2048)
            throw std::runtime_error("Text is too long for " + path + ".");
    } else if (value.is_array()) {
        if (value.size() < schema.value("minItems", size_t(0)) || value.size() > schema.value("maxItems", size_t(64)))
            throw std::runtime_error("Invalid array length for " + path + ".");
        for (const auto& element : value)
            validate(element, schema.at("items"), path);
    } else if (value.is_object() && !schema.contains("properties")) {
        // Free-form maps such as modifier settings; their consumer validates them.
        if (value.size() > 64)
            throw std::runtime_error("Too many entries in " + path + ".");
    } else if (value.is_object()) {
        for (const auto& key : schema.at("required"))
            if (!value.contains(key.get<std::string>()))
                throw std::runtime_error("Missing " + path + "." + key.get<std::string>() + ".");
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!schema.at("properties").contains(it.key()))
                throw std::runtime_error("Unknown argument: " + path + "." + it.key());
            validate(it.value(), schema["properties"][it.key()], path + "." + it.key());
        }
    }
}

Vec3d vector_value(const json& p, const char* key, const Vec3d& fallback = Vec3d::Zero())
{
    if (!p.contains(key))
        return fallback;
    return Vec3d(p[key][0].get<double>(), p[key][1].get<double>(), p[key][2].get<double>());
}
Vec3d face_normal(const std::string& face)
{
    if (face == "top")
        return Vec3d::UnitZ();
    if (face == "bottom")
        return -Vec3d::UnitZ();
    if (face == "right")
        return Vec3d::UnitX();
    if (face == "left")
        return -Vec3d::UnitX();
    if (face == "back")
        return Vec3d::UnitY();
    if (face == "front")
        return -Vec3d::UnitY();
    throw std::runtime_error("Choose top, bottom, front, back, left or right.");
}
ModelObject& find_object(Model& model, const std::string& object_id)
{
    for (auto* object : model.objects)
        if (id(object->id()) == object_id)
            return *object;
    throw std::runtime_error("The target object no longer exists. Read get_model_context again.");
}
ModelVolume& find_volume(ModelObject& object, const std::string& volume_id)
{
    for (auto* volume : object.volumes)
        if (id(volume->id()) == volume_id || (volume_id.empty() && object.volumes.size() == 1))
            return *volume;
    throw std::runtime_error("Specify a volume_id from get_model_context for this part.");
}
ModelInstance& instance(const ModelObject& object, const json& parameters)
{
    const auto wanted = parameters.value("instance_id", "");
    for (auto* item : object.instances)
        if (id(item->id()) == wanted || (wanted.empty() && object.instances.size() == 1))
            return *item;
    throw std::runtime_error("Specify the instance_id when an object has several instances.");
}
const ModelObject& find_object(const Model& model, const std::string& object_id) { return find_object(const_cast<Model&>(model), object_id); }
const ModelVolume& find_volume(const ModelObject& object, const std::string& volume_id)
{
    return find_volume(const_cast<ModelObject&>(object), volume_id);
}
void check_triangles(const std::string& operation, size_t triangles, const char* these_have)
{
    const size_t limit = edit_triangle_limit(operation);
    if (limit > 0 && triangles > limit)
        throw std::runtime_error("This operation takes up to " + std::to_string(limit) + " triangles, and " + these_have + " " +
                                 std::to_string(triangles) + ". " +
                                 (operation == "simplify" ?
                                      "The slicer's own tool takes more: tell the user where it is (right-click the object, Simplify Model)." :
                                      "Tell the user to simplify the object first (right-click the object, Simplify Model), then repeat "
                                      "the operation."));
}
// A part given a new mesh does not work out its hull itself, so the hull comes with the mesh.
void replace_mesh(ModelVolume& volume, std::shared_ptr<const TriangleMesh> mesh, std::shared_ptr<const TriangleMesh> hull)
{
    if (!mesh || mesh->empty())
        throw std::runtime_error("This operation produced empty geometry.");
    volume.set_mesh(mesh);
    volume.set_convex_hull(std::move(hull));
    volume.set_new_unique_id();
    volume.supported_facets.reset();
    volume.seam_facets.reset();
    volume.mmu_segmentation_facets.reset();
    volume.fuzzy_skin_facets.reset();
    volume.text_configuration.reset();
    volume.emboss_shape.reset();
    volume.get_object()->invalidate_bounding_box();
}
void replace_mesh(ModelVolume& volume, TriangleMesh mesh)
{
    if (mesh.empty())
        throw std::runtime_error("This operation produced empty geometry.");
    auto hull = std::make_shared<const TriangleMesh>(mesh.convex_hull_3d());
    replace_mesh(volume, std::make_shared<const TriangleMesh>(std::move(mesh)), std::move(hull));
}
ModelVolumeType volume_type(const std::string& value)
{
    if (value == "negative")
        return ModelVolumeType::NEGATIVE_VOLUME;
    if (value == "modifier")
        return ModelVolumeType::PARAMETER_MODIFIER;
    if (value == "support_blocker")
        return ModelVolumeType::SUPPORT_BLOCKER;
    if (value == "support_enforcer")
        return ModelVolumeType::SUPPORT_ENFORCER;
    return ModelVolumeType::MODEL_PART;
}
} // namespace

json model_tool_catalog()
{
    json catalog = json::array();
    auto add     = [&](const char* name, const char* description, json properties, json required = json::array()) {
        catalog.push_back({{"operation", name}, {"description", description}, {"parameters", object_schema(properties, required)}});
    };
    const auto face      = enumeration({"top", "bottom", "front", "back", "left", "right"});
    const auto part_type = enumeration({"part", "negative", "modifier", "support_blocker", "support_enforcer"});
    const json boolean   = {{"type", "boolean"}};
    add("transform",
        "Move, rotate, scale, resize or mirror an object instance or part about its centre. Move and size use mm, rotate uses degrees, "
        "scale uses positive XYZ factors and mirror uses 1 (unchanged) or -1 (reflect) per axis.",
        {{"mode", enumeration({"move", "rotate", "scale", "size", "mirror"})},
         {"value", vector_schema(-10000, 10000)},
         {"instance_id", str()},
         {"drop_to_bed", boolean}},
        {"mode", "value"});
    add("drop_to_bed", "Place the object's instances on the bed.", json::object());
    add("reset_layer_heights",
        "Remove the object's variable layer height profile, so it prints at the uniform layer height of its settings again. "
        "get_model_context marks such objects with variable_layer_height. Use it when the slicer cannot slice a plate because "
        "its objects have different layer heights.",
        json::object());
    add("add_primitive",
        "Create a new object with empty object_id, or add a part/negative/modifier to an existing object_id. Size is XYZ in mm. "
        "Omit position_mm to centre a new object on the active plate with its bottom on the bed; an added part defaults to its parent "
        "object's centre. Only supply position_mm for an explicitly requested position; it is the shape's centre in world coordinates.",
        {{"shape", enumeration({"cube", "cylinder", "sphere", "cone", "torus", "wedge"})},
         {"size_mm", vector_schema(0.1, 2000)},
         {"position_mm", vector_schema(-10000, 10000)},
         {"type", part_type},
         {"name", str()},
         {"instance_id", str()}},
        {"shape", "size_mm"});
    const json text_properties = {{"text", str("Literal text to create, up to 256 UTF-8 bytes.")},
                                  {"face", face},
                                  {"height_mm", number(0.5, 200)},
                                  {"depth_mm", number(0.1, 50)},
                                  {"bold", boolean},
                                  {"mode", enumeration({"raised", "engraved"})},
                                  {"offset_mm", vector_schema(-2000, 2000, 2)},
                                  {"rotation_degrees", number(-360, 360)},
                                  {"instance_id", str()}};
    add("add_text",
        "Add editable native embossed/engraved text, centred on a flat axis-facing surface. For a cube's middle use face=top and "
        "offset_mm=[0,0]. Curved surface projection is available in the text editor.",
        text_properties, {"text", "face", "height_mm", "depth_mm"});
    add("edit_text", "Replace an existing native text part and place it on the specified face.", text_properties,
        {"text", "face", "height_mm", "depth_mm"});
    add("duplicate", "Duplicate an object with unique IDs and a world-space offset for each copy.",
        {{"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 20}}}, {"offset_mm", vector_schema(-2000, 2000)}},
        {"count", "offset_mm"});
    add("delete", "Delete object_id, or only volume_id when supplied. This is undoable.", json::object());
    add("rename", "Rename an object or part.", {{"name", str()}}, {"name"});
    add("set_part_type", "Convert a part to a model part, negative, modifier, support blocker or enforcer.", {{"type", part_type}},
        {"type"});
    add("assign_filament", "Assign a physical or mixed filament ID to an object or part.",
        {{"filament_id", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}}}, {"filament_id"});
    add("paint_surface",
        "Paint whole mesh facets on a face or within a world-space box: color, support, seam or fuzzy skin. Existing painting elsewhere is "
        "preserved. Set volume_id. Color painting needs filament_id unless erasing. For fuzzy_skin use paint or erase. "
        "Box selection uses triangle centres. Use the native editor for precise brush strokes.",
        {{"channel", enumeration({"color", "support", "seam", "fuzzy_skin"})},
         {"state", enumeration({"paint", "enforce", "block", "erase"})},
         {"face", enumeration({"all", "top", "bottom", "front", "back", "left", "right"})},
         {"angle_degrees", number(0, 90)},
         {"box_min_mm", vector_schema(-10000, 10000)},
         {"box_max_mm", vector_schema(-10000, 10000)},
         {"filament_id", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}},
         {"instance_id", str()}},
        {"channel", "state", "face"});
    const json settings = {{"type", "object"},
                           {"description", "Setting key: value pairs, typed as search_settings shows them. Only per-region settings "
                                           "(walls, infill, speeds, ...) apply inside a modifier. null removes a key."}};
    add("add_feature_modifier",
        "Add a modifier volume around features from get_model_features and give it settings that apply only inside it. Name the "
        "features one of four ways: feature_id for one, feature_ids for several, feature_kind for every feature of that kind, "
        "including those the report did not list, or feature_kinds for every feature of several kinds. Several features become one "
        "modifier: features that get the same settings belong in one. shape=mesh follows the feature band by band and is fitted to "
        "the solid it holds: whole separate pieces of the cross-section where it can, a clean cut where it must go through "
        "material, in line with the cuts of the object's other modifiers. shape=box fills the feature's bounding box, including "
        "any other geometry inside it, and is not fitted. margin_mm (default 1) grows either shape in every direction. The result's "
        "cut_through_solid_mm is how far it cuts through material in one layer: 0 means it holds whole pieces only. Settings that "
        "decide how walls are built split the walls along such a cut, which the result lists as walls_split. Layer height and other "
        "object-wide settings cannot vary inside a modifier. type=support_blocker makes the volume keep supports out instead and "
        "takes no settings: use it with shape=mesh and the default margin. On a cavity it covers the roof over the void too. On "
        "an overhang it covers the whole underside the supports would hold up there, which can reach past the feature, because a "
        "blocker over part of it leaves supports at its edge; the result gives that area as unsupported_underside_mm2.",
        {{"feature_id", str()},
         {"feature_ids", {{"type", "array"}, {"items", str()}, {"minItems", 1}, {"maxItems", 64}}},
         {"feature_kind", {{"type", "string"}, {"enum", feature_kinds()}}},
         {"feature_kinds", {{"type", "array"}, {"items", {{"type", "string"}, {"enum", feature_kinds()}}}, {"minItems", 1}, {"maxItems", 16}}},
         {"shape", enumeration({"box", "mesh"})},
         {"type", enumeration({"modifier", "support_blocker"})},
         {"margin_mm", number(0, 20)},
         {"settings", settings},
         {"name", str()}},
        {"shape"});
    add("set_modifier_settings", "Change the settings of the modifier volume_id. null removes a key.", {{"settings", settings}},
        {"settings"});
    add("split_parts", "Split a disconnected volume into parts, preserving its transform.", json::object());
    add("boolean",
        "Union, subtract or intersect two parts of the same object; consumes the second part. Replaces meshes and clears painting/text "
        "metadata on the result.",
        {{"other_volume_id", str()}, {"mode", enumeration({"union", "difference", "intersection"})}}, {"other_volume_id", "mode"});
    add("simplify", "Reduce a part's triangle count using the native quadric algorithm. Clears painting/text metadata on that part.",
        {{"reduction_percent", number(1, 95)}}, {"reduction_percent"});
    add("cut", "Cut an object with a world-space plane. The native cut editor additionally supports connectors and dovetails.",
        {{"position_mm", vector_schema(-10000, 10000)},
         {"normal", vector_schema(-1, 1)},
         {"keep", enumeration({"both", "upper", "lower"})},
         {"instance_id", str()}},
        {"position_mm", "normal", "keep"});
    add("create_mix",
        "Create a native mixed filament. Use distinct 1-based physical IDs and positive integer percentages totalling 100. "
        "Optionally assign it to "
        "object_id/volume_id. Gradient endpoints are first-component percentages across object height. Simple is the default for a pair; "
        "layer_cycle is the default for three or more components. Pattern tokens 1/2 refer to the first two components, higher tokens to "
        "physical filament IDs. Mixing is a print recipe, not merely a display color.",
        {{"components",
          {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}}, {"minItems", 2}, {"maxItems", 16}}},
         {"percentages",
          {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 99}}}, {"minItems", 2}, {"maxItems", 16}}},
         {"distribution", enumeration({"layer_cycle", "simple"})},
         {"pattern", str()},
         {"gradient", boolean},
         {"gradient_start_percent", number(0, 100)},
         {"gradient_end_percent", number(0, 100)}},
        {"components", "percentages"});
    add("match_color",
        "Find a native color-mixing recipe for a target #RRGGBB, then create it. Preview color is approximate. Optionally assign to "
        "object_id/volume_id.",
        {{"color", str()},
         {"min_component_percent", {{"type", "integer"}, {"minimum", 0}, {"maximum", 50}}},
         {"max_component_percent", {{"type", "integer"}, {"minimum", 50}, {"maximum", 100}}}},
        {"color"});
    add("open_editor", "Open any native model editor for interactive completion. Opening an editor does not mean an edit was applied.",
        {{"editor",
          enumeration({"move", "rotate", "scale", "lay_flat", "cut", "boolean", "supports", "seam", "fuzzy_skin", "color_paint", "text",
                       "svg", "measure", "assembly", "simplify", "brim_ears", "variable_layers", "color_mixing", "repair"})},
         {"instance_id", str()}},
        {"editor"});
    add("native_action",
        "Run a native selection action. Arrange/orient run as native background jobs; split/merge preserve native dialogs and validation.",
        {{"action", enumeration({"arrange", "orient", "split_objects", "merge_objects", "split_instances", "fill_bed", "fit_to_bed"})}},
        {"action"});
    return catalog;
}

json model_operation_schema()
{
    return {{"type", "object"},
            {"additionalProperties", false},
            {"properties",
             {{"context_id", str()},
              {"operation", str("An operation from list_model_tools.")},
              {"object_id", str("Object ID, or empty for a new object/mix/native selection action.")},
              {"volume_id", str("Part ID, or empty for an object operation.")},
              {"parameters", {{"type", "object"}}}}},
            {"required", {"context_id", "operation", "object_id", "volume_id", "parameters"}}};
}

ModelOperation parse_model_operation(const json& arguments)
{
    if (!arguments.is_object() || arguments.size() != 5)
        throw std::runtime_error("A model operation needs context_id, operation, object_id, volume_id and parameters.");
    for (const auto* key : {"context_id", "operation", "object_id", "volume_id"})
        if (!arguments.contains(key) || !arguments[key].is_string() || arguments[key].get_ref<const std::string&>().size() > 128)
            throw std::runtime_error("Invalid model operation identity.");
    ModelOperation result{tidy_context_id(arguments["context_id"].get<std::string>()), arguments["operation"], arguments["object_id"], arguments["volume_id"],
                          arguments.at("parameters")};
    for (const auto& entry : model_tool_catalog()) {
        if (entry["operation"] == result.operation) {
            validate(result.parameters, entry["parameters"], "parameters");
            return result;
        }
    }
    throw std::runtime_error("Unknown model operation. Use list_model_tools.");
}

ModelToolContext capture_model_tool_context(const Model&                    model,
                                            const std::vector<std::string>& selected,
                                            const std::vector<std::string>& colors,
                                            const MixedFilamentManager&     mixes,
                                            const std::string&              project_state,
                                            ContextParts*                   parts)
{
    SHA256_CTX hash;
    SHA256_Init(&hash);
    auto hash_text = [&](const std::string& text) {
        const auto size = text.size();
        SHA256_Update(&hash, &size, sizeof(size));
        SHA256_Update(&hash, text.data(), text.size());
    };
    // What the id is made of, piece by piece, for a caller that has to say which piece changed:
    // a value short enough to read is kept as it is, anything else as a digest.
    auto digest = [](const void* data, size_t size) {
        std::uint64_t value = 14695981039346656037ull;
        for (size_t i = 0; i < size; ++i)
            value = (value ^ static_cast<const unsigned char*>(data)[i]) * 1099511628211ull;
        std::ostringstream text;
        text << std::hex << value;
        return text.str();
    };
    auto part = [&](const std::string& name, const std::string& value) {
        if (parts)
            (*parts)[name] = value.size() <= 120 ? value : digest(value.data(), value.size());
    };
    json objects = json::array();
    for (const auto* object : model.objects) {
        const std::string o = "object " + id(object->id());
        json volumes = json::array(), instances = json::array();
        for (const auto& key : object->config.keys()) {
            hash_text(key);
            hash_text(object->config.get().opt_serialize(key));
            part(o + " setting " + key, object->config.get().opt_serialize(key));
        }
        hash_text(std::to_string(object->layer_height_profile.timestamp()));
        hash_text(std::to_string(static_cast<const ModelConfig&>(object->config).timestamp()));
        part(o + " layer height profile stamp", std::to_string(object->layer_height_profile.timestamp()));
        part(o + " settings stamp", std::to_string(static_cast<const ModelConfig&>(object->config).timestamp()));
        for (const auto& [range, config] : object->layer_config_ranges) {
            const std::string r = o + " range " + json::array({range.first, range.second}).dump();
            hash_text(json::array({range.first, range.second}).dump());
            hash_text(std::to_string(config.timestamp()));
            part(r + " stamp", std::to_string(config.timestamp()));
            for (const auto& key : config.keys()) {
                hash_text(key);
                hash_text(config.get().opt_serialize(key));
                part(r + " setting " + key, config.get().opt_serialize(key));
            }
        }
        std::ostringstream metadata;
        {
            cereal::BinaryOutputArchive archive(metadata);
            archive(object->printable, object->origin_translation, object->brim_points, object->cut_connectors, object->cut_id.id().id,
                    object->cut_id.check_sum(), object->cut_id.connectors_cnt(), object->sla_support_points, object->sla_points_status,
                    object->sla_drain_holes);
        }
        hash_text(metadata.str());
        part(o + " origin, brim points, cut and printable flag", digest(metadata.str().data(), metadata.str().size()));
        for (const auto* volume : object->volumes) {
            const std::string v = o + " volume " + id(volume->id());
            hash_text(std::to_string(static_cast<const ModelConfig&>(volume->config).timestamp()));
            part(v + " settings stamp", std::to_string(static_cast<const ModelConfig&>(volume->config).timestamp()));
            const auto& mesh = volume->mesh().its;
            SHA256_Update(&hash, mesh.vertices.data(), mesh.vertices.size() * sizeof(stl_vertex));
            SHA256_Update(&hash, mesh.indices.data(), mesh.indices.size() * sizeof(stl_triangle_vertex_indices));
            if (parts)
                part(v + " mesh", digest(mesh.vertices.data(), mesh.vertices.size() * sizeof(stl_vertex)) + " " +
                                      digest(mesh.indices.data(), mesh.indices.size() * sizeof(stl_triangle_vertex_indices)));
            for (const auto& key : volume->config.keys()) {
                hash_text(key);
                hash_text(volume->config.get().opt_serialize(key));
                part(v + " setting " + key, volume->config.get().opt_serialize(key));
            }
            const auto matrix = volume->get_matrix();
            SHA256_Update(&hash, matrix.data(), sizeof(double) * 16);
            part(v + " transform", digest(matrix.data(), sizeof(double) * 16));
            std::ostringstream part_metadata;
            {
                cereal::BinaryOutputArchive archive(part_metadata);
                archive(volume->text_configuration, volume->emboss_shape, volume->cut_info);
            }
            hash_text(part_metadata.str());
            hash_text(volume->material_id());
            hash_text(std::to_string(volume->supported_facets.timestamp()) + ":" + std::to_string(volume->seam_facets.timestamp()) + ":" +
                      std::to_string(volume->mmu_segmentation_facets.timestamp()) + ":" +
                      std::to_string(volume->fuzzy_skin_facets.timestamp()));
            part(v + " text, shape and cut data", digest(part_metadata.str().data(), part_metadata.str().size()));
            part(v + " material", volume->material_id());
            part(v + " paint stamps (support, seam, colour, fuzzy skin)",
                 std::to_string(volume->supported_facets.timestamp()) + ":" + std::to_string(volume->seam_facets.timestamp()) + ":" +
                     std::to_string(volume->mmu_segmentation_facets.timestamp()) + ":" +
                     std::to_string(volume->fuzzy_skin_facets.timestamp()));
            json item = {{"id", id(volume->id())},
                         {"name", volume->name},
                         {"type", int(volume->type())},
                         {"triangles", mesh.indices.size()},
                         {"filament_id", volume->extruder_id()},
                         {"painted", volume->is_mm_painted()},
                         {"editable_text", volume->text_configuration.has_value()}};
            if (volume->text_configuration)
                item["text"] = volume->text_configuration->text;
            volumes.push_back(std::move(item));
        }
        for (const auto* inst : object->instances) {
            const auto matrix = inst->get_matrix();
            SHA256_Update(&hash, matrix.data(), sizeof(double) * 16);
            part(o + " instance " + id(inst->id()) + " transform", digest(matrix.data(), sizeof(double) * 16));
            instances.push_back({{"id", id(inst->id())}, {"position_mm", vec(inst->get_offset())}, {"printable", inst->printable}});
        }
        const auto box = object->bounding_box_exact();
        objects.push_back({{"id", id(object->id())},
                           {"name", object->name},
                           {"bounds_min_mm", vec(box.min)},
                           {"bounds_max_mm", vec(box.max)},
                           {"size_mm", vec(box.size())},
                           {"volumes", volumes},
                           {"instances", instances}});
        // Objects whose layers differ from the rest of the plate block a prime tower.
        if (!object->layer_height_profile.empty())
            objects.back()["variable_layer_height"] = true;
        part(o + " name, bounds and parts list", objects.back().dump());
    }
    json filament_data = json::array();
    for (size_t i = 0; i < colors.size(); ++i)
        filament_data.push_back({{"id", i + 1}, {"color", colors[i]}, {"kind", "physical"}});
    auto mix_copy = mixes;
    hash_text(mix_copy.serialize_custom_entries());
    part("mixing recipes", mix_copy.serialize_custom_entries());
    for (size_t filament = colors.size() + 1; filament <= mixes.total_filaments(colors.size()); ++filament) {
        const auto* mix = mixes.mixed_filament_from_id(unsigned(filament), colors.size());
        if (mix)
            filament_data.push_back({{"id", filament},
                                     {"color", mix->display_color},
                                     {"kind", "mixed"},
                                     {"component_a", mix->component_a},
                                     {"component_b", mix->component_b},
                                     {"mix_b_percent", mix->mix_b_percent},
                                     {"component_ids", mix->gradient_component_ids},
                                     {"component_percentages", mix->gradient_component_weights},
                                     {"pattern", mix->manual_pattern},
                                     {"gradient", mix->gradient_enabled}});
    }
    ModelToolContext result;
    result.data = {{"objects", objects},
                   {"selected_object_ids", selected},
                   {"filaments", filament_data},
                   {"coordinates", "World millimetres. Top=+Z, front=-Y, right=+X. Model edits require a reviewed proposal."}};
    hash_text(result.data.dump());
    hash_text(project_state);
    if (parts) {
        part("selected objects", json(selected).dump());
        part("filaments", filament_data.dump());
        // The application's own state is a JSON object when it has several pieces to name.
        const auto state = json::parse(project_state, nullptr, false);
        if (!state.is_object())
            part("application state", project_state);
        else
            for (const auto& [key, value] : state.items()) {
                if (key != "edited_presets" || !value.is_array()) {
                    part("application " + key, value.is_string() ? value.get<std::string>() : value.dump());
                    continue;
                }
                for (const auto& preset : value)
                    if (preset.is_object() && preset.contains("values") && preset["values"].is_object())
                        for (const auto& [setting, text] : preset["values"].items())
                            part("edited preset " + preset.value("name", "") + " setting " + setting,
                                 text.is_string() ? text.get<std::string>() : text.dump());
            }
    }
    unsigned char sum[SHA256_DIGEST_LENGTH];
    SHA256_Final(sum, &hash);
    std::ostringstream encoded;
    for (unsigned char c : sum)
        encoded << std::hex << std::setw(2) << std::setfill('0') << unsigned(c);
    result.id                 = encoded.str().substr(0, CONTEXT_ID_LENGTH);
    result.data["context_id"] = result.id;
    return result;
}

namespace {
void validate_filament(int filament, const std::vector<std::string>& colors, const MixedFilamentManager& mixes)
{
    if (filament < 1)
        throw std::runtime_error("Choose a filament from get_model_context.");
    if (size_t(filament) <= colors.size())
        return;
    if (!mixes.mixed_filament_from_id(unsigned(filament), colors.size()))
        throw std::runtime_error("That mixed filament is unavailable. Read get_model_context again.");
}
void assign_filament(ModelObject& object, const std::string& volume_id, int filament)
{
    auto& config = volume_id.empty() ? object.config : find_volume(object, volume_id).config;
    config.set_key_value("extruder", new ConfigOptionInt(filament));
}

// Ray-cast against actual geometry instead of placing text on an empty portion
// of a bounding box. A planar footprint is required for this automatic mode.
Vec3d surface_point(const TriangleMesh& body, const Vec3d& point, const Vec3d& normal)
{
    const auto  box       = body.bounding_box();
    const Vec3d origin    = point + normal * (box.size().norm() + 10.);
    const Vec3d direction = -normal;
    double      nearest   = std::numeric_limits<double>::max();
    Vec3d       hit = Vec3d::Zero(), hit_normal = Vec3d::Zero();
    for (const auto& triangle : body.its.indices) {
        const Vec3d  a   = body.its.vertices[triangle[0]].cast<double>();
        const Vec3d  e1  = body.its.vertices[triangle[1]].cast<double>() - a;
        const Vec3d  e2  = body.its.vertices[triangle[2]].cast<double>() - a;
        const Vec3d  h   = direction.cross(e2);
        const double det = e1.dot(h);
        if (std::abs(det) < 1e-10)
            continue;
        const Vec3d  s = origin - a;
        const double u = s.dot(h) / det;
        if (u < -1e-6 || u > 1. + 1e-6)
            continue;
        const Vec3d  q = s.cross(e1);
        const double v = direction.dot(q) / det;
        if (v < -1e-6 || u + v > 1. + 1e-6)
            continue;
        const double t = e2.dot(q) / det;
        if (t >= 0 && t < nearest) {
            nearest    = t;
            hit        = origin + t * direction;
            hit_normal = e1.cross(e2).normalized();
        }
    }
    if (nearest == std::numeric_limits<double>::max() || hit_normal.dot(normal) < 0.999)
        throw std::runtime_error(
            "Text needs a flat surface here. Choose another face/offset or use the native text editor for surface projection.");
    return hit;
}

ModelVolume& add_text(ModelObject& object, const ModelOperation& operation, const std::string& resources)
{
    const auto&       p    = operation.parameters;
    const std::string text = p.at("text");
    if (text.empty() || text.size() > 256 || text.find('\0') != std::string::npos)
        throw std::runtime_error("Use 1 to 256 UTF-8 bytes of text.");
    auto&        inst = instance(object, p);
    ModelVolume* old  = nullptr;
    if (operation.operation == "edit_text") {
        old = &find_volume(object, operation.volume_id);
        if (!old->text_configuration)
            throw std::runtime_error("The selected volume is not editable text.");
    }
    TriangleMesh body;
    for (const auto* volume : object.volumes) {
        if (!volume->is_model_part() || volume == old || volume->text_configuration)
            continue;
        auto mesh = volume->mesh();
        mesh.transform(inst.get_matrix() * volume->get_matrix(), true);
        body.merge(mesh);
    }
    if (body.empty())
        throw std::runtime_error("Select an object with a solid surface to add text.");
    const std::string         filename = p.value("bold", true) ? "HarmonyOS_Sans_SC_Bold.ttf" : "HarmonyOS_Sans_SC_Regular.ttf";
    Emboss::FontFileWithCache font(Emboss::create_font_file((resources + "/fonts/" + filename).c_str()));
    if (!font.font_file)
        throw std::runtime_error("The bundled text font could not be loaded.");
    TextConfiguration tc;
    tc.text                  = text;
    tc.style.name            = "Snorca Sans";
    tc.style.type            = EmbossStyle::Type::file_path;
    tc.style.path            = resources + "/fonts/" + filename;
    tc.style.prop            = FontProp{};
    tc.style.prop.face_name  = "HarmonyOS Sans SC";
    tc.style.prop.family     = "swiss";
    tc.style.prop.style      = "normal";
    tc.style.prop.weight     = p.value("bold", true) ? "bold" : "normal";
    tc.style.prop.per_glyph  = false;
    tc.style.prop.size_in_mm = p.at("height_mm").get<float>();
    EmbossShape shape;
    shape.scale            = Emboss::get_text_shape_scale(tc.style.prop, *font.font_file);
    shape.projection.depth = p.at("depth_mm");
    shape.shapes_with_ids  = Emboss::text2vshapes(font, boost::nowide::widen(text), tc.style.prop);
    shape.final_shape      = Emboss::text2shapes(font, text.c_str(), tc.style.prop);
    Emboss::ProjectTransform projection(std::make_unique<Emboss::ProjectZ>(shape.projection.depth / shape.scale),
                                        Transform3d(Eigen::Scaling(shape.scale)));
    TriangleMesh             mesh(Emboss::polygons2model(shape.final_shape.expolygons, projection));
    if (mesh.empty())
        throw std::runtime_error("The text produced no geometry. Check the characters and font.");
    const auto  text_box = mesh.bounding_box();
    const auto  normal   = face_normal(p.at("face"));
    Transform3d frame    = Emboss::create_transformation_onto_surface(body.bounding_box().center(), normal);
    frame.rotate(Eigen::AngleAxisd(p.value("rotation_degrees", 0.) * PI / 180., Vec3d::UnitZ()));
    Vec3d point = frame.translation();
    if (p.contains("offset_mm"))
        point += frame.linear().col(0) * p["offset_mm"][0].get<double>() + frame.linear().col(1) * p["offset_mm"][1].get<double>();
    point = surface_point(body, point, normal);
    for (double x : {-0.5, 0.5})
        for (double y : {-0.5, 0.5}) {
            const auto corner = point + frame.linear().col(0) * (x * text_box.size().x()) +
                                frame.linear().col(1) * (y * text_box.size().y());
            if (std::abs((surface_point(body, corner, normal) - point).dot(normal)) > 0.05)
                throw std::runtime_error("The text extends beyond this flat surface. Reduce its height or use the text editor.");
        }
    const bool engraved = p.value("mode", "raised") == "engraved";
    frame.translation() = point;
    frame.translate(Vec3d(-text_box.center().x(), -text_box.center().y(), engraved ? -shape.projection.depth + 0.05 : -0.05));
    ModelVolume* volume = old;
    if (volume)
        replace_mesh(*volume, std::move(mesh));
    else
        volume = object.add_volume(std::move(mesh), engraved ? ModelVolumeType::NEGATIVE_VOLUME : ModelVolumeType::MODEL_PART, false);
    volume->set_type(engraved ? ModelVolumeType::NEGATIVE_VOLUME : ModelVolumeType::MODEL_PART);
    volume->name = text;
    volume->set_transformation(inst.get_matrix().inverse() * frame);
    volume->text_configuration = std::move(tc);
    volume->emboss_shape       = std::move(shape);
    object.sort_volumes(true);
    object.invalidate_bounding_box();
    return *volume;
}
} // namespace

size_t solid_triangles(const ModelObject& object)
{
    size_t triangles = 0;
    for (const auto* volume : object.volumes)
        if (volume->is_model_part() || volume->type() == ModelVolumeType::NEGATIVE_VOLUME)
            triangles += volume->mesh().facets_count();
    return triangles;
}

size_t edit_triangle_limit(const std::string& operation)
{
    return operation == "simplify" ? MAX_SIMPLIFY_TRIANGLES :
           operation == "boolean" ? MAX_BOOLEAN_TRIANGLES :
           operation == "cut" ? MAX_CUT_TRIANGLES :
           operation == "add_text" || operation == "edit_text" ? MAX_TEXT_TRIANGLES :
                                                                 0;
}

bool MeshWork::same(const MeshWork& rhs) const
{
    if (cut || rhs.cut)
        return cut && rhs.cut && cut->same(*rhs.cut);
    return operation == rhs.operation && mesh == rhs.mesh && other == rhs.other && mode == rhs.mode &&
           reduction_percent == rhs.reduction_percent && other_to_mesh.isApprox(rhs.other_to_mesh);
}

std::optional<MeshWork> mesh_work(const Model& model, const ModelOperation& operation)
{
    const auto& action = operation.operation;
    if (action != "simplify" && action != "boolean" && action != "cut")
        return std::nullopt;
    const auto& p      = operation.parameters;
    const auto& object = find_object(model, operation.object_id);
    MeshWork work;
    work.operation = action;
    if (action == "cut") {
        check_triangles(action, solid_triangles(object), "this object's solid parts have");
        const auto& inst = instance(object, p);
        const Vec3d normal = vector_value(p, "normal");
        if (normal.norm() < 1e-6)
            throw std::runtime_error("The cut normal cannot be zero.");
        // The native cut gizmo places its plane relative to the instance's offset.
        const Transform3d plane = Emboss::create_transformation_onto_surface(vector_value(p, "position_mm") - inst.get_offset(), normal.normalized());
        const int index = int(std::find(object.instances.begin(), object.instances.end(), &inst) - object.instances.begin());
        ModelObjectCutAttributes flags;
        if (p.at("keep") != "lower")
            flags = flags | ModelObjectCutAttribute::KeepUpper;
        if (p.at("keep") != "upper")
            flags = flags | ModelObjectCutAttribute::KeepLower;
        work.cut = std::make_shared<const Cut::PlaneInput>(Cut::plane_input(object, index, plane, flags));
        return work;
    }
    const auto& volume = find_volume(object, operation.volume_id);
    work.mesh      = volume.mesh_ptr();
    if (action == "simplify") {
        work.reduction_percent = p.at("reduction_percent").get<double>();
        check_triangles(action, work.mesh->facets_count(), "this part has");
        return work;
    }
    const auto& other = find_volume(object, p.at("other_volume_id"));
    if (&volume == &other)
        throw std::runtime_error("Choose two different parts for a boolean operation.");
    if (!volume.is_model_part())
        throw std::runtime_error("Choose a solid model part as the boolean result target.");
    work.other         = other.mesh_ptr();
    work.other_to_mesh = volume.get_matrix().inverse() * other.get_matrix();
    work.mode          = p.at("mode").get<std::string>();
    check_triangles(action, work.mesh->facets_count() + work.other->facets_count(), "these two parts have");
    return work;
}

size_t WorkedMesh::triangles() const
{
    if (!cut)
        return mesh->facets_count();
    size_t total = 0;
    for (const auto& part : cut->parts)
        for (const auto* half : {&part.upper, &part.lower})
            if (half->mesh)
                total += half->mesh->facets_count();
    return total;
}

WorkedMesh work_mesh(const MeshWork& work, const std::function<void()>& throw_on_cancel)
{
    if (work.cut) {
        WorkedMesh worked;
        worked.from = work;
        worked.cut  = std::make_shared<const Cut::PlaneResult>(Cut::prepare_plane(*work.cut, throw_on_cancel));
        return worked;
    }
    TriangleMesh result;
    if (work.operation == "simplify") {
        auto       mesh   = work.mesh->its;
        const auto target = uint32_t(std::max(4., mesh.indices.size() * (1. - work.reduction_percent / 100.)));
        its_quadric_edge_collapse(mesh, target, nullptr, throw_on_cancel);
        result = TriangleMesh(std::move(mesh));
    } else {
        auto b = *work.other;
        b.transform(work.other_to_mesh, true);
        result = *work.mesh;
        if (throw_on_cancel)
            throw_on_cancel();
        if (work.mode == "union")
            MeshBoolean::cgal::plus(result, b);
        else if (work.mode == "difference")
            MeshBoolean::cgal::minus(result, b);
        else
            MeshBoolean::cgal::intersect(result, b);
    }
    if (result.empty())
        throw std::runtime_error("This operation produced empty geometry.");
    if (throw_on_cancel)
        throw_on_cancel();
    WorkedMesh worked;
    worked.from = work;
    worked.hull = std::make_shared<const TriangleMesh>(result.convex_hull_3d());
    worked.mesh = std::make_shared<const TriangleMesh>(std::move(result));
    return worked;
}

PreparedModelEdit prepare_model_edit(const Model&                    original,
                                     const MixedFilamentManager&     mixes,
                                     const std::vector<std::string>& colors,
                                     const ModelOperation&           operation,
                                     const std::string&              resources,
                                     const std::optional<Vec3d>&     new_object_plate_center,
                                     const DynamicPrintConfig*       object_settings,
                                     const FeatureReport*            features,
                                     const WorkedMesh*               worked,
                                     bool                            print_guidance)
{
    // The same strict validation applies to model proposals and offline callers.
    parse_model_operation({{"context_id", operation.context_id},
                           {"operation", operation.operation},
                           {"object_id", operation.object_id},
                           {"volume_id", operation.volume_id},
                           {"parameters", operation.parameters}});
    PreparedModelEdit edit;
    edit.model         = original;
    edit.mixes         = mixes;
    edit.result        = {{"operation", operation.operation}};
    const auto& p      = operation.parameters;
    const auto& action = operation.operation;
    if (action == "open_editor" || action == "native_action" || action == "match_color")
        throw std::runtime_error("This operation requires the native application adapter.");
    if (action == "create_mix") {
        const auto ids     = p.at("components").get<std::vector<unsigned int>>();
        const auto weights = p.at("percentages").get<std::vector<int>>();
        if (ids.size() != weights.size() || std::set<unsigned int>(ids.begin(), ids.end()).size() != ids.size() ||
            *std::max_element(ids.begin(), ids.end()) > colors.size() || std::accumulate(weights.begin(), weights.end(), 0) != 100)
            throw std::runtime_error("Choose distinct physical filaments and percentages totalling 100.");
        if (mixes.total_filaments(colors.size()) >= MAXIMUM_FILAMENT_NUMBER)
            throw std::runtime_error("The filament limit has been reached.");
        if (std::any_of(weights.begin(), weights.end(), [](int weight) { return weight == 0; }))
            throw std::runtime_error("Omit zero-percent components from the recipe.");
        const int pair_percent = int(std::lround(100. * weights[1] / (weights[0] + weights[1])));
        edit.mixes.add_custom_filament(ids[0], ids[1], pair_percent, colors);
        if (edit.mixes.mixed_filaments().size() <= mixes.mixed_filaments().size())
            throw std::runtime_error("The mixed filament could not be created.");
        auto& mix = edit.mixes.mixed_filaments().back();
        if (ids.size() > 2 || p.value("gradient", false))
            mix.gradient_component_ids = MixedFilamentManager::encode_gradient_component_ids(ids);
        for (size_t i = 0; !mix.gradient_component_ids.empty() && i < weights.size(); ++i) {
            if (i)
                mix.gradient_component_weights += "/";
            mix.gradient_component_weights += std::to_string(weights[i]);
        }
        const auto distribution = p.value("distribution", ids.size() > 2 ? "layer_cycle" : "simple");
        if (ids.size() > 2 && distribution == "simple")
            throw std::runtime_error("Use layer_cycle for recipes with three or more components.");
        mix.distribution_mode = distribution == "simple" ? MixedFilament::Simple : MixedFilament::LayerCycle;
        mix.manual_pattern    = p.value("pattern", "");
        if (!mix.manual_pattern.empty()) {
            const auto normalized = MixedFilamentManager::normalize_manual_pattern(mix.manual_pattern);
            if (normalized.empty())
                throw std::runtime_error("The mixing pattern is invalid.");
            mix.manual_pattern = normalized;
            const auto pattern = mixed_filament_manual_pattern_from_string(normalized, ids[0], ids[1], 99);
            if (!pattern)
                throw std::runtime_error("The mixing pattern contains unavailable filaments.");
            for (const auto& group : pattern->groups)
                for (const auto& ref : group)
                    if (std::find(ids.begin(), ids.end(), ref.id) == ids.end())
                        throw std::runtime_error("The pattern must use only the recipe's components.");
            auto pattern_row = mix;
            pattern_row.gradient_component_ids.clear();
            pattern_row.gradient_component_weights.clear();
            const auto actual = mixed_filament_definition_from_legacy_row(pattern_row, colors.size());
            for (size_t i = 0; i < ids.size(); ++i) {
                const auto component = std::find_if(actual.recipe.blend.components.begin(), actual.recipe.blend.components.end(),
                                                    [&](const auto& item) { return item.filament.id == ids[i]; });
                if (component == actual.recipe.blend.components.end() || std::abs(component->percent - weights[i]) > 1)
                    throw std::runtime_error("The pattern proportions do not match the recipe percentages.");
            }
            if (p.value("gradient", false))
                throw std::runtime_error("Choose either a manual pattern or a gradient.");
        }
        mix.gradient_enabled = p.value("gradient", false);
        mix.gradient_start   = p.value("gradient_start_percent", 80.f) / 100.f;
        mix.gradient_end     = p.value("gradient_end_percent", 20.f) / 100.f;
        if (mix.gradient_enabled && std::abs(mix.gradient_end - mix.gradient_start) < MixedFilament::k_min_gradient_difference)
            throw std::runtime_error("Gradient endpoints must differ by at least five percentage points.");
        mix.ui_mode                = mix.gradient_enabled ? 3 : mix.manual_pattern.empty() ? 0 : 1;
        mix.custom                 = true;
        const int filament         = int(edit.mixes.total_filaments(colors.size()));
        edit.result["filament_id"] = filament;
        edit.mixes_changed         = true;
        if (!operation.object_id.empty()) {
            assign_filament(find_object(edit.model, operation.object_id), operation.volume_id, filament);
            edit.model_changed = true;
        }
        return edit;
    }
    if (action == "add_primitive") {
        if (operation.object_id.empty() && p.value("type", "part") != "part")
            throw std::runtime_error("Add negative volumes and modifiers to an existing solid object.");
        const Vec3d       size   = vector_value(p, "size_mm");
        const std::string shape  = p.at("shape");
        TriangleMesh      mesh   = shape == "sphere"   ? make_sphere(0.5) :
                                   shape == "cylinder" ? make_cylinder(0.5, 1.) :
                                   shape == "cone"     ? make_cone(0.5, 1.) :
                                   shape == "torus"    ? make_torus(0.35, 0.15) :
                                   shape == "wedge"    ? make_prism(1, 1, 1) :
                                                         make_cube(1, 1, 1);
        const auto        bounds = mesh.bounding_box();
        mesh.translate(-bounds.center().cast<float>());
        mesh.scale((size.cwiseQuotient(bounds.size())).cast<float>());
        ModelObject* object = operation.object_id.empty() ? edit.model.add_object() : &find_object(edit.model, operation.object_id);
        if (operation.object_id.empty()) {
            object->name = p.value("name", shape);
            object->add_instance();
        }
        auto& inst             = instance(*object, p);
        Vec3d default_position = Vec3d::Zero();
        if (!p.contains("position_mm")) {
            if (operation.object_id.empty()) {
                if (!new_object_plate_center || !new_object_plate_center->allFinite())
                    throw std::runtime_error("Select a build plate before creating an object without an explicit position.");
                default_position = *new_object_plate_center + Vec3d(0., 0., size.z() / 2.);
            } else
                // The whole object's bounds can span several copies on different plates.
                default_position = object->instance_bounding_box(inst).center();
        }
        const auto position = vector_value(p, "position_mm", default_position);
        auto*      volume   = object->add_volume(std::move(mesh), volume_type(p.value("type", "part")), false);
        volume->name        = p.value("name", shape);
        volume->set_transformation(inst.get_matrix().inverse() * Transform3d(Eigen::Translation3d(position)));
        object->sort_volumes(true);
        object->invalidate_bounding_box();
        edit.model_changed       = true;
        edit.result["object_id"] = id(object->id());
        edit.result["volume_id"] = id(volume->id());
        return edit;
    }
    auto& object             = find_object(edit.model, operation.object_id);
    edit.result["object_id"] = operation.object_id;
    if (action == "add_text" || action == "edit_text")
        check_triangles(action, solid_triangles(object), "this object's solid parts have");
    if (action == "add_text" || action == "edit_text") {
        edit.result["volume_id"] = id(add_text(object, operation, resources).id());
    } else if (action == "transform") {
        auto&        inst   = instance(object, p);
        ModelVolume* part   = operation.volume_id.empty() ? nullptr : &find_volume(object, operation.volume_id);
        const auto   world  = part ? Transform3d(inst.get_matrix() * part->get_matrix()) : inst.get_matrix();
        const auto   bounds = part ? part->mesh().transformed_bounding_box(world) : object.instance_bounding_box(inst);
        Vec3d        value  = vector_value(p, "value");
        const auto   mode   = p.at("mode").get<std::string>();
        Transform3d  delta  = Transform3d::Identity();
        if (mode == "move")
            delta.translate(value);
        else {
            delta.translate(bounds.center());
            if (mode == "rotate") {
                for (int axis = 0; axis < 3; ++axis)
                    delta.rotate(Eigen::AngleAxisd(value[axis] * PI / 180., Vec3d::Unit(axis)));
            } else {
                if (mode == "mirror") {
                    for (int axis = 0; axis < 3; ++axis)
                        if (value[axis] != 1. && value[axis] != -1.)
                            throw std::runtime_error("Mirror values must be 1 or -1 per axis.");
                } else {
                    if ((value.array() <= 0.).any())
                        throw std::runtime_error("Scale and size must be positive.");
                    if (mode == "size")
                        value = value.cwiseQuotient(bounds.size());
                    if ((value.array() > 1000.).any() || (value.array() < 0.001).any())
                        throw std::runtime_error("Scale is outside the supported range.");
                }
                delta.scale(value);
            }
            delta.translate(-bounds.center());
        }
        if (part)
            part->set_transformation(inst.get_matrix().inverse() * delta * world);
        else
            inst.set_transformation(Geometry::Transformation(delta * world));
        object.invalidate_bounding_box();
        if (p.value("drop_to_bed", false))
            object.ensure_on_bed();
    } else if (action == "drop_to_bed")
        object.ensure_on_bed();
    else if (action == "reset_layer_heights") {
        if (object.layer_height_profile.empty())
            throw std::runtime_error("This object has no variable layer height.");
        object.layer_height_profile.clear();
        edit.result["variable_layer_height"] = false;
    } else if (action == "rename") {
        if (p.at("name").get<std::string>().empty())
            throw std::runtime_error("The name cannot be empty.");
        if (operation.volume_id.empty())
            object.name = p.at("name");
        else
            find_volume(object, operation.volume_id).name = p.at("name");
    } else if (action == "duplicate") {
        for (int i = 1; i <= p.at("count").get<int>(); ++i) {
            auto* copy = edit.model.add_object(object);
            for (auto* inst : copy->instances)
                inst->set_offset(inst->get_offset() + double(i) * vector_value(p, "offset_mm"));
            copy->invalidate_bounding_box();
        }
    } else if (action == "delete") {
        if (operation.volume_id.empty())
            edit.model.delete_object(&object);
        else {
            auto* volume = &find_volume(object, operation.volume_id);
            if (object.volumes.size() == 1 ||
                (volume->is_model_part() &&
                 std::count_if(object.volumes.begin(), object.volumes.end(), [](const auto* v) { return v->is_model_part(); }) == 1))
                throw std::runtime_error("Delete the whole object to remove its last solid part.");
            object.delete_volume(size_t(std::find(object.volumes.begin(), object.volumes.end(), volume) - object.volumes.begin()));
        }
    } else if (action == "set_part_type") {
        auto&      volume = find_volume(object, operation.volume_id);
        const auto type   = volume_type(p.at("type"));
        if (volume.is_model_part() && type != ModelVolumeType::MODEL_PART &&
            std::count_if(object.volumes.begin(), object.volumes.end(), [](const auto* v) { return v->is_model_part(); }) == 1)
            throw std::runtime_error("An object needs at least one solid model part.");
        volume.set_type(type);
        object.sort_volumes(true);
        object.invalidate_bounding_box();
    } else if (action == "assign_filament") {
        const int filament = p.at("filament_id");
        validate_filament(filament, colors, mixes);
        assign_filament(object, operation.volume_id, filament);
    } else if (action == "paint_surface") {
        auto&      volume  = find_volume(object, operation.volume_id);
        auto&      inst    = instance(object, p);
        const auto channel = p.at("channel").get<std::string>();
        const auto state   = p.at("state").get<std::string>();
        int        paint   = state == "erase" ? 0 : state == "block" ? 2 : 1;
        if (channel == "color" && paint) {
            paint = p.value("filament_id", 0);
            validate_filament(paint, colors, mixes);
        }
        if (channel == "fuzzy_skin" && state == "block")
            throw std::runtime_error("Fuzzy skin supports paint or erase.");
        auto&            annotation = channel == "color"   ? volume.mmu_segmentation_facets :
                                      channel == "support" ? volume.supported_facets :
                                      channel == "seam"    ? volume.seam_facets :
                                                             volume.fuzzy_skin_facets;
        TriangleSelector selector(volume.mesh());
        selector.deserialize(annotation.get_data());
        const Transform3d world     = inst.get_matrix() * volume.get_matrix();
        const auto        face      = p.at("face").get<std::string>();
        const auto        normal    = face == "all" ? Vec3d::Zero().eval() : face_normal(face);
        const double      dot_limit = std::cos(p.value("angle_degrees", 10.) * PI / 180.);
        const Vec3d       lower     = vector_value(p, "box_min_mm", Vec3d::Constant(-10000));
        const Vec3d       upper     = vector_value(p, "box_max_mm", Vec3d::Constant(10000));
        if ((lower.array() > upper.array()).any())
            throw std::runtime_error("The painting box has inverted bounds.");
        size_t      count = 0;
        const auto& mesh  = volume.mesh().its;
        for (size_t i = 0; i < mesh.indices.size(); ++i) {
            const auto  tri    = mesh.indices[i];
            const Vec3d a      = world * mesh.vertices[tri[0]].cast<double>();
            const Vec3d b      = world * mesh.vertices[tri[1]].cast<double>();
            const Vec3d c      = world * mesh.vertices[tri[2]].cast<double>();
            const Vec3d center = (a + b + c) / 3.;
            if ((center.array() < lower.array()).any() || (center.array() > upper.array()).any())
                continue;
            Vec3d n = (b - a).cross(c - a).normalized();
            if (world.linear().determinant() < 0)
                n = -n;
            if (face != "all" && n.dot(normal) < dot_limit)
                continue;
            selector.set_facet(int(i), EnforcerBlockerType(paint));
            ++count;
        }
        if (count == 0)
            throw std::runtime_error("No facets match this surface selection.");
        annotation.set(selector);
        edit.result["painted_facets"] = count;
    } else if (action == "add_feature_modifier" || action == "set_modifier_settings") {
        if (!object_settings)
            throw std::runtime_error("This operation requires the native application adapter.");
        ModelVolume* volume = nullptr;
        // How far a new modifier cuts through solid material in one band; unknown for an existing one.
        double cut = -1.;
        // A support blocker is placed like a modifier but carries no settings.
        const bool blocker = action == "add_feature_modifier" && p.value("type", "modifier") == "support_blocker";
        if (blocker ? p.contains("settings") && !p.at("settings").empty() : !p.contains("settings"))
            throw std::runtime_error(blocker ? "A support blocker takes no settings." : "A modifier needs settings.");
        if (action == "add_feature_modifier") {
            if (!features || features->object_id != operation.object_id)
                throw std::runtime_error("Read get_model_features for this object first.");
            const auto inst = std::find_if(object.instances.begin(), object.instances.end(),
                                           [&](const ModelInstance* item) { return id(item->id()) == features->instance_id; });
            if (inst == object.instances.end() ||
                feature_geometry_key(object, size_t(inst - object.instances.begin()), *object_settings) != features->geometry_key)
                throw std::runtime_error("The object changed since get_model_features. Read it again.");
            // One feature, several by id, or every feature of one or more kinds: one volume for the group.
            if (int(p.contains("feature_id")) + int(p.contains("feature_ids")) + int(p.contains("feature_kind")) +
                    int(p.contains("feature_kinds")) != 1)
                throw std::runtime_error("Give exactly one of feature_id, feature_ids, feature_kind and feature_kinds.");
            std::vector<const ModelFeature*> wrapped;
            if (p.contains("feature_kind") || p.contains("feature_kinds")) {
                const auto kinds = p.contains("feature_kinds") ? p.at("feature_kinds").get<std::vector<std::string>>() :
                                                                 std::vector<std::string>{p.at("feature_kind").get<std::string>()};
                for (const auto& item : features->features)
                    if (std::find(kinds.begin(), kinds.end(), item.kind) != kinds.end())
                        wrapped.push_back(&item);
                if (wrapped.empty())
                    throw std::runtime_error(kinds.size() == 1 ? "This object has no feature of that kind." :
                                                                 "This object has no feature of those kinds.");
            } else {
                const auto ids = p.contains("feature_ids") ? p.at("feature_ids").get<std::vector<std::string>>() :
                                                             std::vector<std::string>{p.at("feature_id").get<std::string>()};
                for (const auto& wanted : ids) {
                    const auto feature = std::find_if(features->features.begin(), features->features.end(),
                                                      [&](const ModelFeature& item) { return item.id == wanted; });
                    if (feature == features->features.end())
                        throw std::runtime_error("Unknown feature " + wanted + ". Read get_model_features again.");
                    if (std::find(wrapped.begin(), wrapped.end(), &*feature) == wrapped.end())
                        wrapped.push_back(&*feature);
                }
            }
            const bool   follow = p.at("shape") == "mesh";
            const double margin = p.value("margin_mm", 1.);
            TriangleMesh mesh;
            // The area a blocker keeps supports from holding up, seen from above; 0 for a cavity.
            double       held_up = 0.;
            if (blocker)
                // A blocker covers everything the supports would hold up at its features, so that none
                // is left at its edge; with nothing to hold up there, a cavity, it is the air inside.
                mesh = TriangleMesh(support_blocker_mesh(*features, wrapped, follow, margin, &held_up));
            else {
                // The modifiers already on the object, in world coordinates: the new one falls in with their cuts.
                std::vector<indexed_triangle_set> others;
                for (const auto* other : object.volumes)
                    if (other->type() == ModelVolumeType::PARAMETER_MODIFIER) {
                        TriangleMesh world = other->mesh();
                        world.transform((*inst)->get_matrix() * other->get_matrix(), true);
                        others.push_back(std::move(world.its));
                    }
                auto shape = fitted_feature_modifier(*features, wrapped, follow, margin, others);
                cut        = shape.cut_mm;
                mesh       = TriangleMesh(std::move(shape.mesh));
            }
            // Centre the mesh on its own origin, as add_primitive does, so the
            // modifier rotates and scales about itself in the object list. On
            // whole millimetres, which keeps the fitted outline's points exact.
            const Vec3d middle = mesh.bounding_box().center();
            const Vec3d center(std::round(middle.x()), std::round(middle.y()), std::round(middle.z()));
            mesh.translate(-center.cast<float>());
            volume = object.add_volume(std::move(mesh), blocker ? ModelVolumeType::SUPPORT_BLOCKER : ModelVolumeType::PARAMETER_MODIFIER, false);
            // Named after its feature, or after the kind and how many it covers.
            const bool  one_kind = std::all_of(wrapped.begin(), wrapped.end(), [&](const ModelFeature* item) { return item->kind == wrapped.front()->kind; });
            std::string label    = wrapped.size() == 1 ? wrapped.front()->id :
                                                         (one_kind ? wrapped.front()->kind : std::string("features")) + " x" + std::to_string(wrapped.size());
            volume->name         = p.value("name", label);
            edit.result["features"] = wrapped.size();
            volume->set_transformation((*inst)->get_matrix().inverse() * Transform3d(Eigen::Translation3d(center)));
            edit.result["volume_id"] = id(volume->id());
            edit.result["type"]      = blocker ? "support_blocker" : "modifier";
            if (held_up > 0.)
                edit.result["unsupported_underside_mm2"] = std::round(held_up * 10.) / 10.;
            edit.result["size_mm"]   = vec(volume->mesh().transformed_bounding_box((*inst)->get_matrix() * volume->get_matrix()).size());
        } else {
            volume = &find_volume(object, operation.volume_id);
            if (volume->type() != ModelVolumeType::PARAMETER_MODIFIER)
                throw std::runtime_error("Choose a modifier volume.");
        }
        if (!blocker) {
            auto candidate = prepare_modifier_settings(*object_settings, volume->config.get(), p.at("settings"), print_guidance);
            if (print_guidance && p.at("settings").contains("wipe_on_loops") && candidate.has("wipe_on_loops") &&
                candidate.opt_bool("wipe_on_loops") &&
                !(volume->config.get().has("wipe_on_loops") && volume->config.get().opt_bool("wipe_on_loops")) &&
                object_settings->has("printable_height"))
                check_loop_wipe(object, object_settings->opt_float("printable_height"));
            volume->config.assign_config(std::move(candidate));
            json applied = json::object(), split = json::array();
            for (const auto& key : volume->config.keys()) {
                applied[key] = setting_value(volume->config.get(), key);
                if (splits_walls(key))
                    split.push_back(key);
            }
            edit.result["settings"] = applied;
            if (cut >= 0.)
                edit.result["cut_through_solid_mm"] = cut;
            // Regions that differ in these get walls of their own.
            if (!split.empty() && cut != 0.)
                edit.result["walls_split"] = {{"settings", split},
                                              {"note", cut > 0. ?
                                                           "These settings decide how walls are built, and this modifier cuts through solid "
                                                           "material. The slicer gives each side of the cut walls of its own: an extra wall "
                                                           "inside the part and a line on its surface where the cut comes out. Keep them here "
                                                           "only if the difference is worth that; otherwise set them on the object." :
                                                           "These settings decide how walls are built. Where this modifier cuts through solid "
                                                           "material the slicer gives each side walls of its own: an extra wall inside the part "
                                                           "and a line on its surface."}};
        }
        object.sort_volumes(true);
        object.invalidate_bounding_box();
    } else if (action == "split_parts") {
        auto& volume = find_volume(object, operation.volume_id);
        if (!volume.mesh().is_splittable())
            throw std::runtime_error("This part has no disconnected components.");
        edit.result["parts"] = volume.split(unsigned(std::max(size_t(1), colors.size())));
        object.invalidate_bounding_box();
    } else if (action == "simplify" || action == "boolean") {
        // The copy shares its meshes with the model, so work done beforehand names the same ones.
        const auto work = *mesh_work(edit.model, operation);
        if (worked && !worked->from.same(work))
            throw std::runtime_error("The parts changed while this operation was being worked out. Read get_model_context again and "
                                     "repeat it.");
        const auto done = worked ? *worked : work_mesh(work);
        replace_mesh(find_volume(object, operation.volume_id), done.mesh, done.hull);
        if (action == "boolean") {
            auto& other = find_volume(object, p.at("other_volume_id"));
            object.delete_volume(size_t(std::find(object.volumes.begin(), object.volumes.end(), &other) - object.volumes.begin()));
        }
    } else if (action == "cut") {
        const auto work = *mesh_work(edit.model, operation);
        if (worked && (!worked->cut || !worked->from.same(work)))
            throw std::runtime_error("The parts changed while this operation was being worked out. Read get_model_context again and "
                                     "repeat it.");
        const auto& input = *work.cut;
        Cut cutter(&object, input.instance, input.plane, input.attributes);
        const auto& cut_objects = cutter.perform_with_plane(worked ? worked->cut.get() : nullptr);
        if (cut_objects.empty())
            throw std::runtime_error("The cut produced no geometry.");
        for (const auto* cut : cut_objects)
            edit.model.add_object(*cut);
        edit.model.delete_object(&object);
    } else
        throw std::runtime_error("This model operation is not implemented.");
    edit.model_changed = true;
    return edit;
}

LivePreview::LivePreview(PreviewCheckpoint before, std::string state_id) : m_before(std::move(before)), m_state_id(std::move(state_id)) {}

void LivePreview::verify(const std::string& state_id) const
{
    if (!current(state_id))
        throw std::runtime_error("The project was edited outside this preview. Undo those later edits before applying or dismissing the "
                                 "preview, so they are not overwritten.");
}

void LivePreview::record(const std::string& state_id)
{
    if (!m_pending)
        throw std::runtime_error("Start a new preview before making more changes.");
    m_state_id = state_id;
    ++m_steps;
}

void LivePreview::accept(const std::string& state_id)
{
    verify(state_id);
    if (!m_pending || m_steps == 0)
        throw std::runtime_error("There are no pending preview changes to apply.");
    m_pending = false;
}

const PreviewCheckpoint& LivePreview::before(const std::string& state_id) const
{
    verify(state_id);
    return m_before;
}

json changed_context_parts(const ContextParts& before, const ContextParts& after)
{
    json changes = json::array();
    for (const auto& [name, value] : before) {
        const auto now = after.find(name);
        if (now == after.end())
            changes.push_back({{"piece", name}, {"before", value}, {"after", nullptr}});
        else if (now->second != value)
            changes.push_back({{"piece", name}, {"before", value}, {"after", now->second}});
    }
    for (const auto& [name, value] : after)
        if (before.count(name) == 0)
            changes.push_back({{"piece", name}, {"before", nullptr}, {"after", value}});
    return changes;
}

void HeldContexts::sync(const std::string& state_id)
{
    if (state_id != m_state_id)
        m_ids.clear();
    m_state_id = state_id;
}

void HeldContexts::issue(const std::string& context_id, const std::string& state_id)
{
    sync(state_id);
    m_ids.insert(context_id);
}

void HeldContexts::clear()
{
    m_ids.clear();
    m_state_id.clear();
}

} // namespace Slic3r::AIPrintAssistant
