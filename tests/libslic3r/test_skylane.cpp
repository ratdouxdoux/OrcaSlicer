#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include "libslic3r/GCode/SkyLanePacker.hpp"
#include "libslic3r/GCode/SkyLaneTower.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/GCodeWriter.hpp"
#include "libslic3r/PlaceholderParser.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Preset.hpp"
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>

using namespace Slic3r;
using Catch::Approx;

namespace {
PrintConfig configuration(size_t tools = 2)
{
    auto dynamic = DynamicPrintConfig::full_print_config();
    dynamic.set_num_extruders(tools);
    dynamic.set_num_filaments(tools);
    dynamic.set("enable_prime_tower", true);
    dynamic.set("enable_skylane", true);
    dynamic.set("single_extruder_multi_material", false);
    dynamic.set("enable_tower_interface_features", false);
    dynamic.set("prime_tower_width", 28.);
    dynamic.set("prime_volume", 38.);
    dynamic.set("prime_tower_brim_width", 5.);
    dynamic.set("skylane_max_dip", .4);
    dynamic.option<ConfigOptionPercent>("wipe_tower_extra_spacing")->value = 120.;
    dynamic.option<ConfigOptionFloats>("filament_diameter")->values.assign(tools, 1.75);
    // The geometry and colour fixtures use several colours of the same PLA.
    dynamic.option<ConfigOptionInts>("filament_adhesiveness_category")->values.assign(tools, 100);
    dynamic.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values.assign(tools, 10.);
    dynamic.option<ConfigOptionBools>("filament_multitool_ramming")->values.assign(tools, false);
    PrintConfig result;
    result.apply(dynamic, true);
    return result;
}

// Stock TCR markers, including the outgoing-tool section that SkyLane replaces.
WipeTower::ToolChangeResult visit(float z, float h, int old_tool, int new_tool, double width = 28.)
{
    WipeTower::ToolChangeResult t{};
    t.print_z        = z;
    t.layer_height   = h;
    t.initial_tool   = old_tool;
    t.new_tool       = new_tool;
    t.is_tool_change = old_tool != new_tool;
    t.start_pos = t.end_pos = t.tool_change_start_pos = Vec2f(.5f, .25f);
    t.gcode                                           = "; CP TOOLCHANGE START\n;TYPE:Prime tower\n; WIPE_TOWER_START\n"
                                                        ";HEIGHT:0.2\n;WIDTH:0.5\n; CP TOOLCHANGE UNLOAD\n"
                                                        "G1 X0.5 Y0.25\n[change_filament_gcode]\n; CP TOOLCHANGE WIPE\nG1 X" +
              std::to_string(width + .5) + " Y0.25 E1 F1200\n; WIPE_TOWER_END\n; CP TOOLCHANGE END\n";
    return t;
}

using Layers = std::vector<std::vector<WipeTower::ToolChangeResult>>;
Layers sequence(size_t layers, size_t changes, double width = 28.)
{
    Layers result(layers);
    int    tool = 0;
    for (size_t layer = 0; layer < layers; ++layer)
        for (size_t i = 0; i < changes; ++i) {
            result[layer].push_back(visit(float(.2 + .08 * layer), .08f, tool, 1 - tool, width));
            tool = 1 - tool;
        }
    return result;
}
} // namespace

TEST_CASE("SkyLane settings preserve the existing toggle and add source-pack controls", "[SkyLane][Config]")
{
    const auto defaults = DynamicPrintConfig::full_print_config();
    CHECK_FALSE(defaults.opt_bool("enable_skylane"));
    CHECK(defaults.opt_bool("skylane_profile_speeds"));
    CHECK(defaults.opt_float("skylane_ramp_volume") == 4.);
    const auto& keys = Preset::print_options();
    for (const auto* key : {"enable_skylane", "skylane_max_dip", "skylane_ramp_volume", "skylane_wall_height", "skylane_profile_speeds"}) {
        CHECK(std::find(keys.begin(), keys.end(), key) != keys.end());
        DynamicPrintConfig restored;
        restored.set_deserialize_strict(key, defaults.option(key)->serialize());
        CHECK(*restored.option(key) == *defaults.option(key));
    }
}

TEST_CASE("SkyLane preserves archive wall shapes with material bands", "[SkyLane][Geometry]")
{
    std::ifstream counts(std::string(TEST_DATA_DIR) + "/skylane/dragon_changes.txt");
    REQUIRE(counts.good());
    Layers nominal;
    size_t layer = 0, changes = 0;
    int    n, tool            = 0;
    while (counts >> n) {
        nominal.emplace_back();
        for (int i = 0; i < n; ++i) {
            nominal.back().push_back(visit(float(.25 + layer * .22), layer == 0 ? .25f : .22f, tool, 1 - tool));
            tool = 1 - tool;
            ++changes;
        }
        ++layer;
    }
    REQUIRE(changes == 395);
    auto config                                     = configuration();
    config.filament_multitool_ramming.values        = {true, true};
    config.filament_multitool_ramming_volume.values = {5., 5.};
    config.wipe_tower_extra_rib_length.value        = 8.;
    config.wipe_tower_rib_width.value               = 8.;
    config.wipe_tower_fillet_wall.value             = true;
    config.wipe_tower_wall_gap.value                = true;
    config.wipe_tower_cone_angle.value              = 60.;
    BoundingBoxf rectangle;
    for (auto wall : {WipeTowerWallType::wtwRectangle, WipeTowerWallType::wtwCone, WipeTowerWallType::wtwRib}) {
        config.wipe_tower_wall_type.value = wall;
        SkyLaneTower tower;
        Layers       local;
        auto         preview = nominal;
        REQUIRE(tower.plan(config, nominal, local, 5.f));
        CHECK(tower.depth() > 0.);
        CHECK(tower.depth() < 80.);
        tower.preview(preview, local);
        REQUIRE_FALSE(tower.outlines().empty());
        REQUIRE(tower.bounds().defined);
        const auto foundation = tower.outlines().find(.25f);
        REQUIRE(foundation != tower.outlines().end());
        const auto& base = foundation->second;
        REQUIRE(base.size() > 1);
        CHECK(base.front().is_closed());
        if (wall == WipeTowerWallType::wtwRectangle)
            rectangle = tower.bounds();
        else
            CHECK(tower.bounds().size().y() > rectangle.size().y());
        if (wall == WipeTowerWallType::wtwRib)
            CHECK(tower.bounds().size().x() > rectangle.size().x());
    }
}

TEST_CASE("SkyLane incremental lanes preserve volume and nozzle clearance", "[SkyLane][Packing]")
{
    SkyLane::Params p;
    p.width        = 20.;
    p.fill_density = .2;
    p.solid_base   = true;
    std::vector<SkyLane::Demand> demands;
    for (size_t layer = 0; layer < 40; ++layer)
        for (size_t change = 0; change < (layer % 7 == 0 ? 8 : 2); ++change)
            demands.push_back({float(.2 + .08 * layer), float(4 + (layer * 17 + change * 13) % 21), .08f, int(layer)});
    const auto plan = SkyLane::pack_min_depth(demands, p);
    REQUIRE(plan.ok);
    CHECK(plan.over_z == 0);
    CHECK(std::any_of(plan.passes.begin(), plan.passes.end(), [](const auto& pass) { return !pass.merged; }));
    CHECK(std::any_of(plan.passes.begin(), plan.passes.end(), [](const auto& pass) { return pass.merged; }));
    std::vector<double> volumes(demands.size(), 0.);
    bool                dipped = false;
    for (size_t i = 0; i < plan.passes.size(); ++i) {
        const auto& pass = plan.passes[i];
        REQUIRE(pass.owner >= 0);
        REQUIRE(size_t(pass.owner) < demands.size());
        CHECK(pass.h > 0.);
        CHECK(pass.h <= p.hmax + 1e-6);
        CHECK(pass.z_base + pass.h <= demands[pass.owner].z + 1e-6);
        if (pass.demand >= 0) {
            volumes.at(pass.demand) += p.width * (pass.y1 - pass.y0) * pass.h * pass.density;
            dipped |= pass.z_base + pass.h < demands[pass.owner].z - .01;
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& previous = plan.passes[j];
            if (previous.z_base + previous.h <= pass.z_base + pass.h + 1e-6)
                continue;
            const double gap       = std::max(pass.y0 - previous.y1, previous.y0 - pass.y1);
            const double clearance = p.r_tip - p.line_w / 2. +
                                     (previous.z_base + previous.h - pass.z_base - pass.h) * std::tan(p.cone_deg * M_PI / 180.);
            CHECK(gap + 1e-6 >= clearance);
        }
    }
    CHECK(dipped);
    for (size_t i = 0; i < demands.size(); ++i)
        CHECK(volumes[i] == Approx(demands[i].volume).margin(.001));
    p.max_pit = std::numeric_limits<double>::quiet_NaN();
    CHECK_THROWS_AS(SkyLane::pack(demands, 20., p), std::invalid_argument);
}

