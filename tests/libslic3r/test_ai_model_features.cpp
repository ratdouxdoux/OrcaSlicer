#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include "libslic3r/AIModelFeatures.hpp"
#include "libslic3r/AIModelTools.hpp"
#include "libslic3r/AIPrintRisks.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MeshBoolean.hpp"
#include <tuple>
#include "libslic3r/Print.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <set>

using namespace Slic3r;
namespace AI = Slic3r::AIPrintAssistant;
using json   = nlohmann::json;
using Catch::Matchers::WithinAbs;

namespace {
DynamicPrintConfig settings(double line_width = 0.45)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(line_width, false));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    config.set_key_value("initial_layer_print_height", new ConfigOptionFloat(0.2));
    config.set_key_value("top_shell_layers", new ConfigOptionInt(3));
    config.set_key_value("bottom_shell_layers", new ConfigOptionInt(3));
    return config;
}

TriangleMesh box(double x, double y, double z, const Vec3d& at = Vec3d::Zero())
{
    auto mesh = make_cube(x, y, z);
    mesh.translate(at.cast<float>());
    return mesh;
}

struct Fixture
{
    Model        model;
    ModelObject* object = model.add_object();

    ModelVolume& add(TriangleMesh mesh, ModelVolumeType type = ModelVolumeType::MODEL_PART)
    {
        return *object->add_volume(std::move(mesh), type, false);
    }
    AI::FeatureReport detect(const DynamicPrintConfig& config = settings())
    {
        if (object->instances.empty())
            object->add_instance();
        object->invalidate_bounding_box();
        return AI::detect_model_features(*object, 0, config);
    }
};

std::vector<const AI::ModelFeature*> of(const AI::FeatureReport& report, const std::string& kind)
{
    std::vector<const AI::ModelFeature*> result;
    for (const auto& feature : report.features)
        if (feature.kind == kind)
            result.push_back(&feature);
    return result;
}
// The pointers would outlive a temporary report.
std::vector<const AI::ModelFeature*> of(AI::FeatureReport&&, const std::string&) = delete;

TriangleMesh tilted(TriangleMesh mesh, double degrees)
{
    mesh.transform(Transform3d(Eigen::AngleAxisd(degrees * PI / 180., Vec3d::UnitY())));
    return mesh;
}

ExPolygons slice_at(const indexed_triangle_set& its, double z, MeshSlicingParams::SlicingMode mode = MeshSlicingParams::SlicingMode::Regular)
{
    MeshSlicingParamsEx params;
    params.mode = mode;
    return slice_mesh_ex(its, {float(z)}, params).front();
}

bool covers(const indexed_triangle_set& its, double x, double y, double z)
{
    const auto slice = slice_at(its, z);
    return std::any_of(slice.begin(), slice.end(), [&](const ExPolygon& shape) { return shape.contains(Point::new_scale(x, y)); });
}

double area_mm2(const ExPolygons& shapes)
{
    double area = 0.;
    for (const auto& shape : shapes)
        area += shape.area();
    return area * SCALING_FACTOR * SCALING_FACTOR;
}

ExPolygon rect(double x0, double y0, double x1, double y1)
{
    return ExPolygon(Polygon{Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1)});
}

// A report of 0.2 mm layers whose solid is given by height, for modifier shapes
// that are checked to the hundredth of a millimetre.
AI::FeatureReport layered(double height, const std::function<ExPolygons(double)>& solid_at)
{
    AI::FeatureReport report;
    report.params.line_width = 0.45;
    const int count          = int(std::lround(height / 0.2));
    for (int i = 0; i < count; ++i)
        report.solid.push_back({i * 0.2, (i + 1) * 0.2, solid_at((i + 0.5) * 0.2)});
    return report;
}

AI::ModelFeature region(const ExPolygons& shape, double z0, double z1)
{
    AI::ModelFeature feature;
    feature.kind      = "thin_wall";
    feature.id        = "thin_wall-1";
    feature.footprint = shape;
    feature.slabs     = {{z0, z1, shape}};
    const auto box    = get_extents(shape);
    feature.box       = BoundingBoxf3(Vec3d(unscale<double>(box.min.x()), unscale<double>(box.min.y()), z0),
                                      Vec3d(unscale<double>(box.max.x()), unscale<double>(box.max.y()), z1));
    return feature;
}

bool same_area(const ExPolygons& a, const ExPolygons& b) { return diff_ex(a, b).empty() && diff_ex(b, a).empty(); }
} // namespace

TEST_CASE("Assistant design profile resolves the wall material, nozzle and effective widths", "[AIPrintAssistant][fast]")
{
    auto config = settings();
    config.set_key_value("filament_type", new ConfigOptionStrings({"PLA", "PETG"}));
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4, 0.6}));
    config.set_key_value("wall_filament", new ConfigOptionInt(1));
    config.set_key_value("extruder", new ConfigOptionInt(0));
    config.set_key_value("line_width", new ConfigOptionFloatOrPercent(110., true));
    config.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(0., false));
    config.set_key_value("inner_wall_line_width", new ConfigOptionFloatOrPercent(120., true));
    config.set_key_value("support_threshold_angle", new ConfigOptionInt(42));
    const auto plate = AI::design_profile(config, 280.);
    CHECK(plate.at("material") == "PLA");
    CHECK(plate.at("printable_height_mm") == 280.);
    CHECK(plate.at("support_threshold_angle_deg_from_horizontal") == 42.);
    CHECK_THAT(plate.at("outer_wall_line_width_mm").get<double>(), WithinAbs(0.44, 1e-6));
    CHECK_THAT(plate.at("min_wall_mm").get<double>(), WithinAbs(1.44, 1e-6));

    config.set_key_value("extruder", new ConfigOptionInt(2));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.3));
    const auto part = AI::design_profile(config, 280.);
    CHECK(part.at("material") == "PETG");
    CHECK(part.at("wall_filament") == 2);
    CHECK_THAT(part.at("nozzle_diameter_mm").get<double>(), WithinAbs(0.6, 1e-6));
    CHECK_THAT(part.at("layer_height_mm").get<double>(), WithinAbs(0.3, 1e-6));
    CHECK_THAT(part.at("outer_wall_line_width_mm").get<double>(), WithinAbs(0.66, 1e-6));
    CHECK_THAT(part.at("inner_wall_line_width_mm").get<double>(), WithinAbs(0.72, 1e-6));
    CHECK_THAT(part.at("min_wall_mm").get<double>(), WithinAbs(2.16, 1e-6));
    config.set_key_value("extruder", new ConfigOptionInt(3));
    CHECK(AI::design_profile(config, 280.).at("material").is_null());
}

TEST_CASE("Switching print guidance changes advice without losing measurements", "[AIPrintAssistant][guidance][fast]")
{
    Fixture f;
    f.add(box(20, 20, 20));
    const auto report = f.detect();
    auto       guided = AI::feature_report_json(report);
    REQUIRE(guided.contains("advice"));
    const auto plain = AI::feature_report_json(report, {}, 8, false);
    REQUIRE_FALSE(plain.contains("advice"));
    CHECK(AI::feature_report_json(report) == guided);
    guided.erase("advice");
    CHECK(plain == guided);
}

TEST_CASE("Assistant features of a plain cube", "[AIPrintAssistant][fast]")
{
    Fixture f;
    f.add(box(20, 20, 20));
    const auto report = f.detect();
    CHECK(AI::design_feature_feedback(report).at("issues").empty());
    for (const auto* kind : {"overhang", "bridge", "floating", "thin_wall", "fine_detail", "small_section", "thin_plate", "vertical_hole",
                             "cavity", "narrow_gap", "curved_surface", "shallow_slope", "horizontal_hole"}) {
        INFO(kind);
        CHECK(of(report, kind).empty());
    }
    const auto tops = of(report, "flat_top");
    REQUIRE(tops.size() == 1);
    CHECK_THAT(tops[0]->measures["area_mm2"].get<double>(), WithinAbs(400., 0.1));
    CHECK_THAT(tops[0]->measures["z_mm"].get<double>(), WithinAbs(20., 0.01));
    const auto edges = of(report, "sharp_edge");
    REQUIRE(edges.size() == 4);
    for (const auto* edge : edges)
        CHECK(edge->measures["convex"] == true);
    const auto bed = of(report, "bed_contact");
    REQUIRE(bed.size() == 1);
    CHECK_THAT(bed[0]->measures["area_mm2"].get<double>(), WithinAbs(400., 1.));
    CHECK_THAT(bed[0]->measures["height_to_base"].get<double>(), WithinAbs(1., 0.01));
    CHECK(bed[0]->measures["sharp_corners"] == 4);
}

TEST_CASE("Assistant design feedback prioritizes different problems and bounds repeated details", "[AIPrintAssistant][fast]")
{
    AI::FeatureReport report;
    auto add = [&](const std::string& kind, json measures) {
        AI::ModelFeature f;
        f.kind     = kind;
        f.id       = kind + "-" + std::to_string(report.features.size() + 1);
        f.box      = BoundingBoxf3(Vec3d(-4., 7., 8.), Vec3d(9., 7.5, 12.));
        f.measures = std::move(measures);
        report.features.push_back(std::move(f));
    };
    for (size_t i = 0; i < 15; ++i)
        add("thin_wall", {{"narrower_than_mm", 0.9}});
    add("bridge", {{"span_mm", 10.}});
    add("bridge", {{"span_mm", 14.}});
    add("overhang", {{"needs_support", true}, {"support_exemption", "small_overhang"}});
    add("overhang", {{"needs_support", true}, {"angle_from_vertical_deg", {70., 80.}}});
    const auto feedback = AI::design_feature_feedback(report, 3);
    CHECK(feedback.at("coordinates") == "print_xyz_mm");
    CHECK(feedback.at("counts").at("thin_wall") == 15);
    CHECK(feedback.at("counts").at("bridge") == 1);
    CHECK(feedback.at("counts").at("overhang") == 1);
    CHECK(feedback.at("omitted") == 14);
    const auto& issues = feedback.at("issues");
    REQUIRE(issues.size() == 3);
    CHECK(issues.at(0).at("kind") == "thin_wall");
    CHECK(issues.at(0).at("box_min_mm") == json({-4., 7., 8.}));
    CHECK(issues.at(0).at("size_mm") == json({13., 0.5, 4.}));
    CHECK(issues.at(0).at("narrower_than_mm") == 0.9);
    CHECK(issues.at(1).at("span_mm") == 14.);
    CHECK(issues.at(1).at("span_limit_mm") == 10.);
    CHECK(issues.at(2).at("min_angle_deg_from_horizontal") == 10.);
    CHECK(issues.at(2).at("support_threshold_angle_deg_from_horizontal") == report.params.support_angle);
    CHECK(AI::design_feature_feedback(report, 0).at("omitted") == 17);
    CHECK(AI::design_feature_feedback(report, 999).at("issues").size() == 12);
}

