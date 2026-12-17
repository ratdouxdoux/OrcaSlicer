#pragma once

#include "BoundingBox.hpp"
#include "ExPolygon.hpp"
#include "PrintConfig.hpp"
#include "TriangleMesh.hpp"
#include <cstdint>
#include <functional>
#include <nlohmann/json.hpp>

namespace Slic3r {
class ModelObject;

namespace AIPrintAssistant {

// Values from the object's effective configuration that the detectors share
// with the slicer, so a feature means what the slicer will do with it.
struct FeatureParams
{
    double layer_height       = 0.2;
    double first_layer_height = 0.2;
    double line_width         = 0.42; // outer wall
    double nozzle_diameter    = 0.4;
    double support_angle      = 30.;  // degrees from horizontal
    double support_width      = 0.42; // default extrusion width used to filter overhangs
    bool   tree_support       = true;
    bool   remove_small_overhangs = true;
    double ear_max_angle      = 125.; // brim_ears_max_angle
    double ear_detection      = 1.;   // brim_ears_detection_length
    int    shell_layers       = 6;    // top + bottom
};
FeatureParams feature_params(const DynamicPrintConfig& config);
// A compact set of dimensions for designing a part. min_wall_mm is a three-line design
// target, independent of how many wall loops are requested by the process.
nlohmann::json design_profile(const DynamicPrintConfig& config, double printable_height);

// A feature's outline between two heights.
struct FeatureSlab
{
    double     z_lo = 0., z_hi = 0.; // world mm
    ExPolygons shape;                // world XY, scaled
};

struct ModelFeature
{
    std::string              kind, id;
    BoundingBoxf3            box; // world mm
    nlohmann::json           measures = nlohmann::json::object();
    ExPolygons               footprint; // world XY, scaled: the whole feature seen from above
    std::vector<FeatureSlab> slabs;     // the outline band by band, bottom up; empty when the footprint is enough
    double                   significance = 0.; // orders features of one kind, largest first
};

struct FeatureReport
{
    std::string               object_id, instance_id, object_name;
    std::uint64_t             geometry_key = 0;
    FeatureParams             params;
    std::vector<ModelFeature> features;
    // The object's solid layer by layer, as the slicer plans the layers: what a
    // modifier is fitted to. World XY, scaled.
    std::vector<FeatureSlab>  solid;
    // Triangles in the solid parts.
    size_t triangles = 0;
    // Milliseconds each stage of the detection took, in order.
    std::vector<std::pair<std::string, double>> phase_ms;
};

// Detects geometric features of one instance of an object in world coordinates,
// before slicing. Model parts are united and negative volumes subtracted, as the
// slicer does; modifiers and support volumes are ignored.
FeatureReport detect_model_features(const ModelObject&           object,
                                    size_t                       instance,
                                    const DynamicPrintConfig&    config,
                                    const std::function<void()>& throw_on_cancel = {});
// Changes whenever detection could give a different result: geometry, where a
// part stands in the world or a configuration value the detectors use.
std::uint64_t  feature_geometry_key(const ModelObject& object, size_t instance, const DynamicPrintConfig& config);
// Compact report for the assistant: at most `limit` features of each kind, the largest first,
// and at most MAX_LISTED_FEATURES in all. When the kinds asked for hold more, each kind lists
// fewer, and the report says so in listed_per_kind.
inline constexpr size_t MAX_LISTED_FEATURES = 96;
// The most triangles in an object's solid parts that features are read from.
// Five million take about a quarter of a minute on a desktop of 2024, in the background.
inline constexpr size_t MAX_FEATURE_TRIANGLES = 5000000;

// What the fixed rules make of a report, the same on every run: the assistant reads it as advice in the
// report, and the application's own checks read it here.
struct FeatureAdvice
{
    struct Reason
    {
        std::string feature; // its id
        std::string reason;  // overhang_steeper_than_deg, bridge_longer_than_mm or starts_in_mid_air
    };
    bool supports_needed = false;
    // The object's name says it tests what the printer can do, which it shows only without supports.
    bool                     test_piece = false;
    std::vector<Reason>      because;  // every reason supports are needed, however many the report lists
    std::vector<std::string> cavities; // enclosed cavities, largest first: supports in them cannot be taken out
    nlohmann::json           json;     // the advice as get_model_features gives it
};
FeatureAdvice feature_advice(const FeatureReport& report);
// Design feedback uses the report's print-oriented XYZ frame in mm. It does not re-centre the part.
// The most significant example of each kind comes first. At most 12 examples in all.
nlohmann::json design_feature_feedback(const FeatureReport& report, size_t limit = 6);
nlohmann::json                  feature_report_json(const FeatureReport&            report,
                                                    const std::vector<std::string>& kinds          = {},
                                                    size_t                          limit          = 8,
                                                    bool                            print_guidance = true);
const std::vector<std::string>& feature_kinds();
// A mesh around a feature in world mm, grown by margin in every direction: its
// bounding box, or a stack of short prisms that follows the feature's outline
// band by band, so a slope gets a slab along it rather than the block around it.
// Each prism is closed; they touch but never overlap, so every slicing mode
// reads them alike.
indexed_triangle_set feature_modifier_mesh(const ModelFeature& feature, bool follow, double margin);
// One mesh around several features, for a modifier that covers a group: their
// outlines are united band by band, so features that touch or overlap still
// give prisms that never overlap.
indexed_triangle_set feature_modifier_mesh(const std::vector<const ModelFeature*>& features, bool follow, double margin);

// A modifier for settings, fitted to the solid it holds. The plain mesh above ends
// wherever the grown outline happens to fall, which leaves strips of material a
// fraction of a line wide between its faces and the model's surface or another
// modifier: regions the slicer can neither print nor always survive. Here every
// band holds whole pieces of the cross-section where it can, and where it must cut
// through material the cut keeps two line widths from the surface and falls on an
// existing modifier's cut when one is that near. Outside the material its faces
// stay clear of every surface. Bands are whole groups of the planned layers, the
// same for every modifier of the object.
// The undersides the supports would hold up at these features, layer by layer: each area of a
// layer that reaches past the layer below by more than support_threshold_angle allows, when it
// lies under one of the features or touches such an area in the layer above or below. This is
// how the supports themselves group overhangs, so it is what has to be covered for none to
// touch the surface: a blocker over part of it leaves supports at its edge.
std::vector<FeatureSlab> supported_undersides(const FeatureReport& report, const std::vector<const ModelFeature*>& features);
// The mesh of a support blocker for these features, in world mm: the features, the overhang
// features that adjoin them and the undersides above for all of these, grown by margin and
// at least 1 mm. held_up_mm2 gets the area of those undersides seen from above. A box
// (follow false) and features over which nothing needs holding up give the plain
// feature_modifier_mesh.
indexed_triangle_set support_blocker_mesh(const FeatureReport&                    report,
                                          const std::vector<const ModelFeature*>& features,
                                          bool                                    follow,
                                          double                                  margin,
                                          double*                                 held_up_mm2 = nullptr);

struct ModifierShape
{
    indexed_triangle_set mesh;
    // The longest line along which it cuts solid material in one band, in mm; 0
    // when it holds whole separate pieces only, so no wall is split.
    double cut_mm = 0.;
};
// other_modifiers: the meshes of the object's modifiers so far, in world mm. With
// follow false the mesh is the plain bounding box and only cut_mm is worked out.
ModifierShape fitted_feature_modifier(const FeatureReport&                      report,
                                      const std::vector<const ModelFeature*>&   features,
                                      bool                                      follow,
                                      double                                    margin,
                                      const std::vector<indexed_triangle_set>& other_modifiers = {});
// Whether an object's name says it tests what the printer can do: the same answer
// for the same name on every run.
bool looks_like_test_piece(const std::string& name);

} // namespace AIPrintAssistant
} // namespace Slic3r