TEST_CASE("SkyLane avoids thin levelling passes when lanes merge", "[SkyLane][Packing]")
{
    SkyLane::Params p;
    p.width                = 20.;
    p.purge_density        = 1.;
    p.r_tip                = p.line_w / 2.;
    p.cone_deg             = 0.;
    p.solid_base           = true;
    p.unpurged_base_height = .2;
    p.catch_up             = 1.;

    SECTION("A 0.0261 mm height mismatch defers the merge")
    {
        SkyLane::Lanes             lanes(p, 20.);
        std::vector<SkyLane::Pass> passes;
        SkyLane::Demand            demand;
        demand.z       = .2f;
        demand.layer_h = .16f;
        demand.active  = 2;
        REQUIRE(lanes.place(demand, 0, passes));
        demand.z      = .36f;
        demand.volume = 13.22f;
        REQUIRE(lanes.place(demand, 1, passes));
        demand.volume = 8.f;
        REQUIRE(lanes.place(demand, 2, passes));
        REQUIRE(std::abs(lanes.heights()[0] - lanes.heights()[1]) == Approx(.0261).margin(.00001));

        passes.clear();
        demand.z              = .52f;
        demand.active         = 1;
        demand.volume         = 20.f;
        demand.ramming_volume = 5.f;
        demand.new_tool       = 1;
        REQUIRE(lanes.place(demand, 3, passes));
        CHECK_FALSE(lanes.merged());
        double ram = 0., purge = 0.;
        for (const auto& pass : passes) {
            CHECK(pass.h >= p.hmin - .0001);
            CHECK(pass.z_base + pass.h <= demand.z + .0001);
            if (pass.demand >= 0)
                (pass.ramming ? ram : purge) += p.width * (pass.y1 - pass.y0) * pass.h * pass.density;
        }
        CHECK(ram == Approx(5.));
        CHECK(purge == Approx(15.));

        // All lanes must still be carried during a deferred merge. A quiet
        // visit catches them up, allowing the following visit to merge normally.
        demand.volume = demand.ramming_volume = 0.f;
        demand.old_tool                       = demand.new_tool;
        demand.z                              = .68f;
        REQUIRE(lanes.place(demand, 4, passes));
        for (const double height : lanes.heights())
            CHECK(height == Approx(.68).margin(.0001));
        demand.z = .84f;
        REQUIRE(lanes.place(demand, 5, passes));
        CHECK(lanes.merged());
    }

    SECTION("A large mismatch is split evenly without a thin final remainder")
    {
        p.lanes   = 3;
        p.max_pit = 2.;
        SkyLane::Lanes             lanes(p, 30.);
        std::vector<SkyLane::Pass> passes;
        SkyLane::Demand            demand;
        demand.z       = .2f;
        demand.layer_h = .16f;
        demand.active  = 2; // The third lane stays at the base until the merge.
        REQUIRE(lanes.place(demand, 0, passes));
        for (const auto& point :
             std::vector<std::pair<float, float>>{{.5f, 40.f}, {.5f, 40.f}, {.8f, 60.f}, {.8f, 60.f}, {1.f, 25.22f}, {1.f, 25.22f}}) {
            demand.z      = point.first;
            demand.volume = point.second;
            REQUIRE(lanes.place(demand, 1, passes));
        }
        REQUIRE(lanes.heights()[0] == Approx(.8261).margin(.0001));
        REQUIRE(lanes.heights()[1] == Approx(.8261).margin(.0001));
        REQUIRE(lanes.heights()[2] == Approx(.2).margin(.0001));
        passes.clear();
        demand.z      = 1.f;
        demand.active = 1;
        demand.volume = 0.f;
        REQUIRE(lanes.place(demand, 2, passes));
        CHECK(lanes.merged());
        REQUIRE(passes.size() == 3);
        for (const auto& pass : passes) {
            CHECK(pass.demand < 0);
            CHECK(pass.h == Approx(.6261 / 3.).margin(.0001));
            CHECK(pass.h >= p.hmin);
            CHECK(pass.h <= p.hmax);
            CHECK(pass.z_base + pass.h <= demand.z);
        }
    }
}

TEST_CASE("SkyLane finishes an unpurged bed layer on its first visit", "[SkyLane][Geometry]")
{
    auto  cfg         = configuration();
    float bed         = .25f;
    bool  partitioned = false, first_layer_change = false, local_change = false;
    SECTION("Cube11 first layer") {}
    SECTION("Configured height is independent of the purge pass limit") { bed = .32f; }
    SECTION("Both adhesion regions get a foundation")
    {
        partitioned                               = true;
        cfg.filament_adhesiveness_category.values = {100, 300};
    }
    SECTION("A later tool change on the first layer still needs purge space") { first_layer_change = true; }
    SECTION("A Local-Z tool change counts even with no nominal tool change") { local_change = first_layer_change = true; }
    cfg.initial_layer_print_height.value = bed;
    cfg.prime_volume.value               = 12.;
    cfg.wipe_tower_wall_type.value       = WipeTowerWallType::wtwRib;
    auto empty                           = visit(bed, bed, 0, 0);
    empty.gcode                          = "; CP EMPTY GRID\n";
    Layers nominal{{empty}}, local(1);
    int    tool = 0;
    if (first_layer_change) {
        auto& changes = local_change ? local.front() : nominal.front();
        if (local_change) {
            changes.push_back(empty);
            nominal.front().clear();
        }
        changes.push_back(visit(bed, bed, 0, 1));
        tool = 1;
    } else
        nominal.front().push_back(empty); // another idle visit must not print the base twice
    for (int layer = 1; layer <= 12; ++layer) {
        nominal.push_back({visit(bed + .2f * layer, .2f, tool, 1 - tool)});
        tool = 1 - tool;
    }
    SkyLaneTower tower;
    REQUIRE(tower.plan(cfg, nominal, local, 5.f));
    tower.begin_emission();
    const auto        base = tower.place(empty);
    const std::string brim = "; WIPE_TOWER_BRIM_START";
    if (first_layer_change) {
        CHECK(base.gcode.find(brim) == std::string::npos);
        const auto changed = tower.place((local_change ? local : nominal).front().back());
        CHECK(changed.gcode.find("kind=purge") != std::string::npos);
        return;
    }
    REQUIRE(base.gcode.find(brim) != std::string::npos);
    const std::string fill  = "kind=fill";
    size_t            bands = 0;
    for (size_t at = 0; (at = base.gcode.find(fill, at)) != std::string::npos; at += fill.size())
        ++bands;
    CHECK(bands == (partitioned ? 2 : 1));
    for (const auto& e : base.extrusions)
        if (e.width > 0.) {
            CHECK(e.z == Approx(bed));
            CHECK(e.height == Approx(bed));
        }
    const auto idle = tower.place(empty);
    CHECK(std::none_of(idle.extrusions.begin(), idle.extrusions.end(), [](const auto& e) { return e.width > 0.; }));
    for (size_t layer = 1; layer < nominal.size(); ++layer) {
        const auto next = tower.place(nominal[layer].front());
        CHECK(next.gcode.find(brim) == std::string::npos);
        for (const auto& e : next.extrusions)
            if (e.width > 0.)
                CHECK(e.z > bed + 1e-4f);
    }
}