TEST_CASE("Assistant grades overhangs and finds bridges and floating areas", "[AIPrintAssistant][fast]")
{
    SECTION("A T-shape overhangs on both sides")
    {
        Fixture f;
        auto    shape = box(10, 10, 10, {10, 0, 0});
        MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
        f.add(std::move(shape));
        const auto report    = f.detect();
        const auto overhangs = of(report, "overhang");
        REQUIRE(overhangs.size() == 2);
        for (const auto* overhang : overhangs) {
            CHECK_THAT(overhang->measures["area_mm2"].get<double>(), WithinAbs(100., 0.5));
            CHECK(overhang->measures["needs_support"] == true);
            CHECK(overhang->measures["overhang_speed_setting"] == "overhang_4_4_speed");
            CHECK(overhang->measures["bridged_percent"] == 0.);
        }
        CHECK(of(report, "bridge").empty());
    }
    SECTION("A slab between two pillars is a bridge")
    {
        Fixture f;
        f.add(box(5, 10, 10));
        f.add(box(5, 10, 10, {15, 0, 0}));
        f.add(box(20, 10, 2, {0, 0, 10}));
        const auto report  = f.detect();
        const auto bridges = of(report, "bridge");
        REQUIRE(bridges.size() == 1);
        CHECK_THAT(bridges[0]->box.min.z(), WithinAbs(10., 0.21));
        CHECK_THAT(bridges[0]->measures["span_mm"].get<double>(), WithinAbs(10., 1.));
        const double direction = std::fmod(bridges[0]->measures["direction_deg"].get<double>() + 360., 180.);
        CHECK((direction < 1. || direction > 179.));
        REQUIRE(of(report, "overhang").size() == 1);
        CHECK(of(report, "overhang")[0]->measures["bridged_percent"].get<double>() > 80.);
    }
    SECTION("A part that starts in mid-air floats")
    {
        Fixture f;
        f.add(box(5, 5, 10));
        f.add(box(5, 5, 5, {20, 0, 5}));
        const auto report   = f.detect();
        const auto floating = of(report, "floating");
        REQUIRE(floating.size() == 1);
        CHECK_THAT(floating[0]->box.min.z(), WithinAbs(5., 0.21));
        CHECK_THAT(floating[0]->box.min.x(), WithinAbs(20., 0.01));
        const auto feedback = AI::design_feature_feedback(report, 1);
        REQUIRE(feedback.at("issues").size() == 1);
        CHECK(feedback.at("issues").at(0).at("kind") == "floating");
        CHECK_THAT(feedback.at("issues").at(0).at("box_min_mm").at(0).get<double>(), WithinAbs(20., 0.01));
    }
}

TEST_CASE("Assistant advises on supports and brim by fixed rules", "[AIPrintAssistant][fast]")
{
    auto advice  = [](Fixture& f) { return AI::feature_report_json(f.detect())["advice"]; };
    auto reasons = [](const json& list) {
        std::set<std::string> found;
        for (const auto& item : list)
            found.insert(item["reason"].get<std::string>());
        return found;
    };
    SECTION("A plain cube needs neither supports nor a brim")
    {
        Fixture f;
        f.add(box(20, 20, 20));
        const auto a = advice(f);
        CHECK(a["supports"]["needed"] == false);
        CHECK(a["supports"]["because"].empty());
        CHECK_FALSE(a["supports"].contains("block_inside"));
        CHECK(a["brim"]["decision"] == "leave");
        CHECK(a["brim"]["because"].empty());
    }
    SECTION("A level overhang needs supports, whichever kinds the report lists")
    {
        Fixture f;
        auto    shape = box(10, 10, 10, {10, 0, 0});
        MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
        f.add(std::move(shape));
        const auto a = AI::feature_report_json(f.detect(), {"flat_top"}, 1)["advice"];
        CHECK(a["supports"]["needed"] == true);
        REQUIRE(a["supports"]["because"].size() == 2);
        CHECK(reasons(a["supports"]["because"]) == std::set<std::string>{"overhang_steeper_than_deg"});
        CHECK(a["supports"]["because"][0]["feature"] == "overhang-1");
        CHECK(a["supports"]["because"][0]["value"].get<double>() > 85.);
        CHECK(a["supports"]["because"][0]["limit"] == 60.);
        // Both undersides are large enough for support marks to matter.
        REQUIRE(a["supports"]["touches"].size() == 2);
        CHECK(a["supports"]["touches"][0]["feature"] == "overhang-1");
        CHECK_THAT(a["supports"]["touches"][0]["area_mm2"].get<double>(), WithinAbs(100., 0.5));
        // Each says where on the object it is, so the user can be asked about that one by name:
        // one under each arm of the T, 10 mm above its base.
        std::set<std::string> sides;
        for (const auto& touch : a["supports"]["touches"]) {
            sides.insert(touch["side"].get<std::string>());
            CHECK_THAT(touch["height_mm"][0].get<double>(), WithinAbs(10., 0.21));
            CHECK(touch["height_mm"][1].get<double>() <= 12.);
            // A level underside prints in the air without support: keeping it clean means turning the object.
            CHECK(touch["keep_clean"] == "turn_the_object");
        }
        CHECK(sides == std::set<std::string>{"left", "right"});
    }
    SECTION("An overhang the slicer leaves out as too small is no reason for supports")
    {
        // Tree supports drop a lip that lies within two and a half default line widths of the wall.
        auto tree = settings();
        tree.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stTreeAuto));
        tree.set_key_value("line_width", new ConfigOptionFloatOrPercent(0.42, false));
        Fixture f;
        auto    shape = box(20, 20, 10);
        MeshBoolean::cgal::plus(shape, box(1, 2, 1, {20, 9, 8}));
        f.add(std::move(shape));
        const auto report = f.detect(tree);
        REQUIRE_FALSE(of(report, "overhang").empty());
        const auto a = AI::feature_report_json(report)["advice"];
        CHECK(a["supports"]["needed"] == false);
        CHECK(a["supports"]["because"].empty());
        CHECK(a["supports"]["small_overhangs_not_counted"].get<int>() >= 1);
        // The same lip made 6 mm deep is a cantilever, which the slicer does support.
        Fixture g;
        auto    longer = box(20, 20, 10);
        MeshBoolean::cgal::plus(longer, box(6, 2, 1, {20, 9, 8}));
        g.add(std::move(longer));
        const auto b = AI::feature_report_json(g.detect(tree))["advice"];
        CHECK(b["supports"]["needed"] == true);
        CHECK_FALSE(b["supports"].contains("small_overhangs_not_counted"));
    }
    SECTION("A ledge that rests on the layer below is no reason for supports")
    {
        // A block whose foot stands back along one side, as a chamfer drawn in steps does. The slicer
        // supports only what reaches further beyond the layer below than that layer's height over the
        // tangent of the threshold angle plus one degree: a third of a millimetre at 0.2 mm layers and
        // 30 degrees, 0.28 mm at 0.08 mm layers and 15 degrees.
        auto fine = settings();
        fine.set_key_value("layer_height", new ConfigOptionFloat(0.08));
        fine.set_key_value("support_threshold_angle", new ConfigOptionInt(15));
        auto advice = [](double reach, double z, const DynamicPrintConfig& config) {
            Fixture f;
            auto    shape = box(20, 20, 10, {0, 0, z});
            MeshBoolean::cgal::plus(shape, box(20 - reach, 20, z + 1, {reach, 0, 0}));
            f.add(std::move(shape));
            // Isolate the layer margin. The small-overhang filter can independently suppress the wider lip.
            auto unfiltered = config;
            unfiltered.set_key_value("support_remove_small_overhang", new ConfigOptionBool(false));
            const auto report = f.detect(unfiltered);
            REQUIRE_FALSE(of(report, "overhang").empty());
            return AI::feature_report_json(report)["advice"];
        };
        // Where two layers meet, at the height a layer is cut at, and anywhere else.
        for (const auto& [config, wide, heights] : {std::tuple{settings(), 1., std::vector<double>{0.4, 0.5, 0.47}},
                                                    std::tuple{fine, 0.5, std::vector<double>{0.44, 0.4, 0.43}}})
            for (const double z : heights) {
                CAPTURE(z, wide);
                const auto resting = advice(0.2, z, config);
                CHECK(resting["supports"]["needed"] == false);
                CHECK(resting["supports"]["because"].empty());
                CHECK(resting["supports"]["narrow_ledges_not_counted"] == 1);
                // Further out than the margin, the same ledge is a cantilever and gets supports.
                const auto hanging = advice(wide, z, config);
                CHECK(hanging["supports"]["needed"] == true);
                CHECK_FALSE(hanging["supports"].contains("narrow_ledges_not_counted"));
            }
        // A chamfer all round the bottom drawn as two steps, 0.3 mm in up to 0.2 mm and 0.1 mm in up to
        // 0.4 mm: the wall hook of the live run, which the slicer printed without supports.
        for (const auto& config : {settings(), fine}) {
            Fixture f;
            auto    shape = box(20, 20, 10, {0, 0, 0.4});
            MeshBoolean::cgal::plus(shape, box(19.8, 19.8, 1, {0.1, 0.1, 0.2}));
            MeshBoolean::cgal::plus(shape, box(19.4, 19.4, 1.2, {0.3, 0.3, 0}));
            f.add(std::move(shape));
            const auto report = f.detect(config);
            CHECK(of(report, "overhang").size() == 2);
            const auto stepped = AI::feature_report_json(report)["advice"];
            CHECK(stepped["supports"]["needed"] == false);
            CHECK(stepped["supports"]["narrow_ledges_not_counted"] == 2);
        }
    }
    SECTION("A surface is placed by the third of the object it lies in")
    {
        // A post in the front left corner with one arm to the right at 20 mm and one to the back at
        // 38 mm. Seen from above, front is -Y and right is +X, wherever the object stands on the plate.
        Fixture f;
        auto    shape = box(10, 10, 40);
        MeshBoolean::cgal::plus(shape, box(15, 10, 2, {10, 0, 20}));
        MeshBoolean::cgal::plus(shape, box(10, 15, 2, {0, 10, 38}));
        shape.translate(Vec3f(100.f, 50.f, 0.f));
        f.add(std::move(shape));
        const auto                    a = AI::feature_report_json(f.detect())["advice"];
        std::map<std::string, double> starts;
        for (const auto& touch : a["supports"]["touches"])
            starts[touch["side"].get<std::string>()] = touch["height_mm"][0].get<double>();
        REQUIRE(starts.size() == 2);
        REQUIRE(starts.count("front right") == 1);
        REQUIRE(starts.count("back left") == 1);
        CHECK_THAT(starts["front right"], WithinAbs(20., 0.21));
        CHECK_THAT(starts["back left"], WithinAbs(38., 0.21));
    }
    SECTION("The support threshold decides which slopes count")
    {
        // The bottom face of a cube tilted by t degrees stands 90 - t from vertical.
        Fixture gentle, steep;
        gentle.add(tilted(box(20, 20, 20), 40.));
        steep.add(tilted(box(20, 20, 20), 20.));
        const auto report = gentle.detect();
        REQUIRE(of(report, "overhang").size() == 1);
        CHECK(AI::feature_report_json(report)["advice"]["supports"]["needed"] == false);
        const auto a = advice(steep);
        CHECK(a["supports"]["needed"] == true);
        CHECK_THAT(a["supports"]["because"][0]["value"].get<double>(), WithinAbs(70., 1.));
        // A sloping underside can print without supports and may sag: it is kept clean by blocking them.
        // On the bunny the assistant asked a second question about how after the user had chosen which.
        REQUIRE(a["supports"].contains("touches"));
        for (const auto& touch : a["supports"]["touches"])
            CHECK(touch["keep_clean"] == "block_supports");
    }
    SECTION("Bridges get supports past 10 mm")
    {
        for (const double span : {6., 30.}) {
            INFO(span);
            Fixture f;
            f.add(box(5, 10, 10));
            f.add(box(5, 10, 10, {5. + span, 0, 0}));
            f.add(box(10. + span, 10, 2, {0, 0, 10}));
            const auto report = f.detect();
            REQUIRE(of(report, "bridge").size() == 1);
            REQUIRE(of(report, "overhang").size() == 1);
            INFO(of(report, "bridge")[0]->measures.dump());
            INFO(of(report, "overhang")[0]->measures.dump());
            const auto a = AI::feature_report_json(report)["advice"];
            CHECK(a["supports"]["needed"] == (span > 10.));
            if (span > 10.) {
                CHECK(reasons(a["supports"]["because"]) == std::set<std::string>{"bridge_longer_than_mm"});
                CHECK_THAT(a["supports"]["because"][0]["value"].get<double>(), WithinAbs(span, 1.));
            }
        }
    }
    SECTION("A small overhang needs supports but is not worth a question")
    {
        Fixture f;
        auto    shape = box(10, 10, 10);
        MeshBoolean::cgal::plus(shape, box(4, 4, 2, {10, 3, 8}));
        f.add(std::move(shape));
        const auto a = advice(f);
        CHECK(a["supports"]["needed"] == true);
        CHECK_FALSE(a["supports"].contains("touches"));
    }
    SECTION("An area that starts in mid-air needs supports")
    {
        Fixture f;
        f.add(box(5, 5, 10));
        f.add(box(5, 5, 5, {20, 0, 5}));
        const auto a = advice(f);
        CHECK(a["supports"]["needed"] == true);
        CHECK(reasons(a["supports"]["because"]).count("starts_in_mid_air") == 1);
    }
    SECTION("What lies inside a cavity is no reason for supports, and the cavity is blocked when something else is")
    {
        Fixture f;
        f.add(box(20, 20, 20));
        auto sphere = make_sphere(4);
        sphere.translate(10, 10, 10);
        f.add(std::move(sphere), ModelVolumeType::NEGATIVE_VOLUME);
        auto a = advice(f);
        CHECK(a["supports"]["needed"] == false);
        CHECK_FALSE(a["supports"]["not_counted_inside_cavities"].empty());
        CHECK_FALSE(a["supports"].contains("block_inside"));
        // An arm outside the cube does need supports.
        f.add(box(10, 10, 2, {20, 5, 16}));
        a = advice(f);
        CHECK(a["supports"]["needed"] == true);
        CHECK(a["supports"]["block_inside"] == json({"cavity-1"}));
        CHECK(reasons(a["supports"]["because"]) == std::set<std::string>{"overhang_steeper_than_deg"});
        CHECK_FALSE(a["supports"]["not_counted_inside_cavities"].empty());
    }
    SECTION("A brim suits a tall narrow part and not parts that must stay separate")
    {
        Fixture tall;
        tall.add(box(5, 5, 60));
        auto a = advice(tall);
        CHECK(a["brim"]["decision"] == "add");
        CHECK(reasons(a["brim"]["because"]) == std::set<std::string>{"height_to_narrowest_base"});

        // 0.2 mm apart there is a narrow gap; 0.8 mm apart there is none, but a brim would still join the parts.
        for (const double gap : {0.2, 0.8, 5.}) {
            INFO(gap);
            Fixture f;
            f.add(box(10, 10, 5));
            f.add(box(10, 10, 5, {10. + gap, 0, 0}));
            a = advice(f);
            CHECK(a["brim"]["decision"] == (gap < 1. ? "avoid" : "leave"));
            CHECK(reasons(a["brim"]["because"]).count("first_layer_islands_closer_than_mm") == (gap < 1. ? 1u : 0u));
            CHECK(reasons(a["brim"]["because"]).count("narrow_gap_at_first_layer") == (gap < 0.45 ? 1u : 0u));
        }
        // Separate parts win over height.
        Fixture hinge;
        hinge.add(box(5, 5, 60));
        hinge.add(box(5, 5, 60, {5.5, 0, 0}));
        a = advice(hinge);
        CHECK(a["brim"]["decision"] == "avoid");
        CHECK(reasons(a["brim"]["because"]).count("height_to_narrowest_base") == 1);
    }
}

