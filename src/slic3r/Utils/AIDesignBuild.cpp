#include "AIDesignBuild.hpp"
#include "libslic3r/AIDesignChecks.hpp"
#include "libslic3r/AIDesignViews.hpp"
#include <algorithm>
#include <cmath>
#include <chrono>
#include <stdexcept>

namespace Slic3r::AIPrintAssistant {
using json = nlohmann::json;

DesignBuild::DesignBuild(GenerateModelRequest           request,
                         DynamicPrintConfig             config,
                         Vec3d                          bed,
                         const boost::filesystem::path& executable,
                         bool                           visual,
                         Placements                     placements,
                         bool                           print_guidance)
    : m_config(std::move(config))
    , m_placements(std::move(placements))
    , m_bed(std::move(bed))
    , m_executable(executable)
    , m_print_guidance(print_guidance)
{
    auto* object = m_scratch.add_object();
    object->add_volume(make_cube(1., 1., 1.), ModelVolumeType::MODEL_PART, false);
    object->add_instance();
    m_thread = std::thread([this, request = std::move(request), visual] {
        try {
            auto evaluate = [&](const std::string& code) {
                try {
                    return build(request, code);
                } catch (const std::exception& e) {
                    Result failure;
                    failure.report = {{"status", "failed"}, {"message", e.what()}};
                    return failure;
                }
            };
            m_result = evaluate(request.code);
            if (!request.alternative_code.empty() && !m_cancel.load()) {
                auto other = evaluate(request.alternative_code);
                const bool second = other.ok && (!m_result.ok || other.score > m_result.score);
                const json comparison = {{"primary", {{"passed", m_result.ok}, {"score", m_result.score}}},
                                         {"alternative", {{"passed", other.ok}, {"score", other.score}}},
                                         {"selected", second      ? "alternative" :
                                                      m_result.ok ? "primary" :
                                                                    "none"},
                                         {"criterion", m_print_guidance ?
                                                           "Required checks first, then fewer print risks. Primary wins ties." :
                                                           "Required checks first, then measured score. Primary wins ties."}};
                if (second)
                    m_result = std::move(other);
                m_result.report["comparison"] = comparison;
            }
            if (visual && m_result.ok) {
                try {
                    std::vector<std::pair<const TriangleMesh*, Transform3d>> poses;
                    std::map<std::string, Transform3d> assembly;
                    if (request.design.contains("assembly"))
                        assembly = design_assembly_poses(parse_design_assembly_spec(request.design.at("assembly")));
                    double offset = 0.;
                    for (const auto& part : m_result.built) {
                        const auto bounds = part.mesh.bounding_box();
                        Transform3d pose = Transform3d::Identity();
                        if (!assembly.empty())
                            pose = assembly.at(part.part);
                        else if (m_result.built.size() > 1)
                            pose.translation() = Vec3d(offset - bounds.min.x(), -bounds.center().y(), -bounds.min.z());
                        offset += bounds.size().x() + 5.;
                        poses.emplace_back(&part.mesh, pose);
                    }
                    const bool top_view = request.measurement_sources.contains("creative");
                    m_result.view = design_view_png(poses, [this] {
                        if (m_cancel.load())
                            throw std::runtime_error("Stopped by the user.");
                    }, top_view);
                    if (top_view)
                        m_result.report["top_view"] = true;
                } catch (const std::exception&) {
                    m_result.report["view_unavailable"] = true;
                }
            }
        } catch (const std::exception& e) {
            m_result.ok = false;
            m_result.report = {{"status", "failed"}, {"message", e.what()}};
        }
        m_done.store(true);
    });
}

DesignBuild::~DesignBuild()
{
    cancel();
    if (m_thread.joinable())
        m_thread.join();
}

DesignBuild::Result DesignBuild::take()
{
    if (m_thread.joinable())
        m_thread.join();
    return std::move(m_result);
}

// A failed measurement stays visible, even when it cannot decide whether a
// new design matches the request. Never relax edits or stored contracts.
static bool advisory_probe(const GenerateModelRequest& request, const TriangleMesh& mesh, const json& part, const json& issue)
{
    const auto& sources = request.measurement_sources;
    if (!request.object_id.empty() || !sources.contains("new_design"))
        return false;
    const auto code = issue.value("code", "");
    if (code == "size_mismatch") {
        const auto& size = part.at("size_mm");
        const int axis = issue.at("axis").get<std::string>().front() - 'x';
        for (int other = 0; other < 3; ++other) {
            if (other == axis || size.at(other) <= 0.)
                continue;
            const double a = size.at(axis), b = size.at(other), measured = issue.at("measured_mm");
            const double tol = issue.at("tolerance_mm");
            if (sources.contains("twisted_section") && std::abs(std::hypot(a, b) - measured) <= tol &&
                std::abs(mesh.bounding_box().size()[other] - measured) <= tol)
                return true;
            if (sources.contains("blank_diameter") && a == b && measured < a) {
                // Check the remaining rim, not an arbitrary percentage of the nominal span.
                const auto center = mesh.bounding_box().center();
                unsigned sectors = 0;
                for (const auto& v : mesh.its.vertices) {
                    const double u = v[axis] - center[axis], w = v[other] - center[other];
                    const double diameter = 2. * std::hypot(u, w);
                    if (diameter > a + tol) {
                        sectors = 0;
                        break;
                    }
                    if (diameter >= a - tol) {
                        const double angle = std::atan2(w, u) + PI;
                        sectors |= 1u << (unsigned(angle * 4. / PI) % 8);
                    }
                }
                if (sectors == 0xff)
                    return true;
            }
        }
        return false;
    }
    if (!issue.contains("feature") && !issue.contains("hole"))
        return false;
    const bool feature = issue.contains("feature");
    const auto& target = part.at(feature ? "features" : "holes").at(issue.at(feature ? "feature" : "hole").get<size_t>());
    const auto kind = target.value("kind", "bore");
    // Preserve locally bound dimensions, including common pin holes.
    if (sources.contains("from_prompt"))
        for (const auto& bound : sources.at("from_prompt"))
            if (bound.at("kind") == kind && (!bound.contains("axis") || bound.at("axis") == target.at("axis")))
                return false;
    if (kind == "gap" && sources.contains("requested_gap_widths") &&
        sources.at("requested_gap_widths").contains(std::to_string(issue.at("feature").get<size_t>())))
        return false;
    if (target.value("paired", false))
        return false;
    if (code == "no_screw_clearance" && sources.contains("no_fastener_specified"))
        return std::abs(issue.at("measured_mm").get<double>() - issue.at("expected_mm").get<double>()) <=
               issue.at("tolerance_mm").get<double>() + 1e-6;
    if (code == "cylinder_diameter" && sources.contains("blank_diameter") && issue.contains("max_diameter_mm"))
        return std::abs(issue.at("max_diameter_mm").get<double>() - target.at("diameter_mm").get<double>()) <=
               issue.at("tolerance_mm").get<double>();
    // A section that cannot be sampled is not a measured diameter error.
    // Block positive evidence of a closed passage, missing floor or wrong size.
    if (code == "hole_not_enclosed") {
        const double clear = issue.value("clearance_diameter_mm", 0.);
        return clear > issue.value("nominal_mm", 0.) &&
               std::abs(clear - issue.at("expected_mm").get<double>()) <= issue.at("tolerance_mm").get<double>() + 1e-6;
    }
    return code == "gap_unmeasurable" || code == "feature_unmeasurable";
}

DesignBuild::Result DesignBuild::build(const GenerateModelRequest& request, const std::string& code)
{
    Result out;
    out.code = code;
    auto& report = out.report;
    report = {{"status", "failed"}, {"checks", json::array()}};
    if (!request.measurement_sources.empty())
        report["measurement_sources"] = request.measurement_sources;
    report["scope"] = "Only listed measurements were verified. Unmeasured requirements and physical fit are unverified.";
    const auto names = request.parts.empty() ? std::vector<std::string>{""} : request.parts;
    const auto cancelled = [this] {
        if (m_cancel.load())
            throw std::runtime_error("Stopped by the user.");
    };
    check_openscad_code(code);
    validate_design(request.design, request.parts);
    // Check declared face connectivity before Boolean operations can turn
    // inverted input into a closed but incorrect result. Leave existing
    // saved models and ambiguous programs on the normal render path.
    if (request.object_id.empty() && request.measurement_sources.contains("new_design")) {
        if (const auto issue = openscad_geometry_issue(code)) {
            report["status"] = "needs_repair";
            report["message"] = *issue;
            report["checks"].push_back({{"stage", "before_render"}, {"passed", false},
                                         {"issues", json::array({{{"code", "polyhedron_faces"}, {"repair", *issue}}})}});
            return out;
        }
    }
    const bool require_support_free = request.design.is_object() && request.design.value("support_free", false);
    bool passed = true;
    int score = 0;
    for (size_t i = 0; i < names.size(); ++i) {
        cancelled();
        m_index.store(i);
        const auto& name = names[i];
        const auto placement = m_placements.find(name);
        const auto& config = placement == m_placements.end() ? m_config : placement->second.config;
        const std::optional<double> angle = m_print_guidance ? std::optional<double>(feature_params(config).support_angle) : std::nullopt;
        OpenSCADRun worker(name.empty() ? code : part_program(code, name), m_executable, angle, false);
        while (!worker.done()) {
            if (m_cancel.load())
                worker.cancel();
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        auto part = worker.take();
        cancelled();
        if (!part.ok) {
            report["message"] = name.empty() ? part.error : "Part " + name + ": " + part.error;
            if (!part.messages.empty())
                report["openscad_output"] = part.messages;
            return out;
        }
        if (part.mesh.facets_count() > MAX_GENERATED_TRIANGLES || part.mesh.empty() ||
            !part.mesh.bounding_box().size().allFinite() || part.mesh.bounding_box().size().maxCoeff() > 2000.)
            throw std::runtime_error("Check units and simplify the part. Use millimetres and at most one million triangles.");
        // Missing orientation data would trigger automatic orientation again on import.
        if (!m_print_guidance) {
            auto& way   = part.way.emplace();
            way.written = way.chosen = print_stance(part.mesh.its, Matrix3d::Identity(), feature_params(config).support_angle);
        }
        DesignPartSpec spec;
        spec.part = name;
        const bool constrained = request.design.is_object();
        if (constrained)
            for (const auto& target : request.design.at("parts"))
                if (target.at("part") == name)
                    spec = parse_design_part_spec(target);
        auto measured = check_design_part(part.mesh, spec);
        auto& item = measured.report;
        if (!item.value("mesh_valid", false) || !part.summary.value(json::json_pointer("/geometry/simple"), true)) {
            item["manifold"] = false;
            item["passed"] = false;
            report["checks"].push_back(std::move(item));
            report["status"] = "needs_repair";
            report["message"] = "Invalid mesh. Repair the geometry before print and assembly checks.";
            return out;
        }
        if (constrained && !measured.passed) {
            const auto& parts = request.design.at("parts");
            const auto target = std::find_if(parts.begin(), parts.end(), [&](const json& p) { return p.at("part") == name; });
            // The diagnostic list is capped. Unreported errors remain blocking.
            if (target == parts.end() || item.at("issues").size() != item.at("issue_count"))
                passed = false;
            else
                for (auto& issue : item["issues"]) {
                    if (!advisory_probe(request, part.mesh, *target, issue)) {
                        passed = false;
                        continue;
                    }
                    issue["severity"] = "review";
                    report["review"].push_back({{"part", name}, {"issue", issue}});
                }
        }
        const auto openings = request.measurement_sources.find("through_openings");
        if (openings != request.measurement_sources.end()) {
            for (auto it = openings->begin(); it != openings->end(); ++it) {
                const auto checked = check_through_openings(part.mesh, it.key().at(0), it.value());
                item["through_openings"][it.key()] = checked;
                if (checked.at("status") == "failed") {
                    passed = false;
                    item["passed"] = false;
                    item["score"] = std::min(measured.score, 99);
                    item["issue_count"] = item.at("issue_count").get<size_t>() + 1;
                    item["issues"].push_back({{"code", "through_opening_mismatch"},
                        {"repair", "Check through_openings. Match the count, cross section and full length of unobstructed cuts on the requested axis."}});
                } else if (checked.at("status") == "unverified") {
                    report["review"].push_back({{"part", name}, {"issue", {{"code", "unverified_through_openings"}}}});
                }
            }
        }
        // Print checks on a private copy. Keep the unrotated original for validation,
        // placement and the assembled pose. Preserve the transform for code repairs.
        auto* object = m_scratch.objects.front();
        object->name = name.empty() ? request.name : name;
        TriangleMesh print_mesh = part.mesh;
        Transform3d transform = Transform3d::Identity();
        if (part.way && part.way->turned) {
            transform.linear() = part.way->rotation;
            print_mesh.transform(transform);
        }
        if (placement != m_placements.end() && !placement->second.linear.matrix().isIdentity()) {
            // A rebuild retains the original instance and volume transforms.
            // Translations cancel when bringing the part back to the print bed.
            print_mesh.transform(placement->second.linear, true);
            transform = placement->second.linear * transform;
            item["retained_transform"] = true;
        }
        const auto bounds = print_mesh.bounding_box();
        const auto size = bounds.size();
        item["print_size_mm"] = {size.x(), size.y(), size.z()};
        if ((m_bed.x() > 0 && size.x() > m_bed.x() + EPSILON) ||
            (m_bed.y() > 0 && size.y() > m_bed.y() + EPSILON) ||
            (m_bed.z() > 0 && size.z() > m_bed.z() + EPSILON)) {
            item["exceeds_build_volume_mm"] = {m_bed.x(), m_bed.y(), m_bed.z()};
            item["passed"] = false;
            passed = false;
        }
        transform.translation().z() = -bounds.min.z();
        print_mesh.translate(0.f, 0.f, -float(bounds.min.z()));
        object->volumes.front()->set_mesh(std::move(print_mesh));
        object->invalidate_bounding_box();
        // A support-free requirement explicitly requested by the user remains a design constraint.
        const bool check_support_free = require_support_free &&
                                        (m_print_guidance || !request.measurement_sources.contains("suggested_support_free"));
        int penalty = 0;
        if (m_print_guidance || check_support_free) {
            const auto features = detect_model_features(*object, 0, config, cancelled);
            const auto advice   = feature_advice(features);
            if (m_print_guidance)
                item["supports_needed"] = advice.supports_needed;
            if (check_support_free && advice.supports_needed) {
                item["passed"] = false;
                if (request.object_id.empty() && request.measurement_sources.contains("suggested_support_free")) {
                    report["review"].push_back({{"part", name}, {"issue", {{"code", "supports_recommended"}}}});
                } else {
                    item["support_free_required"] = true;
                    passed                        = false;
                }
            }
            if (m_print_guidance) {
                item["print_features"] = design_feature_feedback(features);
                if (!features.features.empty() && !transform.matrix().isIdentity()) {
                    const Transform3d inverse = transform.inverse();
                    for (auto& issue : item["print_features"]["issues"]) {
                        const auto&   lo = issue.at("box_min_mm");
                        const auto&   hi = issue.at("box_max_mm");
                        BoundingBoxf3 box;
                        for (int corner = 0; corner < 8; ++corner) {
                            Vec3d xyz;
                            for (int a = 0; a < 3; ++a)
                                xyz[a] = ((corner & (1 << a)) ? hi : lo).at(a).get<double>();
                            box.merge(Vec3d(inverse * xyz));
                        }
                        issue["design_box_min_mm"] = {box.min.x(), box.min.y(), box.min.z()};
                        issue["design_box_max_mm"] = {box.max.x(), box.max.y(), box.max.z()};
                    }
                    auto& rows = item["print_to_design_3x4"];
                    for (int j = 0; j < 3; ++j)
                        rows.push_back({inverse(j, 0), inverse(j, 1), inverse(j, 2), inverse(j, 3)});
                }
                penalty = advice.supports_needed ? 20 : 0;
                for (const auto& feature : features.features)
                    if (feature.kind == "floating" || feature.kind == "thin_wall" || feature.kind == "fine_detail" ||
                        feature.kind == "narrow_gap")
                        penalty += feature.kind == "floating" ? 15 : 2;
            }
        }
        score += std::max(0, measured.score - std::min(penalty, 60));
        report["checks"].push_back(std::move(item));
        out.built.push_back({name, std::move(part.mesh), false, std::move(part.way)});
        out.outcomes.push_back(std::move(part));
    }
    out.score = score / int(names.size());
    if (request.design.is_null())
        report["contract"] = m_print_guidance ? "No design targets supplied. Only mesh and print checks were run." :
                                                "No design targets supplied. Only mesh and build volume checks were run.";
    if (request.design.contains("assembly")) {
        cancelled();
        std::map<std::string, const TriangleMesh*> meshes;
        for (const auto& p : out.built)
            meshes.emplace(p.part, &p.mesh);
        auto assembly = check_design_assembly(meshes, parse_design_assembly_spec(request.design.at("assembly")));
        passed = passed && assembly.passed;
        out.score = std::min(out.score, assembly.score);
        report["assembly"] = std::move(assembly.report);
    } else if (request.measurement_sources.contains("wall_clearance")) {
        const auto& fit = request.measurement_sources.at("wall_clearance");
        std::map<std::string, const TriangleMesh*> meshes;
        for (const auto& p : out.built)
            meshes.emplace(p.part, &p.mesh);
        const auto& body = *meshes.at(fit.at("body").get<std::string>());
        const auto& lid = *meshes.at(fit.at("lid").get<std::string>());
        auto sample = sample_wall_clearance(body, lid, fit.at("per_side_mm").get<double>());
        if (sample.at("status") != "matches_samples")
            report["review"].push_back({{"part", fit.at("lid")}, {"issue", {{"code", "check_wall_clearance"}}}});
        report["assembly"] = {{"status", "inferred"}, {"wall_clearance", std::move(sample)}};
    } else if (names.size() > 1)
        report["assembly"] = {{"status", "not_checked"}, {"reason", "No assembled placements provided."}};
    if (!passed)
        out.score = std::min(99, out.score);
    report["score"] = out.score;
    report["status"] = !passed ? "needs_repair" : report.contains("review") ? "needs_review" : "checked";
    if (report.contains("review"))
        report["scope"] = "Tell the user which checks remain unverified. Do not claim full dimensional accuracy.";
    if (!passed)
        report["message"] = "Design checks failed. The project is unchanged. Repair the code without changing requirements.";
    out.ok = passed;
    return out;
}

bool source_repair_needed(const json& report)
{
    if (!report.is_object() || report.value("imported", false))
        return false;
    const auto status = report.value("status", "");
    if (status == "failed") {
        // Do not hand a missing executable, timeout, cancellation or OS
        // failure to a model for rewriting. The compiler must have evidence.
        return report.contains("openscad_output") && !report.at("openscad_output").empty() &&
               report.value("message", "").find("OpenSCAD could not build the model") != std::string::npos;
    }
    if (status != "needs_repair" || !report.contains("checks"))
        return false;
    for (const auto& item : report.at("checks")) {
        if (!item.value("manifold", true) || item.contains("exceeds_build_volume_mm") || item.value("support_free_required", false))
            return true;
        if (item.contains("issues"))
            for (const auto& issue : item.at("issues"))
                if (issue.value("severity", "") != "review" && issue.value("code", "") != "feature_limit")
                    return true;
    }
    return false;
}

void DesignRepair::clear()
{
    m_draft.reset();
    m_probe_options.clear();
    m_prompt.clear();
    m_invalid_spec = false;
    m_last_error.clear();
    m_tries = 0;
    m_rejected = 0;
    m_exhausted = false;
}

void DesignRepair::rejected(json& result)
{
    result["imported"] = false;
    if (m_exhausted || ++m_rejected >= 2) {
        m_exhausted = true;
        m_draft.reset();
        result["remaining_repairs"] = 0;
        result["next"] = "Stop. Explain the rejected request without attempting another generation.";
    } else if (needs_specification()) {
        result["remaining_repairs"] = 1;
        result["next"] = "Source and part names retained. Call repair_model with only the corrected design. "
                         "Preserve requested dimensions and all valid checks. No geometry has run yet.";
        result["repair_kind"] = "specification";
    } else if (pending()) {
        result["remaining_repairs"] = 2 - m_tries;
        result["next"] = "Use repair_model with edits or a listed probe on the pending draft. No code ran on this attempt.";
        if (!m_probe_options.empty())
            result["probe_options"] = m_probe_options;
    } else {
        result["next"] = "Correct the arguments once using the tool schema.";
    }
}

// A probe can only resolve a measurement that had no valid section. Never
// move a measured mismatch, alter a diameter or copy a dimension from the mesh.
static json probe_options(const GenerateModelRequest& request, const json& result)
{
    json options = json::array();
    if (!request.object_id.empty() || !request.design.is_object() || result.value("status", "") != "needs_repair" ||
        !result.contains("checks") || request.measurement_sources.contains("reprobe"))
        return options;
    for (const auto& check : result.at("checks")) {
        if (!check.value("mesh_valid", false) || !check.contains("issues"))
            continue;
        const auto& parts = request.design.at("parts");
        const auto part = std::find_if(parts.begin(), parts.end(), [&](const json& p) { return p.at("part") == check.at("part"); });
        if (part == parts.end())
            continue;
        for (const auto& issue : check.at("issues")) {
            if (options.size() == 8)
                return options;
            if (issue.value("code", "") == "hole_not_enclosed" && issue.contains("hole")) {
                const auto i = issue.at("hole").get<size_t>();
                const auto& h = part->at("holes").at(i);
                if (h.value("paired", false))
                    continue;
                options.push_back({{"part", part->at("part")}, {"hole", i}, {"axis", h.at("axis")}, {"center_mm", h.at("center_mm")}});
            } else if (issue.value("code", "") == "gap_unmeasurable" && issue.contains("feature")) {
                const auto i = issue.at("feature").get<size_t>();
                const auto& gap = part->at("features").at(i);
                if (gap.at("kind") == "gap" && !gap.contains("center_mm") && !request.measurement_sources.contains("from_prompt"))
                    options.push_back({{"part", part->at("part")}, {"feature", i}, {"axis", gap.at("axis")}});
            }
        }
    }
    return options;
}

static void move_design_probe(GenerateModelRequest& request, const json& probe, const json& options)
{
    const bool hole = probe.contains("hole");
    const char* key = hole ? "hole" : "feature";
    if (!probe.is_object() || probe.size() != 3 || !probe.contains("part") || !probe.contains(key) ||
        !probe.at(key).is_number_integer() || !probe.contains("center_mm"))
        throw std::runtime_error("Specify only part, a listed hole or feature index, and center_mm.");
    const auto item = std::find_if(options.begin(), options.end(), [&](const json& option) {
        return option.contains(key) && option.at(key) == probe.at(key) && option.at("part") == probe.at("part");
    });
    if (item == options.end())
        throw std::runtime_error("Only an unmeasurable probe listed in probe_options can move.");
    for (auto& part : request.design.at("parts")) {
        if (part.at("part") != probe.at("part"))
            continue;
        auto& target = part.at(hole ? "holes" : "features").at(probe.at(key).get<size_t>());
        const auto& center = probe.at("center_mm");
        if (hole) {
            const auto& original = target.at("center_mm");
            const int axis = target.at("axis").get<std::string>()[0] - 'x';
            if (!center.is_array() || center.size() != 3 || center == original ||
                center.at((axis + 1) % 3) != original.at((axis + 1) % 3) ||
                center.at((axis + 2) % 3) != original.at((axis + 2) % 3))
                throw std::runtime_error("Only the station along the hole axis may change. The centerline stays locked.");
        }
        target["center_mm"] = center;
        validate_design(request.design, request.parts);
        request.measurement_sources["reprobe"] = {{"previous", *item}, {"new_center_mm", center}};
        return;
    }
    throw std::runtime_error("Unknown part for measurement.");
}

GenerateModelRequest DesignRepair::parse_new(const json& arguments, const std::string& prompt)
{
    if (pending() || exhausted())
        throw std::runtime_error("Cannot replace a pending or exhausted draft.");
    GenerateModelRequest request;
    try {
        request = parse_generate_model(arguments);
    } catch (const std::exception&) {
        // Only a new, otherwise valid, single program is eligible. Re-parse
        // without the invalid metadata to enforce every source and part guard.
        if (prompt.empty() || !arguments.contains("design") || !arguments.at("design").is_object() ||
            arguments.contains("alternative_code") || !arguments.contains("object_id") || arguments.at("object_id") != "")
            throw;
        auto source = arguments;
        source.erase("design");
        request = parse_generate_model(source);
        request.design = arguments.at("design");
        m_draft = std::move(request);
        m_invalid_spec = true;
        m_prompt = prompt;
        throw;
    }
    bind_design_dimensions(request, prompt);
    return request;
}

// Check individual constraints with the production parser. An invalid sibling
// must neither freeze a broken field nor unlock a valid measurement.
static bool valid_part_field(const char* key, const json& value)
{
    try {
        parse_design_part_spec({{"part", ""}, {key, value}});
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

static void preserve_valid_checks(const json& old, const json& part)
{
    // A malformed list can contain two partial specifications for one solid.
    // Zero denotes an unconstrained axis. A merged entry may fill it in, but
    // cannot erase a nonzero dimension or resolve contradictory measurements.
    const auto corrected = parse_design_part_spec(part);
    for (const char* key : {"size_mm", "body_size_mm"}) {
        if (!old.contains(key) || !valid_part_field(key, old.at(key)))
            continue;
        for (size_t i = 0; i < 3; ++i) {
            const double mm = old.at(key).at(i);
            if (mm > 0. && (!part.contains(key) || part.at(key).at(i) != mm))
                throw std::runtime_error("Preserve every specified nonzero body and envelope dimension.");
        }
    }
    const DesignPartSpec defaults;
    if ((!old.contains("solids") || valid_part_field("solids", old.at("solids"))) &&
        corrected.solids != old.value("solids", defaults.solids))
        throw std::runtime_error("Preserve the original solid count.");
    if ((!old.contains("tolerance_mm") || valid_part_field("tolerance_mm", old.at("tolerance_mm"))) &&
        corrected.tolerance_mm > old.value("tolerance_mm", defaults.tolerance_mm))
        throw std::runtime_error("Preserve or tighten the original tolerance.");
    for (const char* key : {"holes", "features"}) {
        if (!old.contains(key) || !old.at(key).is_array())
            continue;
        auto remaining = part.value(key, json::array());
        for (const auto& entry : old.at(key)) {
            if (!valid_part_field(key, json::array({entry})))
                continue;
            const auto match = std::find(remaining.begin(), remaining.end(), entry);
            if (match == remaining.end())
                throw std::runtime_error("Keep all valid through holes and feature measurements.");
            remaining.erase(match);
        }
    }
}

GenerateModelRequest DesignRepair::retry(const json& arguments)
{
    if (needs_specification() && !m_exhausted) {
        if (arguments.size() != 1 || !arguments.contains("design") || !arguments.at("design").is_object())
            throw std::runtime_error("Only a corrected design is allowed. The program and part names stay locked.");
        auto request = *m_draft;
        const auto& corrected = arguments.at("design");
        validate_design(corrected, request.parts);
        // A single solid has no assembly. Ignore a stray assembly in an
        // invalid request, but never let a multi-part interface disappear.
        if (!request.parts.empty() && request.design.contains("assembly")) {
            bool valid = true;
            try {
                auto contract = corrected;
                contract["assembly"] = request.design.at("assembly");
                validate_design(contract, request.parts);
            } catch (const std::exception&) {
                valid = false;
            }
            if (!corrected.contains("assembly") || (valid && request.design.at("assembly") != corrected.at("assembly")))
                throw std::runtime_error("Cannot remove or change valid assembly requirements.");
        }
        for (const char* key : {"support_free", "verify_slice"})
            if (request.design.contains(key) && request.design.at(key) == true && !corrected.value(key, false))
                throw std::runtime_error("Cannot remove print requirements.");
        if (request.design.contains("parts") && request.design.at("parts").is_array())
            for (const auto& old : request.design.at("parts")) {
                if (!old.is_object())
                    continue;
                for (const auto& part : corrected.at("parts"))
                    if (request.parts.empty() || (old.contains("part") && part.at("part") == old.at("part")))
                        preserve_valid_checks(old, part);
            }
        request.design = corrected;
        bind_design_dimensions(request, m_prompt);
        validate_design(request.design, request.parts);
        request.measurement_sources["specification_repaired"] = true;
        m_invalid_spec = false;
        m_prompt.clear();
        m_draft = request;
        return request;
    }
    if (!m_draft || m_exhausted || arguments.size() != 1 || (!arguments.contains("edits") && !arguments.contains("probe")))
        throw std::runtime_error("No pending repair or invalid arguments. Provide either edits or one listed probe.");
    auto request = *m_draft;
    request.alternative_code.clear();
    if (arguments.contains("probe"))
        move_design_probe(request, arguments.at("probe"), m_probe_options);
    else {
        const auto edit = parse_edit_model_code({{"object_id", "1"}, {"edits", arguments.at("edits")}});
        request.code = apply_code_edits(request.code, edit.edits);
        if (request.code == m_draft->code)
            throw std::runtime_error("The repair did not change the program.");
    }
    check_openscad_code(request.code);
    ++m_tries;
    return request;
}

void DesignRepair::failed(const GenerateModelRequest& request, json& result)
{
    // Do not retry an identical failure. Timing and the assistant's previous
    // summary are intentionally absent from the comparison.
    json fingerprint = result;
    fingerprint.erase("comparison");
    fingerprint.erase("measurement_sources");
    m_probe_options.clear();
    const std::string reason = fingerprint.dump();
    m_exhausted = m_tries >= 2 || reason == m_last_error;
    m_last_error = reason;
    result["remaining_repairs"] = m_exhausted ? 0 : 2 - m_tries;
    result["imported"] = false;
    if (m_exhausted) {
        m_draft.reset();
        result["next"] = "Stop. Explain the unresolved issue. The last accepted version remains in the project.";
    } else {
        m_draft = request;
        m_probe_options = probe_options(request, result);
        result["next"] = "Use repair_model with targeted edits against this rejected version. The original targets are locked.";
        if (!m_probe_options.empty()) {
            result["probe_options"] = m_probe_options;
            result["next"] = "If the code is correct, use repair_model with a listed probe and corrected center_mm only. Otherwise edit the code.";
        }
    }
}

} // namespace Slic3r::AIPrintAssistant