TEST_CASE("SkyLane ramps purge before the wall and resets cleanly between exports", "[SkyLane][GCode]")
{
    auto config                         = configuration();
    config.prime_volume.value           = 15.;
    config.skylane_ramp_volume.value    = 7.;
    config.wipe_tower_wall_type.value   = WipeTowerWallType::wtwRectangle;
    config.prime_tower_brim_width.value = 0.;
    double flow_limit                   = 10.;
    SECTION("Normal flow") {}
    SECTION("Low-flow filament with brim")
    {
        flow_limit                                  = 2.5;
        config.filament_max_volumetric_speed.values = {flow_limit, flow_limit};
        config.prime_tower_brim_width.value         = 5.;
    }
    auto nominal = sequence(8, 3);
    // This fork's stock main block has no UNLOAD marker; unloading is a sidecar.
    for (auto& layer : nominal)
        for (auto& t : layer) {
            const std::string marker = "; CP TOOLCHANGE UNLOAD\n";
            t.gcode.erase(t.gcode.find(marker), marker.size());
            t.nozzle_change_result.gcode = "G1 X999 Y999 E99\n";
        }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, float(config.prime_tower_brim_width.value)));
    const double area = M_PI * 1.75 * 1.75 / 4.;
    std::string  first_export;
    for (int repetition = 0; repetition < 2; ++repetition) {
        tower.begin_emission();
        std::string output;
        for (const auto& layer : nominal)
            for (const auto& original : layer) {
                const auto t = tower.place(original);
                output += t.gcode;
                PlaceholderParser parser;
                parser.set("change_filament_gcode", std::string("; change\n"));
                GCodeReader reader;
                reader.apply_config(config);
                reader.x()    = t.start_pos.x();
                reader.y()    = t.start_pos.y();
                double volume = 0.;
                reader.parse_buffer(parser.process(t.gcode), [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                    if (line.extruding(state) && line.dist_XY(state) > 1e-6) {
                        CHECK(state.z() <= original.print_z + 1e-5);
                        const double v    = line.dist_E(state) * area;
                        const double flow = v / line.dist_XY(state) * (line.has_f() ? line.f() : state.f()) / 60.;
                        CHECK(flow <= flow_limit + .03);
                        volume += v;
                    }
                    if (original.print_z == nominal[0][0].print_z && original.initial_tool == 0 && line.raw() == "; SKYLANE WALL")
                        CHECK(volume >= 7. - .01);
                });
                CHECK(volume >= 15. - .05);
                CHECK(reader.z() == Approx(t.skylane_exit_z).margin(.001));
                CHECK(t.skylane_safe_z >= reader.z() + .199);
                CHECK(t.nozzle_change_result.gcode.empty());
                CHECK(t.gcode.find("X999") == std::string::npos);
            }
        if (repetition == 0)
            first_export = output;
        else
            CHECK(output == first_export);
    }
    // An unexpected repeated visit must fail explicitly once the available height is consumed.
    tower.begin_emission();
    bool rejected = false;
    for (int i = 0; i < 100 && !rejected; ++i) {
        try {
            tower.place(nominal[0][0]);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
    }
    CHECK(rejected);
}

TEST_CASE("SkyLane emits rib supports when merged cells split into independent lanes", "[SkyLane][Lanes]")
{
    auto config                                     = configuration(3);
    config.prime_tower_width.value                  = 20.;
    config.prime_volume.value                       = 4.;
    config.wipe_tower_extra_spacing.value           = 105.;
    config.filament_multitool_ramming.values        = {true, true, true};
    config.filament_multitool_ramming_volume.values = {0., 7., 14.};
    config.wipe_tower_wall_type.value               = WipeTowerWallType::wtwRib;
    config.wipe_tower_extra_rib_length.value        = 8.;
    config.wipe_tower_rib_width.value               = 8.;
    Layers nominal(40);
    int    tool = 0;
    for (size_t layer = 0; layer < nominal.size(); ++layer)
        for (size_t change = 0; change < (layer % 7 == 0 ? 8 : 2); ++change) {
            nominal[layer].push_back(visit(float(.2 + .08 * layer), .08f, tool, (tool + 1) % 3, 20.));
            tool = (tool + 1) % 3;
        }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    tower.begin_emission();
    bool raised_ribs = false, rammed = false;
    for (const auto& layer : nominal)
        for (const auto& original : layer) {
            const auto t = tower.place(original);
            raised_ribs |= t.gcode.find("; SKYLANE rib") != std::string::npos;
            rammed |= t.skylane_ram;
            REQUIRE_FALSE(t.extrusions.empty());
            for (const auto& e : t.extrusions)
                if (e.width > 0.)
                    CHECK(e.z <= original.print_z + .001f);
            CHECK(t.skylane_safe_z >= t.skylane_z + .199f);
        }
    CHECK(raised_ribs);
    CHECK(rammed);
}