TEST_CASE("Assistant finds thin walls, fine detail, small sections and thin plates", "[AIPrintAssistant][fast]")
{
    SECTION("A 0.6 mm wall is thin for 0.45 mm lines but not for 0.25 mm lines")
    {
        Fixture f;
        f.add(box(20, 0.6, 5));
        const auto report = f.detect(settings(0.45));
        REQUIRE(of(report, "thin_wall").size() == 1);
        CHECK(of(report, "fine_detail").empty());
        const auto finer = f.detect(settings(0.25));
        CHECK(of(finer, "thin_wall").empty());
    }
    SECTION("A 0.3 mm wall is finer than a 0.45 mm line")
    {
        Fixture f;
        f.add(box(20, 0.3, 5));
        const auto report = f.detect();
        CHECK(of(report, "fine_detail").size() == 1);
    }
    SECTION("A pin on a base is a small section")
    {
        Fixture f;
        f.add(box(20, 20, 2));
        auto pin = make_cylinder(1.5, 10);
        pin.translate(10, 10, 2);
        f.add(std::move(pin));
        const auto report = f.detect();
        const auto small  = of(report, "small_section");
        REQUIRE(small.size() == 1);
        CHECK_THAT(small[0]->box.min.z(), WithinAbs(2., 0.21));
        CHECK_THAT(small[0]->box.max.z(), WithinAbs(12., 0.21));
        // small_perimeter_threshold is a radius: the pin's 9.4 mm outline needs 1.5, not 9.4.
        CHECK_THAT(small[0]->measures["longest_outline_mm"].get<double>(), WithinAbs(2. * PI * 1.5, 0.15));
        CHECK_THAT(small[0]->measures["threshold_to_cover_mm"].get<double>(), WithinAbs(1.5, 0.001));
        // What counts as a small section does not follow the setting. On the FDM test piece the assistant
        // set the threshold the report advised, and its next modifier was refused because the report had
        // become out of date by that very change.
        auto advised = settings();
        advised.set_deserialize_strict("small_perimeter_threshold", "1.5");
        CHECK(AI::feature_geometry_key(*f.object, 0, advised) == report.geometry_key);
        const auto again = AI::detect_model_features(*f.object, 0, advised);
        REQUIRE(of(again, "small_section").size() == 1);
        CHECK(of(again, "small_section")[0]->measures == small[0]->measures);
    }
    SECTION("A three-layer plate is thinner than six shell layers")
    {
        Fixture f;
        f.add(box(20, 20, 0.6));
        const auto report = f.detect();
        const auto plates = of(report, "thin_plate");
        REQUIRE(plates.size() == 1);
        CHECK_THAT(plates[0]->measures["thinnest_mm"].get<double>(), WithinAbs(0.6, 0.01));
    }
}

TEST_CASE("Assistant checks the roof of a sideways screw hole against actual tree supports", "[AIPrintAssistant][fast]")
{
    // One of the wall hook's two 4.5 mm holes through an 8 mm plate, 64 sides as in the design.
    Fixture f;
    auto plate = box(20, 8, 20);
    auto hole = make_cylinder(2.25, 14., 2. * PI / 64.);
    hole.rotate_x(float(PI / 2.));
    hole.translate(10, 11, 10);
    f.add(std::move(plate));
    f.add(std::move(hole), ModelVolumeType::NEGATIVE_VOLUME);
    f.object->add_instance()->set_offset({90, 90, 0});
    auto config = settings(0.42);
    config.set_key_value("enable_support", new ConfigOptionBool(true));
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stTreeAuto));
    config.set_key_value("layer_height", new ConfigOptionFloat(0.08));
    config.set_key_value("line_width", new ConfigOptionFloatOrPercent(0.42, false));
    config.set_key_value("max_bridge_length", new ConfigOptionFloat(0.));
    for (const auto& [angle, remove_small, expected] : {std::tuple{15, true, false}, {30, true, false}, {45, true, true}, {15, false, true}}) {
        CAPTURE(angle, remove_small);
        config.set_key_value("support_threshold_angle", new ConfigOptionInt(angle));
        config.set_key_value("support_remove_small_overhang", new ConfigOptionBool(remove_small));
        const auto report = f.detect(config);
        const auto advice = AI::feature_advice(report);
        INFO(advice.json.dump());
        CHECK(of(report, "horizontal_hole").size() == 1);
        const auto feedback = AI::design_feature_feedback(report);
        CHECK(feedback.at("supports_needed") == expected);
        CHECK(feedback.at("counts").at("horizontal_hole") == 1);
        if (advice.json.contains("design_notes")) {
            CHECK(advice.json.at("design_notes").at("round_horizontal_holes") == 1);
            CHECK(advice.json.at("design_notes").at("features") == json({"horizontal_hole-1"}));
            CHECK(advice.json.at("design_notes").at("suggestion").get<std::string>().find("teardrop") != std::string::npos);
        } else
            FAIL_CHECK("Expected a design note for the round hole");
        Print print;
        print.apply(f.model, config);
        print.validate();
        print.set_status_silent();
        print.process();
        bool supported = false;
        for (const auto* layer : print.objects().front()->support_layers())
            supported |= !layer->support_fills.empty();
        CHECK(supported == expected);
        CHECK(advice.supports_needed == supported);
        CHECK(advice.json.at("supports").at("needed") == supported);
        CHECK(advice.because.empty() == !supported);
        CHECK(AI::print_risks(&report, {}).empty() == !supported);
    }
}

TEST_CASE("Assistant uses the profile width and projection below a long lip", "[AIPrintAssistant][fast]")
{
    Fixture f;
    auto shape = box(20, 20, 10);
    MeshBoolean::cgal::plus(shape, box(1, 16, 1, {20, 2, 8}));
    f.add(std::move(shape));
    auto config = settings(0.32);
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stTreeAuto));
    config.set_key_value("line_width", new ConfigOptionFloatOrPercent(105., true));
    const auto report = f.detect(config);
    CHECK_THAT(report.params.support_width, WithinAbs(0.42, 0.001));
    CHECK_FALSE(AI::feature_advice(report).supports_needed);
    CHECK_FALSE(AI::feature_advice(report).json.contains("design_notes"));
    config.set_key_value("support_remove_small_overhang", new ConfigOptionBool(false));
    CHECK(AI::feature_geometry_key(*f.object, 0, config) != report.geometry_key);
    CHECK(AI::feature_advice(f.detect(config)).supports_needed);
    config.set_key_value("support_remove_small_overhang", new ConfigOptionBool(true));
    config.set_key_value("line_width", new ConfigOptionFloatOrPercent(0.32, false));
    CHECK(AI::feature_geometry_key(*f.object, 0, config) != report.geometry_key);
    CHECK(AI::feature_advice(f.detect(config)).supports_needed);
    config.set_key_value("line_width", new ConfigOptionFloatOrPercent(0.42, false));
    config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    CHECK(AI::feature_geometry_key(*f.object, 0, config) != report.geometry_key);
    CHECK(AI::feature_advice(f.detect(config)).supports_needed);
}

TEST_CASE("Assistant finds holes, cavities and narrow gaps", "[AIPrintAssistant][fast]")
{
    SECTION("A through hole and a blind hole")
    {
        Fixture f;
        auto    shape = box(20, 20, 20);
        auto    hole  = make_cylinder(3, 30);
        hole.translate(6, 10, -5);
        MeshBoolean::cgal::minus(shape, hole);
        auto blind = make_cylinder(2, 15);
        blind.translate(15, 10, 10);
        MeshBoolean::cgal::minus(shape, blind);
        f.add(std::move(shape));
        const auto report = f.detect();
        auto       holes  = of(report, "vertical_hole");
        REQUIRE(holes.size() == 2);
        std::sort(holes.begin(), holes.end(), [](auto* a, auto* b) { return a->box.min.x() < b->box.min.x(); });
        CHECK_THAT(holes[0]->measures["diameter_mm"].get<double>(), WithinAbs(6., 0.1));
        CHECK(holes[0]->measures["open_at_bottom"] == true);
        CHECK(holes[0]->measures["open_at_top"] == true);
        CHECK_THAT(holes[1]->measures["diameter_mm"].get<double>(), WithinAbs(4., 0.1));
        CHECK(holes[1]->measures["open_at_bottom"] == false);
        CHECK(holes[1]->measures["open_at_top"] == true);
    }
    SECTION("A negative sphere inside a cube is a cavity")
    {
        Fixture f;
        f.add(box(20, 20, 20));
        auto sphere = make_sphere(4);
        sphere.translate(10, 10, 10);
        f.add(std::move(sphere), ModelVolumeType::NEGATIVE_VOLUME);
        const auto report = f.detect();
        REQUIRE(of(report, "cavity").size() == 1);
        CHECK(of(report, "vertical_hole").empty());
        // The cavity's ceiling is a printed surface inside the part.
        CHECK_FALSE(of(report, "overhang").empty());
    }
    SECTION("A horizontal through hole")
    {
        Fixture f;
        auto    shape = box(20, 20, 20);
        auto    hole  = make_cylinder(3, 30);
        hole.rotate_y(float(PI / 2.));
        hole.translate(-5, 10, 10);
        MeshBoolean::cgal::minus(shape, hole);
        f.add(std::move(shape));
        const auto report = f.detect();
        const auto holes  = of(report, "horizontal_hole");
        REQUIRE(holes.size() == 1);
        CHECK_THAT(holes[0]->measures["diameter_mm"].get<double>(), WithinAbs(6., 0.1));
        CHECK(holes[0]->measures["through"] == true);
        CHECK_THAT(std::abs(holes[0]->measures["axis"][0].get<double>()), WithinAbs(1., 0.01));
        CHECK(of(report, "vertical_hole").empty());
    }
    SECTION("Two parts 0.2 mm apart leave a narrow gap")
    {
        Fixture f;
        f.add(box(10, 10, 5));
        f.add(box(10, 10, 5, {10.2, 0, 0}));
        const auto report = f.detect();
        const auto gaps   = of(report, "narrow_gap");
        REQUIRE(gaps.size() == 1);
        CHECK_THAT(gaps[0]->box.max.z(), WithinAbs(5., 0.01));
    }
}

TEST_CASE("Assistant finds curved surfaces and shallow slopes", "[AIPrintAssistant][fast]")
{
    SECTION("A cylinder's wall is curved")
    {
        Fixture f;
        f.add(make_cylinder(10, 10));
        const auto report = f.detect();
        const auto curved = of(report, "curved_surface");
        REQUIRE(curved.size() == 1);
        CHECK(curved[0]->measures["orientation"] == "wall");
        CHECK(curved[0]->measures["normal_spread_deg"].get<double>() > 170.);
        CHECK(of(report, "sharp_edge").empty());
    }
    SECTION("A top tilted by 10 degrees is shallow, by 40 degrees it is not")
    {
        for (const double tilt : {10., 40.}) {
            Fixture f;
            auto    cube = box(20, 20, 20);
            cube.rotate_y(float(tilt * PI / 180.));
            f.add(std::move(cube));
            const auto report  = f.detect();
            const auto shallow = of(report, "shallow_slope");
            if (tilt == 10.) {
                REQUIRE(shallow.size() == 1);
                CHECK_THAT(shallow[0]->measures["slope_deg"][0].get<double>(), WithinAbs(10., 0.1));
            } else
                CHECK(shallow.empty());
        }
    }
}

TEST_CASE("Assistant finds material boundaries, painted regions and text", "[AIPrintAssistant][fast]")
{
    SECTION("Parts with different filaments meet")
    {
        Fixture f;
        f.add(box(10, 10, 5));
        f.add(box(10, 10, 5, {10, 0, 0})).config.set_key_value("extruder", new ConfigOptionInt(2));
        const auto report     = f.detect();
        const auto boundaries = of(report, "material_boundary");
        REQUIRE(boundaries.size() == 1);
        CHECK(boundaries[0]->measures["filaments"] == json::array({1, 2}));
    }
    SECTION("Painting and text from the model tools")
    {
        Model                    model;
        auto*                    cube = model.add_object();
        MixedFilamentManager     mixes;
        std::vector<std::string> colors{"#FF0000", "#0000FF"};
        cube->add_volume(box(20, 20, 20), ModelVolumeType::MODEL_PART, false);
        cube->add_instance();
        auto run = [&](const std::string& action, const json& parameters, bool part) {
            const auto context   = AI::capture_model_tool_context(model, {}, colors, mixes);
            const auto operation = AI::parse_model_operation({{"context_id", context.id},
                                                              {"operation", action},
                                                              {"object_id", std::to_string(cube->id().id)},
                                                              {"volume_id", part ? std::to_string(cube->volumes[0]->id().id) : ""},
                                                              {"parameters", parameters}});
            model = AI::prepare_model_edit(model, mixes, colors, operation, AI_ASSISTANT_RESOURCE_DIR).model;
            cube  = model.objects.front();
        };
        run("paint_surface", {{"channel", "color"}, {"state", "paint"}, {"face", "top"}, {"filament_id", 2}}, true);
        run("add_text", {{"text", "hi"}, {"face", "front"}, {"height_mm", 5}, {"depth_mm", 0.6}}, false);
        cube->invalidate_bounding_box();
        const auto report  = AI::detect_model_features(*cube, 0, settings());
        const auto painted = of(report, "painted_region");
        REQUIRE(painted.size() == 1);
        CHECK(painted[0]->measures["filament"] == 2);
        CHECK_THAT(painted[0]->box.min.z(), WithinAbs(20., 0.01));
        const auto text = of(report, "text");
        REQUIRE(text.size() == 1);
        CHECK(text[0]->measures["text"] == "hi");
        CHECK(text[0]->measures["mode"] == "raised");
    }
}

TEST_CASE("Assistant feature reports are compact, filtered and stable", "[AIPrintAssistant][fast]")
{
    Fixture f;
    f.add(box(20, 20, 20));
    const auto report = f.detect();
    CHECK(f.detect().geometry_key == report.geometry_key);
    const auto all = AI::feature_report_json(report);
    CHECK(all["counts"]["sharp_edge"] == 4);
    CHECK(all["definitions"].contains("sharp_edge"));
    CHECK_FALSE(all["definitions"].contains("bridge"));
    const auto limited = AI::feature_report_json(report, {"sharp_edge"}, 2);
    CHECK(limited["features"].size() == 2);
    CHECK(limited["omitted"] == 2);
    CHECK(limited["features"][0]["id"] == "sharp_edge-1");
    CHECK_THROWS(AI::feature_report_json(report, {"invented"}));
    // A report lists at most 96 features: when the kinds asked for hold more, each lists fewer of its largest.
    CHECK_FALSE(all.contains("listed_per_kind"));
    auto crowded = report;
    for (const auto& [kind, count] : std::vector<std::pair<std::string, int>>{{"sharp_edge", 60}, {"flat_top", 60}, {"curved_surface", 10}})
        for (int i = 0; i < count; ++i) {
            AI::ModelFeature feature;
            feature.kind = kind;
            feature.id   = kind + "-extra-" + std::to_string(i);
            feature.box  = BoundingBoxf3(Vec3d(0, 0, 0), Vec3d(1, 1, 1));
            crowded.features.push_back(feature);
        }
    const auto capped = AI::feature_report_json(crowded, {"sharp_edge", "flat_top", "curved_surface"}, 50);
    REQUIRE(capped["counts"]["flat_top"].get<size_t>() >= 60);
    REQUIRE(capped["counts"]["curved_surface"] == 10);
    CHECK(capped["features"].size() == AI::MAX_LISTED_FEATURES);
    CHECK(capped["listed_per_kind"]["listed"] == 43);
    CHECK(capped["listed_per_kind"]["asked"] == 50);
    const size_t held = capped["counts"]["sharp_edge"].get<size_t>() + capped["counts"]["flat_top"].get<size_t>() + 10;
    CHECK(capped["omitted"] == held - AI::MAX_LISTED_FEATURES);
    // One kind alone has room for as many as were asked for.
    const auto edges = AI::feature_report_json(crowded, {"sharp_edge"}, 50);
    CHECK(edges["features"].size() == 50);
    CHECK_FALSE(edges.contains("listed_per_kind"));
    // Detection depends on the settings it grades with.
    CHECK(AI::feature_geometry_key(*f.object, 0, settings(0.3)) != report.geometry_key);
    // It also depends on the layer grid and on how slices are closed, whichever setting moves them.
    auto raft = settings();
    raft.set_key_value("raft_layers", new ConfigOptionInt(2));
    CHECK(AI::feature_geometry_key(*f.object, 0, raft) != report.geometry_key);
    auto closing = settings();
    closing.set_key_value("slice_closing_radius", new ConfigOptionFloat(0.2));
    CHECK(AI::feature_geometry_key(*f.object, 0, closing) != report.geometry_key);
    // A modifier does not change the detected geometry.
    f.add(box(1, 1, 1), ModelVolumeType::PARAMETER_MODIFIER);
    CHECK(AI::feature_geometry_key(*f.object, 0, settings()) == report.geometry_key);
}

TEST_CASE("Assistant keeps a feature report when a delete only moves transforms", "[AIPrintAssistant][fast]")
{
    // On the Stanford Bunny the assistant deleted its support blocker and was then told that the object
    // had changed. Deleting an object's last other volume folds the remaining part's own transform into
    // the instance's: both matrices change and the part stays where it was, so the report still holds.
    Fixture f;
    f.add(box(20, 20, 20)).set_offset(Vec3d(3.25, -1.5, 0.));
    f.add(box(5, 5, 5, {0, 0, 30}), ModelVolumeType::SUPPORT_BLOCKER);
    auto* instance = f.object->add_instance();
    instance->set_offset(Vec3d(100.3, 80.7, 0.));
    instance->set_rotation(Vec3d(0., 0., 0.3));
    const auto        report = f.detect();
    const Transform3d before = instance->get_matrix();
    f.object->delete_volume(1);
    REQUIRE(f.object->volumes.size() == 1);
    CHECK_FALSE(instance->get_matrix().isApprox(before));
    CHECK(f.object->volumes.front()->get_matrix().isApprox(Transform3d::Identity()));
    CHECK(AI::feature_geometry_key(*f.object, 0, settings()) == report.geometry_key);
    // A part that does move is read again.
    instance->set_offset(instance->get_offset() + Vec3d(0.5, 0., 0.));
    CHECK(AI::feature_geometry_key(*f.object, 0, settings()) != report.geometry_key);
}

TEST_CASE("Assistant builds closed modifier meshes around features", "[AIPrintAssistant][fast]")
{
    Fixture f;
    auto    shape = box(10, 10, 10, {10, 0, 0});
    MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
    f.add(std::move(shape));
    const auto report   = f.detect();
    const auto overhang = of(report, "overhang").front();
    for (const bool footprint : {false, true}) {
        INFO(footprint);
        const auto its    = AI::feature_modifier_mesh(*overhang, footprint, 1.);
        const auto bounds = BoundingBoxf3(TriangleMesh(its).bounding_box().min.cast<double>(),
                                          TriangleMesh(its).bounding_box().max.cast<double>());
        CHECK(its_volume(its) > 0.);
        CHECK(TriangleMesh(its).stats().open_edges == 0);
        CHECK(bounds.min.z() <= overhang->box.min.z() - 0.99);
        CHECK(bounds.max.z() >= overhang->box.max.z() + 0.99);
        CHECK_THAT(bounds.min.x(), WithinAbs(overhang->box.min.x() - 1., 0.3));
        CHECK_THAT(bounds.max.x(), WithinAbs(overhang->box.max.x() + 1., 0.3));
    }
}

TEST_CASE("Assistant builds one modifier mesh around a group of features", "[AIPrintAssistant][fast]")
{
    // The undersides of a T: two overhangs, 10 mm apart, at the same height.
    Fixture f;
    auto    shape = box(10, 10, 10, {10, 0, 0});
    MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
    f.add(std::move(shape));
    const auto report    = f.detect();
    const auto overhangs = of(report, "overhang");
    REQUIRE(overhangs.size() == 2);
    for (const bool follow : {true, false}) {
        INFO(follow);
        const auto its = AI::feature_modifier_mesh(overhangs, follow, 1.);
        CHECK(TriangleMesh(its).stats().open_edges == 0);
        for (const auto* overhang : overhangs) {
            const auto center = overhang->box.center();
            CHECK(covers(its, center.x(), center.y(), center.z()));
        }
        // Not the pillar between them, which is no overhang.
        CHECK_FALSE(covers(its, 15., 5., 5.));
        const double both = its_volume(AI::feature_modifier_mesh(*overhangs[0], follow, 1.)) +
                            its_volume(AI::feature_modifier_mesh(*overhangs[1], follow, 1.));
        CHECK_THAT(its_volume(its), WithinAbs(both, 0.05 * both));
    }
    // Features whose grown outlines overlap are united, so even-odd slicing reads them like the default.
    const std::vector<const AI::ModelFeature*> twice = {overhangs[0], overhangs[0], overhangs[1]};
    const auto                                 its   = AI::feature_modifier_mesh(twice, true, 6.);
    CHECK(TriangleMesh(its).stats().open_edges == 0);
    for (double z = 5.; z < 15.; z += 0.83) {
        INFO(z);
        CHECK_THAT(area_mm2(slice_at(its, z, MeshSlicingParams::SlicingMode::EvenOdd)), WithinAbs(area_mm2(slice_at(its, z)), 0.01));
    }
    CHECK_THROWS(AI::feature_modifier_mesh(std::vector<const AI::ModelFeature*>{}, true, 1.));
}