TEST_CASE("SkyLane keeps the reported four-colour sequence in contiguous planar bands", "[SkyLane][Colours]")
{
    std::ifstream input(std::string(TEST_DATA_DIR) + "/skylane/colour_visits.txt");
    REQUIRE(input.good());
    Layers nominal(1);
    auto   base = visit(.2f, .2f, 0, 0, 32.);
    base.gcode  = "; CP EMPTY GRID\n";
    nominal.front().push_back(base);
    float  z;
    int    old_tool, new_tool;
    size_t changes = 0;
    while (input >> z >> old_tool >> new_tool) {
        if (nominal.back().front().print_z != z)
            nominal.emplace_back();
        nominal.back().push_back(visit(z, .08f, old_tool, new_tool, 32.));
        ++changes;
    }
    REQUIRE(changes == 510);
    auto config                    = configuration(4);
    config.prime_tower_width.value = 30.;
    config.prime_volume.value      = 18.;
    config.filament_multitool_ramming.values.assign(4, true);
    config.filament_multitool_ramming_volume.values.assign(4, 5.);
    config.filament_multitool_ramming_flow.values.assign(4, 25.);
    config.filament_max_volumetric_speed.values.assign(4, 15.);
    SECTION("Equal ramming volumes") {}
    SECTION("Reported asymmetric black filament")
    {
        config.filament_multitool_ramming_volume.values[2] = .5;
        config.filament_multitool_ramming_flow.values[2]   = 20.;
        config.filament_max_volumetric_speed.values[2]     = 12.;
    }
    config.initial_layer_speed.values        = {50.};
    config.wipe_tower_max_purge_speed.value  = 90.;
    config.wipe_tower_extra_rib_length.value = 8.;
    config.wipe_tower_rib_width.value        = 8.;
    config.wipe_tower_fillet_wall.value      = true;
    config.wipe_tower_wall_gap.value         = true;
    config.wipe_tower_cone_angle.value       = 60.;
    const double area                        = M_PI * 1.75 * 1.75 / 4.;
    for (auto wall_type : {WipeTowerWallType::wtwRectangle, WipeTowerWallType::wtwRib, WipeTowerWallType::wtwCone}) {
        CAPTURE(int(wall_type));
        config.wipe_tower_wall_type.value = wall_type;
        SkyLaneTower tower;
        REQUIRE(tower.plan(config, nominal, {}, 5.f));
        if (wall_type == WipeTowerWallType::wtwRib) {
            auto   preview = nominal;
            Layers local;
            tower.preview(preview, local);
        }
        tower.begin_emission();
        struct Band
        {
            double low, high;
            int    tool;
        };
        std::map<long, std::vector<Band>> planes;
        std::map<long, std::set<int>>     wall_tools;
        std::map<long, double>            wall_lengths;
        size_t                            walls = 0, purges = 0, adjacent_moves = 0;
        double                            travel_length      = 0.;
        double                            highest_deposition = 0.;
        for (const auto& layer : nominal)
            for (const auto& original : layer) {
                const auto        t       = tower.place(original);
                bool              is_wall = false, in_band = false, merged = false, incoming = false, recorded = false;
                bool              adjacent_entry         = false;
                bool              deposited_after_switch = false;
                std::string       kind;
                int               band_tool = -1;
                double            low = 0., high = 0., cell0 = 0., cell1 = 0., ram_volume = 0., purge_volume = 0.;
                PlaceholderParser parser;
                const std::string change = "T" + std::to_string(original.new_tool);
                parser.set("change_filament_gcode", change);
                GCodeReader reader;
                reader.apply_config(config);
                reader.x() = t.start_pos.x();
                reader.y() = t.start_pos.y();
                reader.parse_buffer(parser.process(t.gcode), [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                    const std::string raw = line.raw();
                    if (raw == change)
                        incoming = true;
                    if (raw == "; SKYLANE adjacent band travel") {
                        CHECK((!incoming || deposited_after_switch));
                        adjacent_entry = true;
                    }
                    if (raw == "; SKYLANE BAND_END")
                        in_band = false;
                    if (raw == "; SKYLANE WALL") {
                        is_wall = true;
                        ++walls;
                    }
                    if (raw == "; SKYLANE WALL_END")
                        is_wall = false;
                    if (raw.rfind("; SKYLANE BAND ", 0) == 0) {
                        std::istringstream fields(raw.substr(15));
                        std::string        field;
                        while (fields >> field) {
                            const auto eq  = field.find('=');
                            const auto key = field.substr(0, eq), value = field.substr(eq + 1);
                            if (key == "tool")
                                band_tool = std::stoi(value);
                            if (key == "kind")
                                kind = value;
                            if (key == "y0")
                                low = std::stod(value);
                            if (key == "y1")
                                high = std::stod(value);
                            if (key == "merged")
                                merged = std::stoi(value) != 0;
                            if (key == "cell0")
                                cell0 = std::stod(value);
                            if (key == "cell1")
                                cell1 = std::stod(value);
                        }
                        in_band  = true;
                        recorded = false;
                    }
                    if (line.travel() && line.dist_XY(state) > 1e-6) {
                        travel_length += line.dist_XY(state);
                        if (adjacent_entry) {
                            CHECK(merged);
                            CHECK(line.dist_Z(state) == Approx(0.).margin(.001));
                            CHECK(state.y() >= low - .001);
                            CHECK(state.y() <= high + .001);
                            CHECK(state.y() + line.dist_Y(state) >= low - .001);
                            CHECK(state.y() + line.dist_Y(state) <= high + .001);
                            ++adjacent_moves;
                            adjacent_entry = false;
                        }
                    }
                    if (!line.extruding(state) || line.dist_XY(state) <= 1e-6)
                        return;
                    if (incoming)
                        deposited_after_switch = true;
                    highest_deposition = std::max(highest_deposition, double(state.z()));
                    CHECK(state.z() <= original.print_z + .001);
                    if (!in_band)
                        return; // brim / base supports
                    CHECK(band_tool == (incoming ? original.new_tool : original.initial_tool));
                    if (is_wall) {
                        const long height = std::lround(state.z() * 10000.);
                        wall_tools[height].insert(band_tool);
                        wall_lengths[height] += line.dist_XY(state);
                        if (wall_type == WipeTowerWallType::wtwRib)
                            return; // one whole outline, independent of the interior bands
                        if (low > cell0 + .001) {
                            CHECK(state.y() >= low - .001);
                            CHECK(state.y() + line.dist_Y(state) >= low - .001);
                        }
                        if (high < cell1 - .001) {
                            CHECK(state.y() <= high + .001);
                            CHECK(state.y() + line.dist_Y(state) <= high + .001);
                        }
                        return;
                    }
                    const double volume = line.dist_E(state) * area;
                    if (kind == "ram") {
                        CHECK_FALSE(incoming);
                        ram_volume += volume;
                    } else if (kind == "purge") {
                        CHECK(incoming);
                        purge_volume += volume;
                        ++purges;
                    }
                    if (merged && !recorded) {
                        planes[std::lround(state.z() * 10000.)].push_back({low, high, band_tool});
                        recorded = true;
                    }
                    if (merged && kind != "fill") {
                        // The tool switch cannot bisect a row, or send the ram
                        // to the far side of the next colour's band.
                        CHECK(line.dist_Y(state) == Approx(0.).margin(.001));
                        CHECK(state.y() >= low - .001);
                        CHECK(state.y() <= high + .001);
                    }
                });
                CHECK(t.skylane_safe_z >= highest_deposition + .199);
                if (original.is_tool_change) {
                    CHECK(ram_volume == Approx(config.filament_multitool_ramming_volume.values[original.initial_tool]).margin(.01));
                    CHECK(purge_volume == Approx(18.).margin(.01));
                }
            }
        if (wall_type == WipeTowerWallType::wtwRib) {
            REQUIRE(wall_tools.size() > 20);
            CHECK(walls == wall_tools.size());
            for (const auto& [height, tools] : wall_tools) {
                CAPTURE(height);
                CHECK(tools.size() == 1);
                const auto outline = std::find_if(tower.outlines().begin(), tower.outlines().end(),
                                                  [&](const auto& entry) { return std::lround(entry.first * 10000.) == height; });
                REQUIRE(outline != tower.outlines().end());
                REQUIRE_FALSE(outline->second.empty());
                const double perimeter = unscale<double>(outline->second.front().length());
                // Every arm is present exactly once; the intentional wall gap
                // removes at most 2.5 line widths from the recorded outline.
                CHECK(wall_lengths[height] >= perimeter - 1.3);
                CHECK(wall_lengths[height] <= perimeter + .05);
            }
        } else {
            CHECK(walls > 510);
            // Same-tool neighbours still use level entries. The first band
            // after a tool change now needs its own approach from clearance.
            CHECK(adjacent_moves > 0);
        }
        CHECK(purges > 510);
        CHECK(planes.size() > 20);
        CAPTURE(travel_length);
        // Budget the complete internal traversal, not just purge extrusion:
        // emitting both side walls after every band formerly exceeded 60 m.
        CHECK(travel_length < 45000.);
        for (auto& [height, bands] : planes) {
            CAPTURE(height);
            std::sort(bands.begin(), bands.end(), [](const Band& a, const Band& b) { return a.low < b.low; });
            std::set<int> colours;
            int           previous = -1;
            double        end      = -1.;
            for (const auto& band : bands) {
                CAPTURE(band.low, band.high, band.tool);
                CHECK(band.low >= end - .001);
                end = band.high;
                if (band.tool != previous) {
                    CHECK(colours.insert(band.tool).second);
                    previous = band.tool;
                }
            }
        }
    }
}

TEST_CASE("SkyLane allocates small ramming volumes and zero-prime visits without recolouring support", "[SkyLane][Packing][Colours]")
{
    SkyLane::Params p;
    p.width         = 30.;
    p.lanes         = 4;
    p.fill_density  = .2;
    p.purge_density = 1. / 1.2;
    p.solid_base    = true;
    double prime    = 18.;
    SECTION("Small outgoing ram") {}
    SECTION("No incoming prime") { prime = 0.; }
    const double                 ram[] = {0., .05, 7.};
    std::vector<SkyLane::Demand> demands;
    size_t                       tool = 0;
    for (int layer = 0; layer < 30; ++layer)
        for (int i = 0; i < 3; ++i) {
            SkyLane::Demand d;
            d.z              = float(.2 + .12 * layer);
            d.layer_h        = .12f;
            d.layer          = layer;
            d.old_tool       = tool;
            d.new_tool       = (tool + 1) % 3;
            d.ramming_volume = float(ram[tool]);
            d.volume         = float(prime + ram[tool]);
            demands.push_back(d);
            tool = d.new_tool;
        }
    const auto plan = SkyLane::pack_min_depth(demands, p);
    REQUIRE(plan.ok);
    REQUIRE(plan.over_z == 0);
    std::vector<double> ramming(demands.size(), 0.), purging(demands.size(), 0.);
    std::set<int>       switched;
    for (const auto& pass : plan.passes) {
        const auto& d = demands.at(pass.owner);
        CHECK(pass.z_base + pass.h <= d.z + 1e-6);
        if (pass.tool == d.new_tool)
            switched.insert(pass.owner);
        else {
            CHECK(pass.tool == d.old_tool);
            CHECK(switched.count(pass.owner) == 0);
        }
        if (pass.demand >= 0) {
            CHECK(pass.tool == (pass.ramming ? d.old_tool : d.new_tool));
            (pass.ramming ? ramming : purging).at(pass.owner) += p.width * (pass.y1 - pass.y0) * pass.h * pass.density;
        }
    }
    for (size_t i = 0; i < demands.size(); ++i) {
        CAPTURE(i);
        CHECK(ramming[i] == Approx(demands[i].ramming_volume).margin(.001));
        CHECK(purging[i] == Approx(prime).margin(.001));
    }
}