TEST_CASE("Assistant mesh modifiers follow sloped features", "[AIPrintAssistant][fast]")
{
    SECTION("A tilted overhang gets a slab along its face")
    {
        // Tilted 40 degrees, the bottom face runs from (0, 0) down to the bed at
        // x = 20 cos 40, z = -20 sin 40. Its centre is at x = 7.66, z = -6.43.
        Fixture f;
        f.add(tilted(box(20, 20, 20), 40.));
        const auto report    = f.detect();
        const auto overhangs = of(report, "overhang");
        REQUIRE(overhangs.size() == 1);
        const auto& overhang = *overhangs.front();
        CHECK(overhang.slabs.size() > 10);
        const auto slab  = AI::feature_modifier_mesh(overhang, true, 1.);
        const auto block = AI::feature_modifier_mesh(overhang, false, 1.);
        CHECK(TriangleMesh(slab).stats().open_edges == 0);
        CHECK(its_volume(slab) > 0.);
        CHECK(its_volume(slab) < 0.5 * its_volume(block));
        CHECK(covers(slab, 7.66, 10., -6.43));
        // Six millimetres into the cube and six out into the air, the block
        // still covers but the slab does not.
        for (const double x : {1.66, 13.66}) {
            INFO(x);
            CHECK(covers(block, x, 10., -6.43));
            CHECK_FALSE(covers(slab, x, 10., -6.43));
        }
        // The prisms touch without overlapping, so even-odd slicing reads them
        // the same as the default.
        for (double z = -13.5; z < 0.9; z += 0.37) {
            INFO(z);
            CHECK_THAT(area_mm2(slice_at(slab, z, MeshSlicingParams::SlicingMode::EvenOdd)), WithinAbs(area_mm2(slice_at(slab, z)), 0.01));
        }
    }
    SECTION("A leaning thin wall follows its slices")
    {
        Fixture f;
        f.add(tilted(box(0.6, 20, 20), 30.));
        const auto report = f.detect();
        const auto thin   = of(report, "thin_wall");
        REQUIRE(thin.size() == 1);
        CHECK(thin[0]->slabs.size() > 10);
        const auto slab = AI::feature_modifier_mesh(*thin[0], true, 1.);
        CHECK(TriangleMesh(slab).stats().open_edges == 0);
        CHECK(its_volume(slab) < 0.5 * its_volume(AI::feature_modifier_mesh(*thin[0], false, 1.)));
        // Halfway up, the wall's centre line is at x = 10 tan 30.
        CHECK(covers(slab, 0.3 + 8.66 * std::tan(PI / 6.), 10., 8.66));
        CHECK_FALSE(covers(slab, 0.3 + 8.66 * std::tan(PI / 6.) + 5., 10., 8.66));
    }
    SECTION("A straight wall stays one prism")
    {
        Fixture f;
        f.add(make_cylinder(10, 10));
        const auto report = f.detect();
        const auto curved = of(report, "curved_surface");
        REQUIRE(curved.size() == 1);
        const auto      prism = AI::feature_modifier_mesh(*curved[0], true, 1.);
        std::set<float> heights;
        for (const auto& v : prism.vertices)
            heights.insert(v.z());
        CHECK(heights.size() == 2);
        // A ring around the wall, open in the middle.
        CHECK(covers(prism, 10., 0., 5.));
        CHECK_FALSE(covers(prism, 0., 0., 5.));
    }
}