TEST_CASE("SkyLane lets the first colour return at the same height without creating an island", "[SkyLane][Packing][Colours]")
{
    SkyLane::Params p;
    p.width         = 30.;
    p.purge_density = 1. / 1.2;
    SkyLane::Lanes             lanes(p, 30.);
    std::vector<SkyLane::Pass> passes;
    for (size_t tool = 0; tool < 4; ++tool) {
        SkyLane::Demand d;
        d.z              = .2f;
        d.layer_h        = .08f;
        d.active         = 1;
        d.old_tool       = tool;
        d.new_tool       = (tool + 1) % 4;
        d.ramming_volume = 2.f;
        d.volume         = 10.f;
        REQUIRE(lanes.place(d, int(tool), passes));
    }
    // Four switches fit on one plane; the returning T0 joins its first ram
    // at the far end instead of forcing another thin tower layer.
    REQUIRE(passes.size() == 8);
    std::vector<SkyLane::Pass> first_tool;
    for (const auto& pass : passes) {
        CHECK(pass.z_base + pass.h == Approx(.2).margin(1e-6));
        if (pass.tool == 0)
            first_tool.push_back(pass);
    }
    REQUIRE(first_tool.size() == 2);
    CHECK(first_tool.front().y0 == Approx(first_tool.back().y1).margin(1e-6));
    CHECK(first_tool.front().y1 == Approx(30.));
}

TEST_CASE("SkyLane exports permanent adhesion blocks for interleaved materials", "[SkyLane][Materials]")
{
    auto config                                  = configuration(5);
    config.filament_adhesiveness_category.values = {100, 300, 100, 300, 999};
    config.filament_multitool_ramming.values.assign(5, true);
    config.filament_multitool_ramming_volume.values = {5., .5, 0., 4., 0.};
    config.prime_volume.value                       = 18.;
    config.wipe_tower_wall_type.value               = WipeTowerWallType::wtwRib;
    Layers nominal(24);
    int    tool = 0;
    for (size_t layer = 0; layer < nominal.size(); ++layer) {
        const std::vector<int> tools = (layer >= 7 && layer < 14) || layer > 20 ? std::vector<int>{2, 0} :
                                       layer % 2                                ? std::vector<int>{1, 2, 3, 0} :
                                                                                  std::vector<int>{2, 1, 3, 0};
        for (int next : tools) {
            nominal[layer].push_back(visit(float(.2 + .12 * layer), .12f, tool, next));
            tool = next;
        }
    }
    std::string packing = "shared rounds within each category";
    SECTION("Nominal layers") {}
    SECTION("A lower sublayer follows a purge at first-layer height")
    {
        // The first PLA round opens at .20 mm. Later changes on a lower
        // sublayer require spare lanes in the same permanent regions.
        for (size_t i = 1; i < nominal.front().size(); ++i)
            nominal.front()[i].print_z = .12f;
        packing = "independent lanes within each category";
    }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    tower.begin_emission();
    const double  area    = M_PI * 1.75 * 1.75 / 4.;
    double        max_pla = -1e6, min_petg = 1e6;
    std::set<int> purging_tools;
    for (size_t layer = 0; layer < nominal.size(); ++layer) {
        const bool both_available = layer < 7 || (layer >= 14 && layer <= 20);
        for (const auto& original : nominal[layer]) {
            const auto placed = tower.place(original);
            if (layer == 0 && &original == &nominal.front().front())
                CHECK(placed.gcode.find("; SKYLANE material packing: " + packing) != std::string::npos);
            PlaceholderParser parser;
            const std::string change = "T" + std::to_string(original.new_tool);
            parser.set("change_filament_gcode", change);
            GCodeReader reader;
            reader.apply_config(config);
            reader.x()         = placed.start_pos.x();
            reader.y()         = placed.start_pos.y();
            int         active = original.initial_tool, changes = 0;
            std::string kind;
            double      purge = 0., ram = 0.;
            reader.parse_buffer(parser.process(placed.gcode), [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                const auto raw = line.raw();
                if (raw == change) {
                    active = original.new_tool;
                    ++changes;
                }
                if (raw.rfind("; SKYLANE BAND ", 0) == 0) {
                    const auto start = raw.find("kind=") + 5;
                    kind             = raw.substr(start, raw.find(' ', start) - start);
                }
                if (raw == "; SKYLANE BAND_END")
                    kind.clear();
                if (kind.empty() || !line.extruding(state) || line.dist_XY(state) <= 1e-6)
                    return;
                CHECK(state.z() <= original.print_z + .001);
                CHECK(state.z() >= original.print_z - config.skylane_max_dip.value - .001);
                if (kind == "ram") {
                    CHECK(changes == 0);
                    ram += line.dist_E(state) * area;
                } else if (kind == "purge") {
                    CHECK(changes == 1);
                    purge += line.dist_E(state) * area;
                    purging_tools.insert(active);
                } else if (!both_available)
                    return; // an absent category can receive structural support
                const double y0 = state.y(), y1 = y0 + line.dist_Y(state);
                if (active == 0 || active == 2)
                    max_pla = std::max({max_pla, y0, y1});
                else
                    min_petg = std::min({min_petg, y0, y1});
            });
            CHECK(changes == 1);
            CHECK(purge == Approx(18.).margin(.01));
            CHECK(ram == Approx(config.filament_multitool_ramming_volume.values[original.initial_tool]).margin(.01));
        }
    }
    REQUIRE(purging_tools.size() == 4);
    // Check actual nozzle coordinates against a single boundary for the entire print.
    CHECK(max_pla + .49 < min_petg);
}

TEST_CASE("A partitioned SkyLane fence uses supported passes up to its chosen height", "[SkyLane][Materials]")
{
    auto config                                  = configuration();
    config.filament_adhesiveness_category.values = {400, 500};
    config.prime_volume.value                    = 12.;
    config.wipe_tower_wall_type.value            = WipeTowerWallType::wtwRib;
    config.wipe_tower_extra_rib_length.value     = 2.;
    const Layers nominal                         = sequence(64, 2);
    const double tower_top                       = nominal.back().front().print_z;
    double       expected_top                    = tower_top;
    SECTION("Full-height fence") {}
    SECTION("Fence stops between two object layers")
    {
        expected_top                     = 2.37;
        config.skylane_wall_height.value = expected_top;
    }
    SECTION("Fast-shrinking ribs need shorter fence steps") { config.wipe_tower_extra_rib_length.value = 12.; }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    tower.begin_emission();
    double last_z = nominal.front().front().print_z;
    size_t rings  = 0;
    for (const auto& layer : nominal)
        for (const auto& visit : layer) {
            auto        result = tower.place(visit);
            bool        fence  = false;
            double      height = 0.;
            GCodeReader reader;
            reader.apply_config(config);
            reader.parse_buffer(result.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                const auto raw = line.raw();
                if (raw == "; SKYLANE base wall")
                    fence = true;
                if (raw == "; WIPE_TOWER_END")
                    fence = false;
                if (!fence)
                    return;
                if (raw.rfind(";HEIGHT:", 0) == 0)
                    height = std::stod(raw.substr(8));
                if (!line.extruding(state) || line.dist_XY(state) <= 1e-6 || std::abs(state.z() - last_z) < .001)
                    return;
                REQUIRE(state.z() <= visit.print_z + .001);
                CHECK(state.z() - last_z == Approx(height).margin(.001));
                CHECK(height >= .04 - .001);
                CHECK(height <= .30 + .001);
                CHECK(height * config.wipe_tower_extra_rib_length.value / tower_top <= .25 + .001);
                last_z = state.z();
                ++rings;
            });
        }
    CHECK(last_z == Approx(expected_top).margin(.001));
    CHECK(rings > 0);
    CHECK(rings < nominal.size() - 1);
}