TEST_CASE("Assistant adds and edits feature modifiers through model operations", "[AIPrintAssistant][fast]")
{
    Model                    model;
    auto*                    object = model.add_object();
    MixedFilamentManager     mixes;
    std::vector<std::string> colors{"#FF0000"};
    auto                     shape = box(10, 10, 10, {10, 0, 0});
    MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
    object->add_volume(std::move(shape), ModelVolumeType::MODEL_PART, false);
    object->add_instance()->set_offset({50, 50, 0});
    object->invalidate_bounding_box();
    const auto config   = settings();
    const auto features = AI::detect_model_features(*object, 0, config);
    auto       prepare  = [&](const Model& current, const std::string& action, const json& parameters, const std::string& volume = {}) {
        const auto context = AI::capture_model_tool_context(current, {}, colors, mixes);
        const auto op      = AI::parse_model_operation({{"context_id", context.id},
                                                        {"operation", action},
                                                        {"object_id", std::to_string(current.objects.front()->id().id)},
                                                        {"volume_id", volume},
                                                        {"parameters", parameters}});
        return AI::prepare_model_edit(current, mixes, colors, op, AI_ASSISTANT_RESOURCE_DIR, std::nullopt, &config, &features);
    };
    const auto overhang = of(features, "overhang").front();
    auto       edit     = prepare(model, "add_feature_modifier",
                                  {{"feature_id", overhang->id}, {"shape", "mesh"}, {"settings", {{"outer_wall_speed", 20}}}});
    const auto& volumes = edit.model.objects.front()->volumes;
    const auto  added   = std::find_if(volumes.begin(), volumes.end(), [](const ModelVolume* v) { return v->is_modifier(); });
    REQUIRE(added != volumes.end());
    CHECK((*added)->name == overhang->id);
    CHECK((*added)->config.get().option<ConfigOptionFloats>("outer_wall_speed")->values.front() == 20.);
    // In world coordinates the modifier holds the material over the face, whatever the instance offset.
    const Vec3d above(0., 0., 0.1);
    const auto  world = (*added)->mesh().transformed_bounding_box(edit.model.objects.front()->instances.front()->get_matrix() *
                                                                  (*added)->get_matrix());
    CHECK(world.contains(overhang->box.center() + above));
    CHECK(edit.result["settings"]["outer_wall_speed"][0] == 20.);
    // It parts the wing from the rest of the slab across its 10 mm width, and a wall speed splits the walls there.
    CHECK_THAT(edit.result["cut_through_solid_mm"].get<double>(), WithinAbs(10., 0.5));
    CHECK(edit.result["walls_split"]["settings"] == json::array({"outer_wall_speed"}));
    // The column under the slab is not what the overhang is made of: it stays whole.
    CHECK_THAT(world.min.z(), WithinAbs(10., 0.001));
    // What fills a region splits no wall.
    const auto filled = prepare(model, "add_feature_modifier", {{"feature_id", overhang->id}, {"shape", "mesh"}, {"settings", {{"bridge_speed", 12}}}});
    CHECK(filled.result["cut_through_solid_mm"].get<double>() > 0.);
    CHECK_FALSE(filled.result.contains("walls_split"));

    const auto modifier_id = std::string(edit.result["volume_id"]);
    const auto changed     = prepare(edit.model, "set_modifier_settings", {{"settings", {{"outer_wall_speed", nullptr}, {"wall_loops", 5}}}},
                                     modifier_id);
    CHECK(changed.result["settings"] == json({{"wall_loops", 5}}));
    // A second modifier from the same report still works: modifiers change no geometry.
    CHECK_NOTHROW(prepare(edit.model, "add_feature_modifier", {{"feature_id", overhang->id}, {"shape", "box"}, {"settings", {{"wall_loops", 3}}}}));

    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"feature_id", "overhang-99"}, {"shape", "box"}, {"settings", {{"wall_loops", 3}}}}));

    // One modifier for every overhang, by kind or by ids.
    const auto all_overhangs = of(features, "overhang");
    REQUIRE(all_overhangs.size() == 2);
    for (const auto& which : {json({{"feature_kind", "overhang"}}), json({{"feature_ids", {all_overhangs[0]->id, all_overhangs[1]->id}}})}) {
        INFO(which.dump());
        json parameters = {{"shape", "mesh"}, {"settings", {{"bridge_speed", 12}}}};
        parameters.update(which);
        const auto  grouped = prepare(model, "add_feature_modifier", parameters);
        const auto& parts   = grouped.model.objects.front()->volumes;
        CHECK(std::count_if(parts.begin(), parts.end(), [](const ModelVolume* v) { return v->is_modifier(); }) == 1);
        const auto modifier = std::find_if(parts.begin(), parts.end(), [](const ModelVolume* v) { return v->is_modifier(); });
        CHECK((*modifier)->name == "overhang x2");
        CHECK(grouped.result["features"] == 2);
        const auto world = (*modifier)->mesh().transformed_bounding_box(grouped.model.objects.front()->instances.front()->get_matrix() *
                                                                        (*modifier)->get_matrix());
        for (const auto* overhang : all_overhangs)
            CHECK(world.contains(overhang->box.center() + above));
    }
    // Several kinds in one modifier, for features that get the same settings.
    const auto mixed = prepare(model, "add_feature_modifier",
                               {{"feature_kinds", {"overhang", "bridge"}}, {"shape", "mesh"}, {"settings", {{"bridge_speed", 12}}}});
    CHECK(mixed.result["features"] == 2);
    CHECK_THROWS(prepare(model, "add_feature_modifier",
                         {{"feature_kinds", {"bridge", "floating"}}, {"shape", "mesh"}, {"settings", {{"bridge_speed", 12}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier",
                         {{"feature_kind", "overhang"}, {"feature_kinds", {"overhang"}}, {"shape", "mesh"}, {"settings", {{"bridge_speed", 12}}}}));
    // A wall setting the slicer reads once for all the walls of a layer is refused on its own.
    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"feature_kind", "overhang"}, {"shape", "mesh"}, {"settings", {{"overhang_4_4_speed", 12}}}}));
    CHECK_THROWS(prepare(edit.model, "set_modifier_settings", {{"settings", {{"outer_wall_speed", nullptr}, {"small_perimeter_threshold", 2}}}},
                         modifier_id));
    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"shape", "mesh"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier",
                         {{"feature_id", overhang->id}, {"feature_kind", "overhang"}, {"shape", "mesh"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"feature_kind", "bridge"}, {"shape", "mesh"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"feature_kind", "invented"}, {"shape", "mesh"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier",
                         {{"feature_ids", {overhang->id, "overhang-99"}}, {"shape", "mesh"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare(model, "add_feature_modifier", {{"feature_id", overhang->id}, {"shape", "box"}, {"settings", {{"layer_height", 0.1}}}}));
    CHECK_THROWS(prepare(model, "set_modifier_settings", {{"settings", {{"wall_loops", 3}}}}, std::to_string(object->volumes[0]->id().id)));
    // Moving the object makes the report stale.
    auto moved = prepare(model, "transform", {{"mode", "move"}, {"value", {5, 0, 0}}});
    CHECK_THROWS(prepare(moved.model, "add_feature_modifier", {{"feature_id", overhang->id}, {"shape", "box"}, {"settings", {{"wall_loops", 3}}}}));
}

TEST_CASE("Assistant fits a modifier to the solid it holds", "[AIPrintAssistant][fast]")
{
    // The plain mesh ends wherever the grown outline falls. On the FDM test piece that left
    // strips a fraction of a line wide beside its faces, and the slice of the saved project failed.
    const ExPolygons block{rect(0, 0, 20, 20)};
    const auto       report = layered(10., [&](double) { return block; });
    const auto       fitted = [&](const AI::FeatureReport& in, const ExPolygons& shape, double margin, double z0 = 0., double z1 = 10.,
                            const std::vector<indexed_triangle_set>& others = {}) {
        const auto feature = region(shape, z0, z1);
        return AI::fitted_feature_modifier(in, {&feature}, true, margin, others);
    };

    SECTION("A strip left along the surface joins the modifier")
    {
        const auto shape = fitted(report, {rect(0, 0, 19.7, 20)}, 0.);
        CHECK(shape.cut_mm == 0.);
        CHECK(covers(shape.mesh, 19.9, 10, 5));
        CHECK(TriangleMesh(shape.mesh).stats().open_edges == 0);
    }
    SECTION("A strip of its own is too thin to hold")
    {
        CHECK_THROWS(fitted(report, {rect(0, 0, 0.3, 20)}, 0.));
    }
    SECTION("Half a block is cut once, on the grid, and wrapped in air on its other sides")
    {
        const auto shape = fitted(report, {rect(0, 0, 10.003, 20)}, 0.);
        CHECK_THAT(shape.cut_mm, WithinAbs(20., 0.1));
        CHECK(covers(shape.mesh, 5, 10, 5));
        CHECK_FALSE(covers(shape.mesh, 10.1, 10, 5));
        CHECK(covers(shape.mesh, -0.03, 10, 5));
        // Where the cut runs through the block its points are exactly on the grid.
        size_t          on_cut = 0, off_grid = 0;
        std::set<float> heights;
        for (const auto& v : shape.mesh.vertices) {
            heights.insert(v.z());
            if (std::abs(v.x() - 10.f) < 0.02f && v.y() >= 0.f && v.y() <= 20.f) {
                ++on_cut;
                off_grid += v.x() != 10.f;
            }
        }
        CHECK(on_cut >= 4);
        CHECK(off_grid == 0);
        // One prism from the bed to the top: every band holds the same solid.
        CHECK(heights == std::set<float>{0.f, 10.f});
        CHECK(TriangleMesh(shape.mesh).stats().open_edges == 0);
    }
    SECTION("A wall that is cut across keeps its end")
    {
        const ExPolygons wall{rect(0, 0, 20, 0.6)};
        const auto       thin  = layered(10., [&](double) { return wall; });
        const auto       shape = fitted(thin, {rect(0, 0, 10, 0.6)}, 0.);
        CHECK_THAT(shape.cut_mm, WithinAbs(0.6, 0.05));
        CHECK(covers(shape.mesh, 5, 0.3, 5));
        CHECK_FALSE(covers(shape.mesh, 15, 0.3, 5));
    }
    SECTION("Solid across an air gap is left alone, and the faces stay clear of it")
    {
        const ExPolygons neighbour{rect(5.3, 0, 10.3, 5)}, both{rect(0, 0, 5, 5), neighbour.front()};
        const auto       pair  = layered(10., [&](double) { return both; });
        const auto       shape = fitted(pair, {rect(0, 0, 5, 5)}, 1.);
        CHECK(shape.cut_mm == 0.);
        CHECK(covers(shape.mesh, 2.5, 2.5, 5));
        CHECK(covers(shape.mesh, 5.04, 2.5, 5));
        CHECK(intersection_ex(slice_at(shape.mesh, 5.), offset_ex(neighbour, float(scale_(0.04)))).empty());
    }
    SECTION("A second modifier falls in with the first one's cut")
    {
        const auto first = fitted(report, {rect(0, 0, 10, 20)}, 0.);
        for (const double edge : {9.7, 10.3}) {
            INFO(edge);
            const auto alone = fitted(report, {rect(0, 0, edge, 20)}, 0.);
            CHECK(covers(alone.mesh, 9.85, 10, 5) == (edge > 10.));
            CHECK_FALSE(same_area(slice_at(alone.mesh, 5.), slice_at(first.mesh, 5.)));
            const auto beside = fitted(report, {rect(0, 0, edge, 20)}, 0., 0., 10., {first.mesh});
            CHECK(same_area(slice_at(beside.mesh, 5.), slice_at(first.mesh, 5.)));
        }
        // One that goes well past it keeps its own cut.
        const auto further = fitted(report, {rect(0, 0, 15, 20)}, 0., 0., 10., {first.mesh});
        CHECK(covers(further.mesh, 14, 10, 5));
        CHECK_FALSE(covers(further.mesh, 16, 10, 5));
    }
    SECTION("The base under a pin keeps its top whole")
    {
        const ExPolygons base{rect(0, 0, 20, 20)}, pin{rect(9, 9, 11, 11)};
        const auto       stood = layered(12., [&](double z) { return z < 2. ? base : pin; });
        const auto       shape = fitted(stood, pin, 1., 2., 12.);
        CHECK(shape.cut_mm == 0.);
        CHECK(covers(shape.mesh, 10, 10, 5));
        CHECK_FALSE(covers(shape.mesh, 10, 10, 1.5));
        CHECK_THAT(double(TriangleMesh(shape.mesh).bounding_box().min.z()), WithinAbs(2., 0.001));
        CHECK_THAT(double(TriangleMesh(shape.mesh).bounding_box().max.z()), WithinAbs(12., 0.001));
    }
    SECTION("A bounding box is not fitted, and still says how far it cuts")
    {
        const auto feature = region({rect(0, 0, 10, 20)}, 0., 10.);
        const auto shape   = AI::fitted_feature_modifier(report, {&feature}, false, 0.);
        CHECK_THAT(shape.cut_mm, WithinAbs(20., 0.1));
        CHECK(shape.mesh.vertices.size() == 8);
    }
}

TEST_CASE("Assistant recognises a test piece by its name", "[AIPrintAssistant][fast]")
{
    for (const char* name : {"ksr_fdmtest_v4", "Overhang_Test.stl", "3DBenchy", "bridging 20mm", "XYZ calibration cube", "悬垂测试", "公差",
                             "bracket_test.stl", "bridgeTest", "latest-test", "TestPiece"}) {
        INFO(name);
        CHECK(AI::looks_like_test_piece(name));
    }
    for (const char* name : {"phone stand", "Golden Gate bridge", "bracket_v2", "latest.stl", "CONTEST-entry", "shortest_arm", ""}) {
        INFO(name);
        CHECK_FALSE(AI::looks_like_test_piece(name));
    }
    // The advice carries it, so the same object gets the same question on every run.
    Fixture f;
    auto    shape = box(10, 10, 10, {10, 0, 0});
    MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
    f.add(std::move(shape));
    f.object->name = "overhang test";
    CHECK(AI::feature_report_json(f.detect())["advice"]["supports"]["test_piece"] == true);
    f.object->name = "shelf";
    CHECK_FALSE(AI::feature_report_json(f.detect())["advice"]["supports"].contains("test_piece"));
}

TEST_CASE("Assistant blocks supports inside a cavity", "[AIPrintAssistant][fast]")
{
    Model                    model;
    auto*                    object = model.add_object();
    MixedFilamentManager     mixes;
    std::vector<std::string> colors{"#FF0000"};
    object->add_volume(box(20, 20, 20), ModelVolumeType::MODEL_PART, false);
    auto sphere = make_sphere(4);
    sphere.translate(10, 10, 10);
    object->add_volume(std::move(sphere), ModelVolumeType::NEGATIVE_VOLUME, false);
    object->add_instance()->set_offset({50, 50, 0});
    object->invalidate_bounding_box();
    const auto config   = settings();
    const auto features = AI::detect_model_features(*object, 0, config);
    auto       prepare  = [&](const json& parameters) {
        const auto context = AI::capture_model_tool_context(model, {}, colors, mixes);
        const auto op      = AI::parse_model_operation({{"context_id", context.id},
                                                        {"operation", "add_feature_modifier"},
                                                        {"object_id", std::to_string(object->id().id)},
                                                        {"volume_id", ""},
                                                        {"parameters", parameters}});
        return AI::prepare_model_edit(model, mixes, colors, op, AI_ASSISTANT_RESOURCE_DIR, std::nullopt, &config, &features);
    };
    const auto cavity = of(features, "cavity").front();
    const auto edit   = prepare({{"feature_id", cavity->id}, {"shape", "mesh"}, {"type", "support_blocker"}});
    CHECK(edit.result["type"] == "support_blocker");
    CHECK_FALSE(edit.result.contains("settings"));
    const auto& volumes = edit.model.objects.front()->volumes;
    const auto  added   = std::find_if(volumes.begin(), volumes.end(), [](const ModelVolume* v) { return v->is_support_blocker(); });
    REQUIRE(added != volumes.end());
    CHECK((*added)->config.keys().empty());
    CHECK(std::none_of(volumes.begin(), volumes.end(), [](const ModelVolume* v) { return v->is_modifier(); }));
    // It covers the void and the roof over it, where the supports would start.
    const auto world = (*added)->mesh().transformed_bounding_box(edit.model.objects.front()->instances.front()->get_matrix() *
                                                                 (*added)->get_matrix());
    CHECK(world.contains(cavity->box.center()));
    CHECK(world.max.z() >= cavity->box.max.z() + 0.9);
    CHECK(world.max.z() < cavity->box.max.z() + 1.5);

    CHECK_THROWS(prepare({{"feature_id", cavity->id}, {"shape", "mesh"}, {"type", "support_blocker"}, {"settings", {{"wall_loops", 3}}}}));
    CHECK_THROWS(prepare({{"feature_id", cavity->id}, {"shape", "mesh"}}));
    CHECK_THROWS(prepare({{"feature_id", cavity->id}, {"shape", "mesh"}, {"type", "enforcer"}}));
}

TEST_CASE("Assistant support blockers keep the slicer's supports out of a cavity", "[AIPrintAssistant][fast]")
{
    // Slice for real: a hollow sphere in a cube gets supports inside it when
    // supports are on, and none once the cavity has its blocker.
    MixedFilamentManager     mixes;
    std::vector<std::string> colors{"#FF0000"};
    auto support_length = [](const Model& model, const DynamicPrintConfig& config) {
        Print print;
        print.apply(model, config);
        print.validate();
        print.set_status_silent();
        print.process();
        double length = 0.;
        for (const auto* layer : print.objects().front()->support_layers())
            for (const auto* entity : layer->support_fills.flatten().entities)
                length += entity->length();
        return length;
    };
    for (const auto type : {stTreeAuto, stNormalAuto}) {
        INFO(int(type));
        auto config = settings();
        config.set_key_value("enable_support", new ConfigOptionBool(true));
        config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(type));
        Model model;
        auto* object = model.add_object();
        object->add_volume(box(30, 30, 30), ModelVolumeType::MODEL_PART, false);
        auto sphere = make_sphere(8);
        sphere.translate(15, 15, 15);
        object->add_volume(std::move(sphere), ModelVolumeType::NEGATIVE_VOLUME, false);
        object->add_instance()->set_offset({90, 90, 0});
        object->invalidate_bounding_box();
        const auto features = AI::detect_model_features(*object, 0, config);
        const auto cavities = of(features, "cavity");
        REQUIRE(cavities.size() == 1);
        // Nothing outside the cavity needs supports, so the advice is to leave them off.
        CHECK(AI::feature_report_json(features)["advice"]["supports"]["needed"] == false);
        REQUIRE(support_length(model, config) > 0.);

        const auto context = AI::capture_model_tool_context(model, {}, colors, mixes);
        const auto op      = AI::parse_model_operation(
            {{"context_id", context.id},
             {"operation", "add_feature_modifier"},
             {"object_id", std::to_string(object->id().id)},
             {"volume_id", ""},
             {"parameters", {{"feature_id", cavities[0]->id}, {"shape", "mesh"}, {"type", "support_blocker"}}}});
        const auto edit = AI::prepare_model_edit(model, mixes, colors, op, AI_ASSISTANT_RESOURCE_DIR, std::nullopt, &config, &features);
        CHECK(support_length(edit.model, config) == 0.);
    }
}

TEST_CASE("Assistant support blockers cover the whole underside the supports would hold up", "[AIPrintAssistant][fast]")
{
    // On the Stanford Bunny the user chose to keep the underside of an ear clean. The blocker was
    // fitted to the one overhang feature the card named, and a support still reached the ear at
    // the end of it, where the same underside went on as a sliver that detection had found as a
    // feature of its own. Here an arm's underside steps up by less than a layer half way along:
    // two features, which the slicer holds up as one area.
    MixedFilamentManager     mixes;
    std::vector<std::string> colors{"#FF0000"};
    auto support_length = [](const Model& model, const DynamicPrintConfig& config) {
        Print print;
        print.apply(model, config);
        print.validate();
        print.set_status_silent();
        print.process();
        double length = 0.;
        for (const auto* layer : print.objects().front()->support_layers())
            for (const auto* entity : layer->support_fills.flatten().entities)
                length += entity->length();
        return length;
    };
    for (const auto type : {stTreeAuto, stNormalAuto}) {
        INFO(int(type));
        auto config = settings();
        config.set_key_value("enable_support", new ConfigOptionBool(true));
        config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(type));
        Model model;
        auto* object = model.add_object();
        object->add_volume(box(10, 10, 20), ModelVolumeType::MODEL_PART, false);
        object->add_volume(box(10, 10, 10, {10, 0, 10}), ModelVolumeType::MODEL_PART, false);
        object->add_volume(box(10, 10, 9.95, {20, 0, 10.05}), ModelVolumeType::MODEL_PART, false);
        object->add_instance()->set_offset({90, 90, 0});
        object->invalidate_bounding_box();
        const auto features  = AI::detect_model_features(*object, 0, config);
        const auto overhangs = of(features, "overhang");
        REQUIRE(overhangs.size() == 2);
        const auto* near_post = overhangs[0]->box.min.x() < overhangs[1]->box.min.x() ? overhangs[0] : overhangs[1];
        const auto* far_end   = near_post == overhangs[0] ? overhangs[1] : overhangs[0];
        REQUIRE(support_length(model, config) > 0.);

        // What the supports would hold up at the first feature is the whole arm.
        const auto under = AI::supported_undersides(features, {near_post});
        REQUIRE_FALSE(under.empty());
        BoundingBox reach;
        for (const auto& slab : under)
            reach.merge(get_extents(slab.shape));
        CHECK(unscale<double>(reach.max.x()) > far_end->box.max.x() - 0.5);

        const auto context = AI::capture_model_tool_context(model, {}, colors, mixes);
        const auto op      = AI::parse_model_operation(
            {{"context_id", context.id},
             {"operation", "add_feature_modifier"},
             {"object_id", std::to_string(object->id().id)},
             {"volume_id", ""},
             {"parameters", {{"feature_id", near_post->id}, {"shape", "mesh"}, {"type", "support_blocker"}}}});
        const auto edit = AI::prepare_model_edit(model, mixes, colors, op, AI_ASSISTANT_RESOURCE_DIR, std::nullopt, &config, &features);
        // The arm is 20 by 10 mm past the post.
        CHECK_THAT(edit.result.value("unsupported_underside_mm2", 0.), WithinAbs(200., 15.));
        const auto& volumes = edit.model.objects.front()->volumes;
        const auto  added   = std::find_if(volumes.begin(), volumes.end(), [](const ModelVolume* v) { return v->is_support_blocker(); });
        REQUIRE(added != volumes.end());
        const auto world = (*added)->mesh().transformed_bounding_box(edit.model.objects.front()->instances.front()->get_matrix() *
                                                                     (*added)->get_matrix());
        CHECK(world.max.x() > far_end->box.max.x() + 0.9);
        CHECK(support_length(edit.model, config) == 0.);

        // A box is the box that was asked for: it stops at its feature and the far end keeps its supports.
        auto boxed = op;
        boxed.parameters["shape"] = "box";
        const auto plain = AI::prepare_model_edit(model, mixes, colors, boxed, AI_ASSISTANT_RESOURCE_DIR, std::nullopt, &config, &features);
        CHECK_FALSE(plain.result.contains("unsupported_underside_mm2"));
        CHECK(support_length(plain.model, config) > 0.);
    }
}