TEST_CASE("Dips and purge rows clear previously printed rib corners", "[SkyLane][Geometry]")
{
    auto config                                     = configuration(4);
    config.filament_adhesiveness_category.values    = {100, 300, 100, 300};
    config.filament_multitool_ramming.values        = {true, true, true, true};
    config.filament_multitool_ramming_volume.values = {5., .5, 0., 4.};
    config.prime_volume.value                       = 18.;
    config.wipe_tower_wall_type.value               = WipeTowerWallType::wtwRib;
    config.wipe_tower_extra_rib_length.value        = 2.;
    config.wipe_tower_rib_width.value               = 8.;
    SECTION("Filleted corners") { config.wipe_tower_fillet_wall.value = true; }
    SECTION("Sharp corners") { config.wipe_tower_fillet_wall.value = false; }
    Layers nominal(55);
    int    tool = 0;
    for (size_t layer = 0; layer < nominal.size(); ++layer) {
        int                    n     = 0;
        const std::vector<int> order = layer % 2 ? std::vector<int>{1, 2, 3, 0} : std::vector<int>{2, 1, 3, 0};
        for (int next : order) {
            const float z = float(.2 + .12 * layer - (layer == 0 && n++ > 0 ? .08 : 0.));
            nominal[layer].push_back(visit(z, .12f, tool, next));
            tool = next;
        }
    }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    tower.begin_emission();
    std::map<double, Linesf> ribs;
    int                      checked = 0;
    double                   worst   = std::numeric_limits<double>::infinity();
    std::string              worst_move;
    auto                     check_move = [&](const Linef& move, double z, const std::string& source) {
        for (auto it = ribs.upper_bound(z + .001); it != ribs.end(); ++it) {
            const double required = .25 + .5 + (it->first - z) * std::tan(40. * M_PI / 180.);
            for (const Linef& edge : it->second) {
                auto side = [](const Linef& l, const Vec2d& p) {
                    return (l.b.x() - l.a.x()) * (p.y() - l.a.y()) - (l.b.y() - l.a.y()) * (p.x() - l.a.x());
                };
                const bool   cross = side(move, edge.a) * side(move, edge.b) < 0. && side(edge, move.a) * side(edge, move.b) < 0.;
                const double distance = cross ? 0. :
                                                                    std::min({line_alg::distance_to(edge, move.a), line_alg::distance_to(edge, move.b),
                                                          line_alg::distance_to(move, edge.a), line_alg::distance_to(move, edge.b)});
                if (distance - required < worst) {
                    worst = distance - required;
                    std::ostringstream detail;
                    detail << source << " Z=" << z << " move=" << move.a.transpose() << " to " << move.b.transpose()
                           << " rib Z=" << it->first << " from " << edge.a.transpose() << " to " << edge.b.transpose();
                    worst_move = detail.str();
                }
            }
            ++checked;
        }
    };
    for (const auto& layer : nominal)
        for (const auto& original : layer) {
            const auto result = tower.place(original);
            check_move(Linef(result.start_pos.cast<double>(), result.start_pos.cast<double>()), result.skylane_z, "tool entry");
            check_move(Linef(result.tool_change_start_pos.cast<double>(), result.tool_change_start_pos.cast<double>()),
                       result.skylane_change_z, "tool departure");
            bool        fence = false, band = false;
            GCodeReader reader;
            reader.apply_config(config);
            reader.x() = result.start_pos.x();
            reader.y() = result.start_pos.y();
            reader.z() = result.skylane_z;
            reader.parse_buffer(result.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                if (line.raw() == "[change_filament_gcode]")
                    state.z() = result.skylane_safe_z; // minimum clearance supplied by the integration
                if (line.raw() == "; SKYLANE base wall" || line.raw() == "; SKYLANE rib")
                    fence = true;
                if (line.raw() == "; WIPE_TOWER_END")
                    fence = false;
                if (line.raw().rfind("; SKYLANE BAND ", 0) == 0)
                    band = true;
                if (line.raw() == "; SKYLANE BAND_END")
                    band = false;
                if (!line.cmd_is("G1"))
                    return;
                const Linef move({state.x(), state.y()}, {line.new_X(state), line.new_Y(state)});
                if (fence && line.extruding(state) && line.dist_XY(state) > .001)
                    ribs[state.z()].push_back(move);
                if (band && (line.dist_Z(state) < 0. || line.dist_XY(state) > .001))
                    check_move(move, line.new_Z(state), line.raw());
            });
        }
    REQUIRE(checked > 0);
    INFO(worst_move);
    CHECK(worst >= 0.);
}

TEST_CASE("SkyLane uses long purge rows over dense support and crosses sparse support", "[SkyLane][GCode][Support]")
{
    auto config                             = configuration(4);
    config.prime_tower_width.value          = 30.;
    config.prime_volume.value               = 15.;
    config.initial_layer_print_height.value = .2;
    config.skylane_ramp_volume.value        = 0.;
    config.filament_multitool_ramming.values.assign(4, true);
    config.filament_multitool_ramming_volume.values.assign(4, 5.);
    bool sparse = false;
    SECTION("Dense purge foundation") {}
    SECTION("Widely spaced purge foundation")
    {
        sparse                                = true;
        config.wipe_tower_extra_spacing.value = 300.;
    }
    Layers nominal(24);
    auto   base = visit(.2f, .2f, 0, 0, 32.);
    base.gcode  = "; CP EMPTY GRID\n";
    nominal[0].push_back(base);
    int tool = 0;
    for (size_t layer = 1; layer < nominal.size(); ++layer)
        for (int change = 0; change < 6; ++change) {
            nominal[layer].push_back(visit(float(.2 + .16 * layer), .16f, tool, (tool + 1) % 4, 32.));
            tool = (tool + 1) % 4;
        }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    std::string first_export;
    for (int replay = 0; replay < 2; ++replay) {
        tower.begin_emission();
        std::string output;
        int         long_rows = 0, short_rows = 0;
        for (const auto& layer : nominal)
            for (const auto& original : layer) {
                const auto result = tower.place(original);
                output += result.gcode;
                bool        purge = false, lane = false, wall = false;
                double      volume = 0.;
                GCodeReader reader;
                reader.apply_config(config);
                reader.x() = result.start_pos.x();
                reader.y() = result.start_pos.y();
                reader.z() = result.skylane_z;
                reader.parse_buffer(result.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                    const auto raw = line.raw();
                    if (raw.find("; SKYLANE BAND ") == 0) {
                        purge = raw.find("kind=fill") == std::string::npos;
                        lane  = raw.find("merged=0") != std::string::npos;
                    }
                    if (raw == "; SKYLANE BAND_END")
                        purge = false;
                    if (raw == "; SKYLANE WALL")
                        wall = true;
                    if (raw == "; SKYLANE WALL_END")
                        wall = false;
                    if (!purge || wall || !line.extruding(state) || line.dist_XY(state) < .001)
                        return;
                    volume += line.dist_E(state) * M_PI * 1.75 * 1.75 / 4.;
                    if (lane && original.print_z > 1.) {
                        long_rows += std::abs(line.dist_X(state)) > 20. && std::abs(line.dist_Y(state)) < .001;
                        short_rows += std::abs(line.dist_Y(state)) > .001 && std::abs(line.dist_X(state)) < .001;
                    }
                });
                if (original.is_tool_change)
                    CHECK(volume == Approx(20.).margin(.03));
            }
        INFO("long rows=" << long_rows << ", short rows=" << short_rows);
        CHECK(long_rows > 100);
        if (sparse)
            CHECK(short_rows > 100);
        else
            CHECK(short_rows < long_rows / 4);
        if (replay == 0)
            first_export = std::move(output);
        else
            CHECK(output == first_export);
    }
}