TEST_CASE("Assistant feature detection agrees with the slicer", "[AIPrintAssistant][fast]")
{
    // Slice for real and check that the slicer prints bridge infill and overhang
    // walls where the detectors found bridges and overhangs, and neither on a cube.
    auto slice_roles = [](Model& model, const DynamicPrintConfig& config) {
        model.objects.front()->add_instance()->set_offset({90, 90, 0});
        model.objects.front()->invalidate_bounding_box();
        Print print;
        print.apply(model, config);
        print.validate();
        print.set_status_silent();
        print.process();
        // A loop reports its first path's role; overhanging stretches are paths inside it.
        std::vector<std::pair<double, ExtrusionRole>> roles;
        for (const auto* layer : print.objects().front()->layers())
            for (const auto* region : layer->regions())
                for (const auto* entities : {&region->fills, &region->perimeters})
                    for (const auto* entity : entities->flatten().entities) {
                        if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity))
                            for (const auto& path : loop->paths)
                                roles.emplace_back(layer->print_z, path.role());
                        else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(entity))
                            for (const auto& path : multi->paths)
                                roles.emplace_back(layer->print_z, path.role());
                        else
                            roles.emplace_back(layer->print_z, entity->role());
                    }
        return roles;
    };
    auto has_role = [](const auto& roles, ExtrusionRole role, double lo, double hi) {
        return std::any_of(roles.begin(), roles.end(), [&](const auto& item) { return item.second == role && item.first > lo && item.first <= hi; });
    };
    const auto config = settings();
    {
        Model model;
        auto* object = model.add_object();
        object->add_volume(box(5, 10, 10), ModelVolumeType::MODEL_PART, false);
        object->add_volume(box(5, 10, 10, {15, 0, 0}), ModelVolumeType::MODEL_PART, false);
        object->add_volume(box(20, 10, 2, {0, 0, 10}), ModelVolumeType::MODEL_PART, false);
        const auto roles = slice_roles(model, config);
        const auto report  = AI::detect_model_features(*object, 0, config);
        const auto bridges = of(report, "bridge");
        REQUIRE(bridges.size() == 1);
        CHECK(has_role(roles, erBridgeInfill, bridges[0]->box.min.z(), bridges[0]->box.max.z() + 0.01));
    }
    {
        Model model;
        auto* object = model.add_object();
        auto  shape  = box(10, 10, 10, {10, 0, 0});
        MeshBoolean::cgal::plus(shape, box(30, 10, 2, {0, 0, 10}));
        object->add_volume(std::move(shape), ModelVolumeType::MODEL_PART, false);
        const auto roles     = slice_roles(model, config);
        const auto report    = AI::detect_model_features(*object, 0, config);
        const auto overhangs = of(report, "overhang");
        REQUIRE_FALSE(overhangs.empty());
        CHECK(has_role(roles, erOverhangPerimeter, overhangs[0]->box.min.z(), overhangs[0]->box.max.z() + 0.41));
    }
    {
        Model model;
        auto* object = model.add_object();
        object->add_volume(box(20, 20, 20), ModelVolumeType::MODEL_PART, false);
        const auto roles  = slice_roles(model, config);
        const auto report = AI::detect_model_features(*object, 0, config);
        CHECK(of(report, "bridge").empty());
        CHECK(of(report, "overhang").empty());
        CHECK_FALSE(has_role(roles, erBridgeInfill, 0., 100.));
        CHECK_FALSE(has_role(roles, erOverhangPerimeter, 0., 100.));
    }
}

TEST_CASE("Loop wiping is guarded for tall, slender print poses", "[AIPrintAssistant][features]")
{
    CHECK(AI::avoid_loop_wipe(Vec3d(20, 20, 270), 270.05));
    CHECK(AI::avoid_loop_wipe(Vec3d(20, 80, 200), 250.));
    CHECK_FALSE(AI::avoid_loop_wipe(Vec3d(20, 20, 199), 250.));
    CHECK_FALSE(AI::avoid_loop_wipe(Vec3d(50, 80, 200), 250.));
    CHECK_FALSE(AI::avoid_loop_wipe(Vec3d(270, 20, 20), 270.05));
    CHECK_FALSE(AI::avoid_loop_wipe(Vec3d(20, 20, 270), 0.));
    Fixture f;
    f.add(box(20, 20, 270));
    auto* instance = f.object->add_instance();
    CHECK_THROWS_AS(AI::check_loop_wipe(*f.object, 270.05), std::runtime_error);
    instance->printable = false;
    CHECK_NOTHROW(AI::check_loop_wipe(*f.object, 270.05));
}

TEST_CASE("Print risks come from fixed rules, with no model in the loop", "[AIPrintAssistant][features]")
{
    auto codes = [](const std::vector<AI::PrintRisk>& risks) {
        std::set<std::string> found;
        for (const auto& risk : risks)
            found.insert(risk.code);
        return found;
    };
    SECTION("Height is judged without a report, from four fifths of what the printer prints")
    {
        AI::RiskInputs inputs;
        inputs.printable_height = 250.;
        inputs.object_height    = 199.;
        CHECK(AI::print_risks(nullptr, inputs).empty());
        inputs.object_height = 200.;
        const auto risks     = AI::print_risks(nullptr, inputs);
        REQUIRE(risks.size() == 1);
        CHECK(risks[0].code == "too_tall");
        CHECK_FALSE(risks[0].fixable);
        CHECK(risks[0].value == 200.);
        CHECK(risks[0].limit == 250.);
        const auto warning = AI::print_risks_json(risks).at(0);
        CHECK(warning["printable_height_mm"] == 250.);
        CHECK(warning.at("check").get<std::string>().find("below the bed") != std::string::npos);
        inputs.object_height = 250.;
        CHECK(AI::print_risks_json(AI::print_risks(nullptr, inputs)).at(0).contains("check"));
        inputs.object_height = 251.;
        const auto oversize = AI::print_risks_json(AI::print_risks(nullptr, inputs)).at(0);
        CHECK_FALSE(oversize.contains("check"));
        CHECK(oversize.at("meaning").get<std::string>().find("Taller") != std::string::npos);
        // A printer whose height is not known is not judged.
        inputs.printable_height = 0.;
        CHECK(AI::print_risks(nullptr, inputs).empty());
    }
    SECTION("An arm in the air is a risk while supports are off, and not once they are on")
    {
        Fixture f;
        f.add(box(20, 20, 20));
        f.add(box(10, 10, 2, {20, 5, 16}));
        const auto report = f.detect();
        const auto advice = AI::feature_advice(report);
        CHECK(advice.supports_needed);
        CHECK_FALSE(advice.test_piece);
        REQUIRE_FALSE(advice.because.empty());
        CHECK(advice.because.front().reason == "overhang_steeper_than_deg");
        CHECK(advice.cavities.empty());
        // The application's advice and the one the assistant reads are the same.
        CHECK(advice.json == AI::feature_report_json(report)["advice"]);

        AI::RiskInputs inputs;
        auto           risks = AI::print_risks(&report, inputs);
        REQUIRE(codes(risks) == std::set<std::string>{"supports_needed"});
        CHECK(risks[0].fixable);
        CHECK(risks[0].overhangs == advice.because.size());
        CHECK(risks[0].floating == 0);
        CHECK(risks[0].features.front() == advice.because.front().feature);
        CHECK(AI::print_risks_json(risks)[0]["fix"] == "enable_support");
        inputs.supports_on = true;
        CHECK(AI::print_risks(&report, inputs).empty());
        // The same answer however often it is asked.
        inputs.supports_on = false;
        CHECK(AI::print_risks_json(AI::print_risks(&report, inputs)) == AI::print_risks_json(risks));
    }
    SECTION("Empty manual support modes need an explicit switch, while enforcers are respected")
    {
        Fixture f;
        auto&   base = f.add(box(20, 20, 20));
        f.add(box(10, 10, 2, {20, 5, 16}));
        const auto report = f.detect();
        auto       config = settings();
        AI::RiskInputs inputs;
        config.set_key_value("enable_support", new ConfigOptionBool(true));
        config.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
        TriangleSelector paint(base.mesh());
        paint.set_facet(1, EnforcerBlockerType::BLOCKER);
        base.supported_facets.set(paint);
        for (auto type : {stTree, stNormal}) {
            config.set_key_value("support_type", new ConfigOptionEnum<SupportType>(type));
            AI::read_support_state(inputs, *f.object, config);
            const auto risks = AI::print_risks(&report, inputs);
            REQUIRE(risks.size() == 1);
            CHECK(risks[0].code == "supports_needed");
            CHECK(risks[0].automatic_support_type == (is_tree(type) ? "tree(auto)" : "normal(auto)"));
            CHECK(AI::print_risks_json(risks)[0]["fix"] == "automatic_supports");
        }
        paint.set_facet(0, EnforcerBlockerType::ENFORCER);
        base.supported_facets.set(paint);
        AI::read_support_state(inputs, *f.object, config);
        CHECK(AI::print_risks(&report, inputs).empty());
        base.supported_facets.reset();
        f.add(box(2, 2, 12), ModelVolumeType::SUPPORT_ENFORCER);
        AI::read_support_state(inputs, *f.object, config);
        CHECK(AI::print_risks(&report, inputs).empty());
    }
    SECTION("A test name cannot suppress a floating island")
    {
        Fixture f;
        f.add(box(5, 5, 10));
        f.add(box(5, 5, 5, {20, 0, 5}));
        for (const char* name : {"悬垂孤岛.stl", "overhang_test.stl", "part.stl"}) {
            INFO(name);
            f.object->name    = name;
            const auto report = f.detect();
            const auto risks  = AI::print_risks(&report, {});
            REQUIRE(risks.size() == 1);
            CHECK(risks.front().code == "supports_needed");
            CHECK(risks.front().floating == 1);
            REQUIRE_FALSE(risks.front().features.empty());
            if (AI::feature_advice(report).test_piece) {
                CHECK(risks.front().count == 1);
                CHECK(risks.front().features.front().find("floating-") == 0);
            }
            AI::RiskInputs inputs;
            inputs.supports_on = true;
            CHECK(AI::print_risks(&report, inputs).empty());
        }
    }
    SECTION("A calibration overhang without floating islands remains the user's call")
    {
        Fixture f;
        f.object->name = "overhang_test.stl";
        f.add(box(20, 20, 20));
        f.add(box(10, 10, 2, {20, 5, 16}));
        auto report = f.detect();
        CHECK(AI::feature_advice(report).test_piece);
        CHECK(AI::feature_advice(report).supports_needed);
        CHECK(AI::print_risks(&report, {}).empty());
        report.object_name = "shelf_latest.stl";
        const auto risks = AI::print_risks(&report, {});
        REQUIRE(risks.size() == 1);
        CHECK(risks.front().code == "supports_needed");
    }
    SECTION("A closed cavity is a risk while supports are on and nothing keeps them out of it")
    {
        Fixture f;
        f.add(box(20, 20, 20));
        auto sphere = make_sphere(4);
        sphere.translate(10, 10, 10);
        f.add(std::move(sphere), ModelVolumeType::NEGATIVE_VOLUME);
        const auto report = f.detect();
        const auto advice = AI::feature_advice(report);
        // The cavity is named whether or not supports are needed, since the user may turn them on.
        CHECK_FALSE(advice.supports_needed);
        CHECK(advice.cavities == std::vector<std::string>{"cavity-1"});
        CHECK(AI::open_cavities(report, *f.object, 0) == std::vector<std::string>{"cavity-1"});

        AI::RiskInputs inputs;
        inputs.open_cavities = AI::open_cavities(report, *f.object, 0);
        CHECK(AI::print_risks(&report, inputs).empty());
        inputs.supports_on = true;
        const auto risks   = AI::print_risks(&report, inputs);
        REQUIRE(codes(risks) == std::set<std::string>{"supports_in_cavity"});
        CHECK(risks[0].features == std::vector<std::string>{"cavity-1"});
        CHECK(AI::print_risks_json(risks)[0]["fix"] == "support_blockers");

        // A blocker that fills the cavity covers it; one elsewhere does not.
        f.add(box(2, 2, 2, {30, 30, 0}), ModelVolumeType::SUPPORT_BLOCKER);
        CHECK(AI::open_cavities(report, *f.object, 0) == std::vector<std::string>{"cavity-1"});
        f.add(box(9, 9, 9, {5.5, 5.5, 5.5}), ModelVolumeType::SUPPORT_BLOCKER);
        CHECK(AI::open_cavities(report, *f.object, 0).empty());
    }
}