TEST_CASE("SkyLane fits long transition rows to the printed foundation", "[SkyLane][GCode][Support]")
{
    auto config                             = configuration(4);
    config.prime_tower_width.value          = 30.;
    config.prime_volume.value               = 15.;
    config.initial_layer_print_height.value = .2;
    config.skylane_ramp_volume.value        = 0.;
    config.filament_multitool_ramming.values.assign(4, true);
    config.filament_multitool_ramming_volume.values.assign(4, 5.);
    config.wipe_tower_wall_type.value = WipeTowerWallType::wtwRectangle;
    SECTION("Rectangle") {}
    SECTION("Rounded ribs")
    {
        config.wipe_tower_wall_type.value        = WipeTowerWallType::wtwRib;
        config.wipe_tower_extra_rib_length.value = 8.;
        config.wipe_tower_rib_width.value        = 8.;
        config.wipe_tower_fillet_wall.value      = true;
    }
    // Busy and quiet stretches reproduce the shared-cell-to-lane transitions
    // that previously emitted 55 short strokes over a dense, narrower raster.
    std::ifstream fixture(std::string(TEST_DATA_DIR) + "/skylane/cubeedge_changes.txt");
    REQUIRE(fixture.good());
    Layers nominal;
    int    current_tool = 0;
    for (std::string line; std::getline(fixture, line);) {
        std::istringstream input(line);
        float              z;
        REQUIRE(bool(input >> z));
        nominal.emplace_back();
        for (int next; input >> next;) {
            nominal.back().push_back(visit(z, .16f, current_tool, next, 32.));
            current_tool = next;
        }
        if (nominal.back().empty()) {
            auto empty  = visit(z, nominal.size() == 1 ? .2f : .16f, current_tool, current_tool, 32.);
            empty.gcode = "; CP EMPTY GRID\n";
            nominal.back().push_back(empty);
        }
    }
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    struct Bead
    {
        double x0, x1, y, width;
    };
    std::map<double, std::vector<Bead>> foundation;
    int                                 fitted_rows = 0;
    for (const auto& layer : nominal)
        for (const auto& original : layer) {
            const auto  result = tower.place(original);
            bool        band = false, purge = false, lane = false, wall = false;
            double      height = 0., ram = 0., incoming = 0.;
            bool        ramming = false;
            GCodeReader reader;
            reader.apply_config(config);
            reader.x() = result.start_pos.x();
            reader.y() = result.start_pos.y();
            reader.z() = result.skylane_z;
            reader.parse_buffer(result.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                const auto raw = line.raw();
                if (raw.find("; SKYLANE BAND ") == 0) {
                    band    = true;
                    purge   = raw.find("kind=fill") == std::string::npos;
                    ramming = raw.find("kind=ram") != std::string::npos;
                    lane    = raw.find("merged=0") != std::string::npos;
                }
                if (raw == "; SKYLANE BAND_END")
                    band = false;
                if (raw == "; SKYLANE WALL")
                    wall = true;
                if (raw == "; SKYLANE WALL_END")
                    wall = false;
                if (raw.find(";HEIGHT:") == 0)
                    height = std::stod(raw.substr(8));
                if (!band || wall || !line.extruding(state) || line.dist_XY(state) < .001)
                    return;
                const double volume = line.dist_E(state) * M_PI * 1.75 * 1.75 / 4.;
                if (purge)
                    (ramming ? ram : incoming) += volume;
                if (std::abs(line.dist_Y(state)) > .001)
                    return;
                const double width = volume / (line.dist_XY(state) * height);
                const double left = std::min(double(state.x()), double(line.x())), right = std::max(double(state.x()), double(line.x()));
                if (lane && purge && std::abs(right - left - 31.) < .002) {
                    ++fitted_rows;
                    bool supported = false;
                    for (auto it = foundation.lower_bound(state.z() - height - .0011);
                         it != foundation.end() && it->first <= state.z() - height + .0011; ++it)
                        for (const auto& bead : it->second)
                            supported |= bead.x0 <= left + .002 && bead.x1 >= right - .002 &&
                                         std::abs(bead.y - state.y()) <= (bead.width + width) / 2. + .002;
                    INFO("z=" << state.z() << ", y=" << state.y());
                    CHECK(supported);
                }
                foundation[state.z()].push_back({left, right, state.y(), width});
            });
            if (original.is_tool_change) {
                CHECK(ram == Approx(5.).margin(.01));
                CHECK(incoming == Approx(15.).margin(.01));
            }
        }
    // The old whole-width support check leaves all these rows crosswise.
    CHECK(fitted_rows > 50);
}

TEST_CASE("SkyLane idle layers catch up in one full-height pass", "[SkyLane][Packing]")
{
    SkyLane::Params params;
    params.solid_base           = true;
    params.unpurged_base_height = .25;
    int active                  = 1;
    SECTION("Merged cell") {}
    SECTION("Independent lanes") { active = params.lanes; }
    SkyLane::Lanes lanes(params, 20.);
    for (int layer = 0; layer < 450; ++layer) {
        SkyLane::Demand demand;
        demand.z       = float(.25 + .2 * layer);
        demand.layer_h = layer == 0 ? .25f : .2f;
        demand.active  = active;
        demand.layer   = layer;
        std::vector<SkyLane::Pass> passes;
        REQUIRE(lanes.place(demand, layer, passes));
        INFO(layer);
        CHECK(passes.size() == (layer == 1 ? 0 : layer == 0 ? 1 : size_t(active)));
        for (const auto& pass : passes) {
            CHECK(pass.h == Approx(layer == 0 ? .25 : .2).margin(.0001));
            CHECK(pass.demand < 0);
            CHECK(pass.z_base + pass.h <= demand.z + .0001);
        }
    }
}

TEST_CASE("SkyLane finishes the shared grid on the last compatible purge of its plane", "[SkyLane][GCode][Packing]")
{
    auto config                                     = configuration(4);
    config.prime_tower_width.value                  = 30.;
    config.initial_layer_print_height.value         = .25;
    config.prime_volume.value                       = 45.;
    config.filament_multitool_ramming.values        = {true, true, true, true};
    config.filament_multitool_ramming_volume.values = {5., 5., 5., 5.};
    config.wipe_tower_wall_type.value               = WipeTowerWallType::wtwRib;
    auto base                                       = visit(.25f, .25f, 0, 0);
    base.gcode                                      = "; CP EMPTY GRID\n";
    Layers nominal{{base}};
    int    tool = 0;
    for (int layer = 1; layer <= 12; ++layer) {
        auto& changes = nominal.emplace_back();
        for (int k = 1; k <= 3; ++k) {
            const int next = layer % 2 ? 4 - k : (k + 1) % 4;
            changes.push_back(visit(.25f + .2f * layer, .2f, tool, next, 30.));
            tool = next;
        }
    }

    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    for (size_t layer = 0; layer < nominal.size(); ++layer) {
        const auto& changes = nominal[layer];
        for (size_t i = 0; i < changes.size(); ++i) {
            CAPTURE(layer, i);
            const auto& change = changes[i];
            const auto  placed = tower.place(change);
            if (layer == 0)
                continue;
            const bool close_grid = layer + 1 < nominal.size() && i + 1 == changes.size();
            const auto grid       = placed.gcode.find("kind=fill");
            REQUIRE((grid != std::string::npos) == close_grid);
            if (close_grid) {
                CHECK(grid > placed.gcode.find("kind=purge"));
                CHECK(placed.gcode.find("BAND tool=" + std::to_string(change.new_tool) + " kind=fill") != std::string::npos);
            }
            GCodeReader reader;
            reader.apply_config(config);
            reader.z() = placed.skylane_z;
            reader.parse_buffer(placed.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                if (line.extruding(state) && line.dist_XY(state) > .001)
                    CHECK(state.z() == Approx(change.print_z).margin(.001));
            });
        }
    }
}