namespace {
// A turned shape: the outline, as radius and height from the axis at the bottom to the axis at the
// top, swept around Z. sectors and the fineness of the outline set the triangle count.
indexed_triangle_set turned(const std::vector<Vec2d>& outline, int sectors, double step)
{
    std::vector<Vec2d> fine{outline.front()};
    for (size_t i = 1; i < outline.size(); ++i) {
        const int pieces = std::max(1, int(std::ceil((outline[i] - outline[i - 1]).norm() / step)));
        for (int k = 1; k <= pieces; ++k)
            fine.push_back(outline[i - 1] + (outline[i] - outline[i - 1]) * (double(k) / pieces));
    }
    indexed_triangle_set its;
    const int            rings = int(fine.size()) - 2;
    its.vertices.reserve(size_t(rings) * size_t(sectors) + 2);
    for (int k = 1; k <= rings; ++k)
        for (int s = 0; s < sectors; ++s) {
            const double a = 2. * PI * s / sectors;
            its.vertices.emplace_back(float(fine[k].x() * std::cos(a)), float(fine[k].x() * std::sin(a)), float(fine[k].y()));
        }
    const int bottom = int(its.vertices.size()), top = bottom + 1;
    its.vertices.emplace_back(0.f, 0.f, float(fine.front().y()));
    its.vertices.emplace_back(0.f, 0.f, float(fine.back().y()));
    auto at = [&](int ring, int s) { return ring * sectors + s % sectors; };
    its.indices.reserve(2 * size_t(rings) * size_t(sectors));
    for (int s = 0; s < sectors; ++s) {
        its.indices.emplace_back(bottom, at(0, s + 1), at(0, s));
        its.indices.emplace_back(top, at(rings - 1, s), at(rings - 1, s + 1));
        for (int k = 0; k + 1 < rings; ++k) {
            its.indices.emplace_back(at(k, s), at(k, s + 1), at(k + 1, s + 1));
            its.indices.emplace_back(at(k, s), at(k + 1, s + 1), at(k + 1, s));
        }
    }
    return its;
}

// A mushroom of about this many triangles: a stem of 6 mm radius, a level underside out to 25 mm at
// 20 mm height, and a dome over it. The underside needs supports however finely it is drawn.
indexed_triangle_set mushroom(size_t triangles)
{
    std::vector<Vec2d> outline{{0., 0.}, {6., 0.}, {6., 20.}, {25., 20.}};
    for (int i = 1; i <= 32; ++i)
        outline.emplace_back(25. * std::cos(PI / 2. * i / 32.), 20. + 25. * std::sin(PI / 2. * i / 32.));
    outline.back().x() = 0.;
    // Triangles about as long along the outline as around the axis at half the radius.
    const int sectors = std::max(16, int(std::sqrt(double(triangles) / 2.24)));
    return turned(outline, sectors, 2. * PI * 12. / sectors);
}
} // namespace

// Run with: ai_print_assistant_tests "[.timing]"
// Where the time goes as an object's triangle count grows, and that a very large object gets the
// advice the same shape gets when it is drawn with few triangles.
// Two layers of a round wall are never quite the same outline: what one has and the other lacks is a
// film far thinner than a line, on every layer. It is no surface, and it took most of the time when it
// was treated as one.
TEST_CASE("Assistant finds no thin plates on round walls", "[AIPrintAssistant][features]")
{
    auto fine = settings();
    fine.set_key_value("layer_height", new ConfigOptionFloat(0.08));
    fine.set_key_value("top_shell_layers", new ConfigOptionInt(9));
    fine.set_key_value("bottom_shell_layers", new ConfigOptionInt(7));
    for (const auto& config : {settings(), fine})
        for (size_t triangles : {size_t(3000), size_t(20000), size_t(120000)}) {
            Fixture f;
            f.add(TriangleMesh(mushroom(triangles)));
            const auto report = f.detect(config);
            INFO(triangles << " triangles, layers of " << report.params.layer_height << " mm");
            // The cap thins out to nothing at its rim, over a width no line fits in.
            CHECK(of(report, "thin_plate").empty());
            CHECK(of(report, "overhang").size() == 1);
        }
    // A plate that is thin is still found on a round piece: a disc of 0.6 mm under a column.
    Fixture f;
    f.add(make_cylinder(20., 0.6, PI / 180.));
    auto column = make_cylinder(4., 10., PI / 180.);
    column.translate(0.f, 0.f, 0.6f);
    f.add(std::move(column));
    const auto report = f.detect();
    const auto plates = of(report, "thin_plate");
    REQUIRE(plates.size() == 1);
    CHECK_THAT(plates.front()->measures.at("thinnest_mm").get<double>(), WithinAbs(0.6, 0.01));
    CHECK(plates.front()->box.max.x() <= 20.01);
}

TEST_CASE("Assistant feature detection keeps its advice on very large meshes", "[.timing]")
{
    auto read = [](indexed_triangle_set its, std::string& line, const DynamicPrintConfig& config = settings()) {
        Fixture f;
        f.add(TriangleMesh(std::move(its)));
        const auto began  = std::chrono::steady_clock::now();
        auto       report = f.detect(config);
        const auto total  = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        line = std::to_string(report.triangles) + " triangles: " + std::to_string(int(total)) + " ms";
        for (const auto& [stage, ms] : report.phase_ms)
            line += ", " + stage + " " + std::to_string(int(ms));
        line += "; " + std::to_string(report.features.size()) + " features, " + std::to_string(of(report, "thin_plate").size()) + " thin plates";
        // The advice is worked out again each time it is asked for, on the caller's thread.
        const auto asked  = std::chrono::steady_clock::now();
        const auto advice = AI::feature_advice(report);
        line += "; advice " + std::to_string(int(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - asked).count())) + " ms";
        return report;
    };
    std::string line;
    const auto  small  = read(mushroom(20000), line);
    const auto  advice = AI::feature_advice(small);
    WARN(line);
    REQUIRE(advice.supports_needed);
    REQUIRE(of(small, "overhang").size() == 1);
    const double underside = of(small, "overhang").front()->measures.value("area_mm2", 0.);
    REQUIRE(underside > 1000.);
    for (size_t triangles : {size_t(500000), size_t(1000000), size_t(2000000), size_t(5000000)}) {
        const auto report = read(mushroom(triangles), line);
        WARN(line);
        const auto large = AI::feature_advice(report);
        CHECK(large.supports_needed == advice.supports_needed);
        CHECK(large.because.size() == advice.because.size());
        CHECK(large.cavities.empty());
        REQUIRE(of(report, "overhang").size() == 1);
        CHECK_THAT(of(report, "overhang").front()->measures.value("area_mm2", 0.), WithinAbs(underside, 0.03 * underside));
        CHECK(of(report, "bed_contact").size() == of(small, "bed_contact").size());
        CHECK(of(report, "floating").size() == of(small, "floating").size());
    }
    // A fine profile, as a user's was: 0.08 mm layers and sixteen shell layers. The layers are two and a
    // half times as many, and the advice is the same.
    {
        auto fine = settings();
        fine.set_key_value("layer_height", new ConfigOptionFloat(0.08));
        fine.set_key_value("top_shell_layers", new ConfigOptionInt(9));
        fine.set_key_value("bottom_shell_layers", new ConfigOptionInt(7));
        for (size_t triangles : {size_t(20000), size_t(500000), size_t(2000000)}) {
            const auto report = read(mushroom(triangles), line, fine);
            WARN("0.08 mm layers, " << line);
            CHECK(AI::feature_advice(report).supports_needed);
            CHECK(of(report, "overhang").size() == 1);
        }
    }
    // Two parts that overlap, which is where every face is asked whether it lies inside the other.
    {
        Fixture f;
        f.add(TriangleMesh(turned({{0., 0.}, {6., 0.}, {6., 22.}, {0., 22.}}, 700, 0.06)));
        std::vector<Vec2d> cap{{0., 20.}, {25., 20.}};
        for (int i = 1; i <= 32; ++i)
            cap.emplace_back(25. * std::cos(PI / 2. * i / 32.), 20. + 25. * std::sin(PI / 2. * i / 32.));
        cap.back().x() = 0.;
        f.add(TriangleMesh(turned(cap, 700, 0.1)));
        const auto began  = std::chrono::steady_clock::now();
        const auto report = f.detect();
        line = "two parts, " + std::to_string(report.triangles) + " triangles: " +
               std::to_string(int(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count())) + " ms";
        for (const auto& [stage, ms] : report.phase_ms)
            line += ", " + stage + " " + std::to_string(int(ms));
        WARN(line);
        CHECK(AI::feature_advice(report).supports_needed);
    }
}