TEST_CASE("SkyLane closes only the material region that runs out of clearance", "[SkyLane][Packing][Materials]")
{
    SkyLane::Params p;
    p.tool_block      = {0, 1};
    p.block_lane_ends = {1, 2};
    p.block_last_z    = {1., 1.};
    p.block_rounds    = true;
    SkyLane::Lanes  lanes(p, 40.);
    SkyLane::Demand change;
    change.z              = .2f;
    change.layer_h        = .2f;
    change.old_tool       = 0;
    change.new_tool       = 1;
    change.ramming_volume = 5.f;
    change.volume         = 20.f;
    change.next_old_z     = .4f;
    change.next_z         = .28f;
    std::vector<SkyLane::Pass> passes;
    REQUIRE(lanes.place(change, 0, passes));
    REQUIRE(passes.size() == 3);
    CHECK(passes[0].ramming);
    CHECK(passes[1].demand < 0);
    CHECK(passes[1].tool == 0);
    CHECK(passes[1].ends_round);
    CHECK(passes[1].z_base + passes[1].h == Approx(.2));
    CHECK(passes[2].tool == 1);
    CHECK_FALSE(passes[2].ends_round);

    // The thin step still fits another purge on the existing foundation.
    passes.clear();
    change.z              = .28f;
    change.old_tool       = 1;
    change.ramming_volume = 0.f;
    change.next_z         = .48f;
    REQUIRE(lanes.place(change, 1, passes));
    REQUIRE(passes.size() == 2);
    CHECK(passes[0].demand == 1);
    CHECK(passes[1].demand < 0);
    CHECK(passes[1].tool == 1);
    CHECK(passes[1].z_base + passes[1].h == Approx(.2));
}

TEST_CASE("SkyLane combines the profile hop and tower clearance before crossing", "[SkyLane][GCode]")
{
    auto config                      = configuration();
    config.z_hop.values              = {.4, .65};
    config.retract_lift_above.values = {0., 0.};
    config.retract_lift_below.values = {0., 0.};
    double   model                   = 150.25;
    double   at = model, minimum = model + .2, expected = model + .4;
    unsigned tool = 0;
    SECTION("Configured clearance") {}
    SECTION("Hop exceeds a thin first layer")
    {
        at = model = .16;
        minimum    = model + .2;
        expected   = model + .4;
    }
    SECTION("No profile hop still clears printed walls")
    {
        config.z_hop.values = {0., 0.};
        expected            = minimum;
    }
    SECTION("Outgoing nozzle below the rib") { at -= .25; }
    SECTION("Tall obstacle") { minimum = expected = model + .9; }
    SECTION("A higher profile lift is retained") { at = expected = model + 1.5; }
    SECTION("Incoming tool has its own hop")
    {
        tool     = 1;
        expected = model + .65;
    }
    GCodeWriter writer;
    writer.apply_print_config(config);
    writer.set_extruders({0, 1});
    writer.set_extruder(tool);
    writer.set_position(Vec3d(1., 1., at));
    CHECK(writer.lift().empty());
    const auto clearance = writer.lift_to_clearance(minimum, model, "tower");
    CHECK(clearance.empty() == (at == expected));
    CHECK(writer.get_position().z() == Approx(expected));
    CHECK(writer.get_zhop() == Approx(expected - model));
    // The following object travel also requests a hop. It must remain level
    // until the nozzle reaches the destination, then restore model Z once.
    CHECK(writer.lift().empty());
    const auto travel = writer.travel_to_xyz(Vec3d(100., 100., model));
    CHECK(travel.find('Z') == std::string::npos);
    CHECK(writer.get_position().z() == Approx(expected));
    CHECK_FALSE(writer.unlift().empty());
    CHECK(writer.get_position().z() == Approx(model));
    CHECK(writer.unlift().empty());
}

TEST_CASE("SkyLane loads at the first incoming deposition after profile-speed travel", "[SkyLane][GCode]")
{
    auto config                                     = configuration();
    config.travel_speed.values                      = {370.};
    config.initial_layer_travel_speed.values        = {{40., true}};
    config.travel_speed_z.value                     = 17.;
    config.initial_layer_print_height.value         = .2;
    config.filament_multitool_ramming.values        = {true, true};
    config.filament_multitool_ramming_volume.values = {5., 8.};
    config.wipe_tower_wall_type.value               = WipeTowerWallType::wtwRib;
    config.wipe_tower_fillet_wall.value             = true;
    config.wipe_tower_extra_rib_length.value        = 8.;
    config.wipe_tower_rib_width.value               = 8.;
    SECTION("Explicit Z speed") {}
    SECTION("Z speed inherits travel and purge profile speeds are disabled")
    {
        config.travel_speed_z.value         = 0.;
        config.skylane_profile_speeds.value = false;
    }
    SECTION("No outgoing ramming") { config.filament_multitool_ramming.values = {false, false}; }
    SECTION("No incoming purge") { config.prime_volume.value = 0.; }
    const auto   nominal = sequence(12, 3);
    SkyLaneTower tower;
    REQUIRE(tower.plan(config, nominal, {}, 5.f));
    int loads = 0;
    for (const auto& layer : nominal)
        for (const auto& original : layer) {
            const auto  result = tower.place(original);
            GCodeReader reader;
            reader.apply_config(config);
            reader.x()            = result.start_pos.x();
            reader.y()            = result.start_pos.y();
            reader.z()            = result.skylane_z;
            bool         incoming = false, first_xy = false, loaded = false, deposited = false;
            const double xy_feed = (original.print_z <= .2001f ? 148. : 370.) * 60.;
            const double z_feed  = config.travel_speed_z.value > 0. ? 17. * 60. : xy_feed;
            reader.parse_buffer(result.gcode, [&](GCodeReader& state, const GCodeReader::GCodeLine& line) {
                if (line.raw() == "[change_filament_gcode]") {
                    incoming = true;
                    CHECK(state.z() == Approx(result.skylane_change_z).margin(.001));
                }
                if (line.raw() + "\n" == SkyLaneTower::load_marker()) {
                    REQUIRE(incoming);
                    CHECK_FALSE(loaded);
                    loaded = true;
                    ++loads;
                    if (result.skylane_ram)
                        CHECK((Vec3d(state.x(), state.y(), state.z()) -
                               Vec3d(result.tool_change_start_pos.x(), result.tool_change_start_pos.y(), result.skylane_change_z))
                                  .norm() > .01);
                }
                if (!line.cmd_is("G1"))
                    return;
                if (incoming && !first_xy)
                    CHECK_FALSE(line.has_z());
                if (incoming && !first_xy && (line.has_x() || line.has_y())) {
                    CHECK(line.has_x());
                    CHECK(line.has_y());
                    first_xy = true;
                }
                const double feed = line.has_f() ? line.f() : state.f();
                if (!line.has_e() && line.dist_XY(state) > .001)
                    CHECK(feed == Approx(xy_feed).margin(.001));
                if (!line.has_e() && std::abs(line.dist_Z(state)) > .001)
                    CHECK(feed == Approx(z_feed).margin(.001));
                if (incoming && line.extruding(state) && line.dist_XY(state) > .001) {
                    CHECK(loaded);
                    deposited = true;
                }
                if (loaded && !deposited)
                    CHECK(std::abs(line.dist_Z(state)) + line.dist_XY(state) < .001);
            });
            CHECK(loaded == deposited);
        }
    if (config.prime_volume.value > 0.)
        CHECK(loads > 0);
}
