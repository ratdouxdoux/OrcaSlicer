#include "AIModelFeatures.hpp"
#include "AABBMesh.hpp"
#include "AIGeneratedModel.hpp"
#include "BridgeDetector.hpp"
#include "ClipperUtils.hpp"
#include "Emboss.hpp"
#include "Flow.hpp"
#include "Measure.hpp"
#include "Model.hpp"
#include "Print.hpp"
#include "Slicing.hpp"
#include "Support/TreeSupport.hpp"
#include "TriangleMeshSlicer.hpp"
#include "GCode/SeamPlacer.hpp"
#include "Geometry/ConvexHull.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <tbb/parallel_for.h>

namespace Slic3r::AIPrintAssistant {
namespace {
using json = nlohmann::json;

// Faces within a degree of level print as flat surfaces; tessellated flat faces
// are rarely exactly level.
constexpr double FLAT_TOLERANCE = PI / 180.;
// Edges at least this sharp are corners the seam placer snaps to.
constexpr double SHARP_ANGLE = SeamPlacer::sharp_angle_snapping_threshold;
// PrusaSlicer's hard-coded small-perimeter radius: what counts as a small section,
// whatever small_perimeter_threshold is set to. The report then stays good when the
// assistant sets that threshold to the value the report advises.
constexpr double DEFAULT_SMALL_PERIMETER_R = 6.5;
// Offset that keeps points off the surface they were sampled from.
constexpr double SURFACE_EPSILON = 0.005;

double round_to(double value, double step) { return std::round(value / step) * step; }
json   vec(const Vec3d& v) { return json::array({round_to(v.x(), 0.01), round_to(v.y(), 0.01), round_to(v.z(), 0.01)}); }
double mm2(double scaled_area) { return scaled_area * SCALING_FACTOR * SCALING_FACTOR; }
double degrees(double radians) { return round_to(radians * 180. / PI, 0.1); }

struct Body
{
    std::string          id;
    indexed_triangle_set its; // world mm
    int                  filament = 1;
    const ModelVolume*   volume   = nullptr;
};

class SolidTest
{
public:
    // The search trees take time and memory to build for a large mesh, and a single part with nothing
    // cut from it seldom asks: they are built at the first question. The bodies have to outlive this.
    SolidTest(const std::vector<Body>& parts, const std::vector<Body>& negatives) : m_part_bodies(parts), m_negative_bodies(negatives) {}
    bool inside_part(const Vec3d& p, int skip = -1) const { return inside(trees().first, p, skip); }
    bool inside_negative(const Vec3d& p, int skip = -1) const { return inside(trees().second, p, skip); }
    bool solid(const Vec3d& p) const { return inside_part(p) && !inside_negative(p); }

private:
    static bool inside(const std::vector<AABBMesh>& meshes, const Vec3d& p, int skip)
    {
        // An oblique direction avoids grazing axis-aligned edges.
        static const Vec3d direction = Vec3d(0.31, 0.53, 0.79).normalized();
        for (size_t i = 0; i < meshes.size(); ++i)
            if (int(i) != skip && meshes[i].query_ray_hit(p, direction).is_inside())
                return true;
        return false;
    }
    using Trees = std::pair<std::vector<AABBMesh>, std::vector<AABBMesh>>;
    const Trees& trees() const
    {
        std::call_once(m_once, [this] {
            for (const auto& body : m_part_bodies)
                m_trees.first.emplace_back(body.its);
            for (const auto& body : m_negative_bodies)
                m_trees.second.emplace_back(body.its);
        });
        return m_trees;
    }
    const std::vector<Body>& m_part_bodies;
    const std::vector<Body>& m_negative_bodies;
    mutable std::once_flag   m_once;
    mutable Trees            m_trees;
};

// The printed surface: faces of model parts that are not buried in another part
// or cut away, and faces of negative volumes that lie inside a part, flipped.
struct Surface
{
    indexed_triangle_set its;
    std::vector<Vec3f>   normals;
    std::vector<Vec3i32> neighbors;
    std::vector<char>    visible;
    std::vector<double>  areas;

    Vec3d vertex(int face, int corner) const { return its.vertices[its.indices[face][corner]].cast<double>(); }
    Vec3d centroid(int face) const { return (vertex(face, 0) + vertex(face, 1) + vertex(face, 2)) / 3.; }
};

// Splits every edge longer than max_edge at its midpoint, the same way in both
// triangles that share it, so the mesh stays closed. A coarse face partly
// covered by another part is then classified piece by piece.
void subdivide(indexed_triangle_set& its, double max_edge)
{
    const float limit = float(max_edge * max_edge);
    for (int pass = 0; pass < 32; ++pass) {
        std::map<std::pair<int, int>, int> midpoints;
        auto key = [](int a, int b) { return std::make_pair(std::min(a, b), std::max(a, b)); };
        for (const auto& t : its.indices)
            for (int e = 0; e < 3; ++e) {
                const int a = t[e], b = t[(e + 1) % 3];
                if ((its.vertices[a] - its.vertices[b]).squaredNorm() > limit && !midpoints.count(key(a, b))) {
                    midpoints[key(a, b)] = int(its.vertices.size());
                    its.vertices.push_back((its.vertices[a] + its.vertices[b]) / 2.f);
                }
            }
        if (midpoints.empty())
            return;
        std::vector<stl_triangle_vertex_indices> next;
        for (const auto& t : its.indices) {
            int m[3], split = 0;
            for (int e = 0; e < 3; ++e) {
                const auto it = midpoints.find(key(t[e], t[(e + 1) % 3]));
                m[e]          = it == midpoints.end() ? -1 : it->second;
                split += m[e] >= 0;
            }
            if (split == 0)
                next.push_back(t);
            else if (split == 3) {
                next.emplace_back(t[0], m[0], m[2]);
                next.emplace_back(m[0], t[1], m[1]);
                next.emplace_back(m[1], t[2], m[2]);
                next.emplace_back(m[0], m[1], m[2]);
            } else if (split == 1) {
                const int e = m[0] >= 0 ? 0 : m[1] >= 0 ? 1 : 2;
                next.emplace_back(t[e], m[e], t[(e + 2) % 3]);
                next.emplace_back(m[e], t[(e + 1) % 3], t[(e + 2) % 3]);
            } else {
                const int u = m[0] < 0 ? 0 : m[1] < 0 ? 1 : 2; // the edge left whole
                const int a = m[(u + 1) % 3], b = m[(u + 2) % 3];
                next.emplace_back(a, t[(u + 2) % 3], b);
                next.emplace_back(t[u], t[(u + 1) % 3], a);
                next.emplace_back(t[u], a, b);
            }
        }
        its.indices = std::move(next);
    }
}

std::vector<Surface> printed_surfaces(const std::vector<Body>& parts, const std::vector<Body>& negatives, const SolidTest& test, double line_width)
{
    std::vector<Surface> result;
    const bool           alone = parts.size() == 1 && negatives.empty();
    // Fine enough to place the edge of a covered area within two lines, and
    // coarse enough to keep large models to a few hundred thousand pieces.
    double area = 0.;
    for (const auto* bodies : {&parts, &negatives})
        for (const auto& body : *bodies)
            for (const auto& t : body.its.indices) {
                const Vec3f a = body.its.vertices[t[0]];
                area += 0.5 * double((body.its.vertices[t[1]] - a).cross(body.its.vertices[t[2]] - a).norm());
            }
    const double max_edge = std::max(2. * line_width, std::sqrt(area / 200000.));
    auto                 add = [&](indexed_triangle_set its, bool negative, int index) {
        Surface s;
        if (negative)
            its_flip_triangles(its);
        if (!alone)
            subdivide(its, max_edge);
        s.its       = std::move(its);
        s.normals   = its_face_normals(s.its);
        s.neighbors = its_face_neighbors(s.its);
        s.visible.assign(s.its.indices.size(), 1);
        s.areas.resize(s.its.indices.size());
        for (int f = 0; f < int(s.its.indices.size()); ++f) {
            s.areas[f]    = 0.5 * (s.vertex(f, 1) - s.vertex(f, 0)).cross(s.vertex(f, 2) - s.vertex(f, 0)).norm();
            if (alone)
                continue;
            const Vec3d c = s.centroid(f), n = s.normals[f].cast<double>();
            if (negative)
                s.visible[f] = test.inside_part(c - n * SURFACE_EPSILON) && !test.inside_negative(c - n * SURFACE_EPSILON, index);
            else
                s.visible[f] = !test.inside_part(c + n * SURFACE_EPSILON, index) && !test.inside_negative(c - n * SURFACE_EPSILON);
        }
        result.push_back(std::move(s));
    };
    for (size_t i = 0; i < parts.size(); ++i)
        add(parts[i].its, false, int(i));
    for (size_t i = 0; i < negatives.size(); ++i)
        add(negatives[i].its, true, int(i));
    return result;
}

// Connected regions of member faces; join decides whether two neighbours connect.
template<class Join> std::vector<std::vector<int>> regions(const Surface& s, const std::vector<char>& member, Join join)
{
    std::vector<std::vector<int>> result;
    std::vector<char>             seen(member.size(), 0);
    for (int start = 0; start < int(member.size()); ++start) {
        if (!member[start] || seen[start])
            continue;
        std::vector<int> region{start}, stack{start};
        seen[start] = 1;
        while (!stack.empty()) {
            const int f = stack.back();
            stack.pop_back();
            for (int e = 0; e < 3; ++e) {
                const int g = s.neighbors[f][e];
                if (g < 0 || seen[g] || !member[g] || !join(f, g))
                    continue;
                seen[g] = 1;
                region.push_back(g);
                stack.push_back(g);
            }
        }
        result.push_back(std::move(region));
    }
    return result;
}

double normal_angle(const Surface& s, int f, int g)
{
    return std::acos(std::clamp(double(s.normals[f].dot(s.normals[g])), -1., 1.));
}

// Half a line, coarser for large features so a grid stays about 1000 cells across.
double footprint_cell(const BoundingBoxf3& box, double line_width)
{
    return std::max(line_width / 2., std::max(box.size().x(), box.size().y()) / 1000.);
}

// The XY outline of faces or edges, marked on a grid. Steep faces project to
// many overlapping slivers, which make polygon unions very slow; a grid is
// robust and fine enough for a modifier. Vertical faces, whose projection has
// no area, still mark the cells along their edges.
class Footprint
{
public:
    Footprint(const BoundingBoxf3& box, double cell)
        : m_cell(cell)
        , m_origin(box.min.head<2>() - Vec2d::Constant(m_cell))
        , m_width(int(box.size().x() / m_cell) + 3)
        , m_height(int(box.size().y() / m_cell) + 3)
        , m_cells(size_t(m_width) * size_t(m_height), 0)
    {}
    void segment(const Vec3d& a, const Vec3d& b)
    {
        const int steps = int((b - a).head<2>().norm() / (m_cell / 2.)) + 1;
        for (int i = 0; i <= steps; ++i)
            mark(a.head<2>() + (b - a).head<2>() * (double(i) / steps));
    }
    void triangle(const Vec3d& a, const Vec3d& b, const Vec3d& c)
    {
        segment(a, b);
        segment(b, c);
        segment(c, a);
        // Cells whose centres lie inside the projected triangle.
        const Vec2d p0 = a.head<2>(), e1 = b.head<2>() - p0, e2 = c.head<2>() - p0;
        const double det = e1.x() * e2.y() - e1.y() * e2.x();
        if (std::abs(det) < 1e-12)
            return;
        const Vec2d lo = p0.cwiseMin(b.head<2>()).cwiseMin(c.head<2>()), hi = p0.cwiseMax(b.head<2>()).cwiseMax(c.head<2>());
        for (int y = cell(lo).y(); y <= cell(hi).y(); ++y)
            for (int x = cell(lo).x(); x <= cell(hi).x(); ++x) {
                const Vec2d  q = m_origin + Vec2d(x + 0.5, y + 0.5) * m_cell - p0;
                const double u = (q.x() * e2.y() - q.y() * e2.x()) / det, v = (e1.x() * q.y() - e1.y() * q.x()) / det;
                if (u >= 0. && v >= 0. && u + v <= 1.)
                    m_cells[size_t(y) * m_width + x] = 1;
            }
    }
    // A convex polygon, such as a triangle clipped to a band; it may collapse
    // to a segment or a point.
    void polygon(const std::vector<Vec3d>& corners)
    {
        if (corners.size() == 1)
            mark(corners.front().head<2>());
        else if (corners.size() == 2)
            segment(corners[0], corners[1]);
        for (size_t i = 1; i + 1 < corners.size(); ++i)
            triangle(corners[0], corners[i], corners[i + 1]);
    }
    // Marks the cells of a footprint whose grid lines up with this one.
    void add(const Footprint& other)
    {
        const int dx = int(std::lround((other.m_origin.x() - m_origin.x()) / m_cell));
        const int dy = int(std::lround((other.m_origin.y() - m_origin.y()) / m_cell));
        for (int y = 0; y < other.m_height; ++y)
            for (int x = 0; x < other.m_width; ++x)
                if (other.m_cells[size_t(y) * other.m_width + x] && x + dx >= 0 && y + dy >= 0 && x + dx < m_width && y + dy < m_height)
                    m_cells[size_t(y + dy) * m_width + x + dx] = 1;
    }
    // Each row's runs of cells become rectangles, overlapping their neighbours
    // slightly so the union never meets exactly coincident edges.
    ExPolygons polygons() const
    {
        Polygons   runs;
        const auto overlap = coord_t(10);
        for (int y = 0; y < m_height; ++y)
            for (int x = 0; x < m_width;) {
                if (!m_cells[size_t(y) * m_width + x]) {
                    ++x;
                    continue;
                }
                int end = x;
                while (end < m_width && m_cells[size_t(y) * m_width + end])
                    ++end;
                const Point lo = Point::new_scale(m_origin.x() + x * m_cell, m_origin.y() + y * m_cell) - Point(overlap, overlap);
                const Point hi = Point::new_scale(m_origin.x() + end * m_cell, m_origin.y() + (y + 1) * m_cell) + Point(overlap, overlap);
                runs.push_back(Polygon({lo, Point(hi.x(), lo.y()), hi, Point(lo.x(), hi.y())}));
                x = end;
            }
        return union_ex(runs);
    }

private:
    Vec2i32 cell(const Vec2d& p) const
    {
        const Vec2d c = (p - m_origin) / m_cell;
        return Vec2i32(std::clamp(int(c.x()), 0, m_width - 1), std::clamp(int(c.y()), 0, m_height - 1));
    }
    void mark(const Vec2d& p)
    {
        const auto c = cell(p);
        m_cells[size_t(c.y()) * m_width + c.x()] = 1;
    }
    double            m_cell;
    Vec2d             m_origin;
    int               m_width, m_height;
    std::vector<char> m_cells;
};

// Features are cut into at most this many bands: enough for a modifier to follow
// a slope within a millimetre or so, few enough to keep reports and meshes light.
constexpr int MAX_BANDS = 64;

// The part of a convex polygon on one side of a level plane.
std::vector<Vec3d> clip_z(const std::vector<Vec3d>& polygon, double z, bool above)
{
    std::vector<Vec3d> result;
    for (size_t i = 0; i < polygon.size(); ++i) {
        const Vec3d& a    = polygon[i];
        const Vec3d& b    = polygon[(i + 1) % polygon.size()];
        const bool   in_a = above ? a.z() >= z : a.z() <= z;
        const bool   in_b = above ? b.z() >= z : b.z() <= z;
        if (in_a)
            result.push_back(a);
        if (in_a != in_b)
            result.push_back(a + (b - a) * ((z - a.z()) / (b.z() - a.z())));
    }
    return result;
}

// World-mm triangles; an edge is a triangle whose last two corners coincide.
using Triangles = std::vector<std::array<Vec3d, 3>>;

// The outline of triangles band by band, about a layer per band, and the whole
// footprint they add up to. Each triangle is clipped to the bands it crosses, so
// a slope becomes a narrow strip in each band instead of one block.
void set_outline(ModelFeature& feature, const Triangles& triangles, const FeatureParams& p)
{
    const auto&  box  = feature.box;
    const double cell = footprint_cell(box, p.line_width);
    Footprint    whole(box, cell);
    const double height = box.size().z();
    const int    count  = std::clamp(int(std::ceil(height / p.layer_height)), 1, MAX_BANDS);
    const double band   = height / count;
    auto         index  = [&](double z) { return band > 0. ? std::clamp(int((z - box.min.z()) / band), 0, count - 1) : 0; };
    std::vector<std::vector<size_t>> members(count);
    for (size_t i = 0; i < triangles.size(); ++i) {
        const auto range = std::minmax({triangles[i][0].z(), triangles[i][1].z(), triangles[i][2].z()});
        for (int k = index(range.first); k <= index(range.second); ++k)
            members[k].push_back(i);
    }
    for (int k = 0; k < count; ++k) {
        const double                    z0 = box.min.z() + k * band, z1 = k + 1 == count ? box.max.z() : box.min.z() + (k + 1) * band;
        std::vector<std::vector<Vec3d>> pieces;
        BoundingBoxf3                   extent;
        for (size_t i : members[k]) {
            const auto& t     = triangles[i];
            auto        piece = clip_z(clip_z({t[0], t[1], t[2]}, z0, true), z1, false);
            for (const auto& corner : piece)
                extent.merge(corner);
            if (!piece.empty())
                pieces.push_back(std::move(piece));
        }
        if (pieces.empty())
            continue;
        // Cells line up with the whole footprint's, so a straight wall gives the
        // same outline in every band.
        BoundingBoxf3 grid = extent;
        grid.min.head<2>() = box.min.head<2>() + ((extent.min.head<2>() - box.min.head<2>()) / cell).array().floor().matrix() * cell;
        Footprint footprint(grid, cell);
        for (const auto& piece : pieces)
            footprint.polygon(piece);
        whole.add(footprint);
        feature.slabs.push_back({extent.min.z(), extent.max.z(), footprint.polygons()});
    }
    feature.footprint = whole.polygons();
}

// A feature whose outline is drawn later, in parallel with the others: from the
// faces of a surface, or from triangles when there is no surface.
struct Pending
{
    ModelFeature     feature;
    const Surface*   surface = nullptr;
    std::vector<int> faces;
    Triangles        triangles;
};

Pending face_feature(const std::string& kind, const Surface& s, const std::vector<int>& faces)
{
    Pending item{{}, &s, faces, {}};
    double  area = 0.;
    for (int f : faces) {
        for (int corner = 0; corner < 3; ++corner)
            item.feature.box.merge(s.vertex(f, corner));
        area += s.areas[f];
    }
    item.feature.kind                 = kind;
    item.feature.measures["area_mm2"] = round_to(area, 0.01);
    item.feature.significance         = area;
    return item;
}

// Outlines are the costly part of the face pass and independent of each other.
void outline_all(std::vector<Pending>& pending, const FeatureParams& p, std::vector<ModelFeature>& out)
{
    tbb::parallel_for(tbb::blocked_range<size_t>(0, pending.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            auto& item = pending[i];
            if (item.surface)
                for (int f : item.faces)
                    item.triangles.push_back({item.surface->vertex(f, 0), item.surface->vertex(f, 1), item.surface->vertex(f, 2)});
            set_outline(item.feature, item.triangles, p);
            item.triangles = Triangles();
        }
    });
    for (auto& item : pending)
        out.push_back(std::move(item.feature));
}

// Largest angle between two face normals of a region, approximated from the
// largest face's normal and the normal farthest from it.
double normal_spread(const Surface& s, const std::vector<int>& faces)
{
    const int seed = *std::max_element(faces.begin(), faces.end(), [&](int a, int b) { return s.areas[a] < s.areas[b]; });
    int       farthest = seed;
    for (int f : faces)
        if (normal_angle(s, seed, f) > normal_angle(s, seed, farthest))
            farthest = f;
    double spread = 0.;
    for (int f : faces)
        spread = std::max(spread, normal_angle(s, farthest, f));
    return spread;
}

void detect_faces(const std::vector<Surface>& surfaces, const FeatureParams& p, double bed_z, std::vector<ModelFeature>& out)
{
    // The slicer grades overhanging walls by how much of the line hangs over
    // air, from fully supported to beyond half a nozzle outside the layer below
    // (PerimeterGenerator::generate_lower_polygons_series).
    const double grading_width  = (p.line_width + p.nozzle_diameter) / 2.;
    const double first_slice_z  = bed_z + p.first_layer_height / 2.;
    const double shallow_limit  = std::atan(p.layer_height / p.line_width);
    const double min_area       = p.line_width * p.line_width;
    auto         unsupported    = [&](double angle_from_vertical) {
        return angle_from_vertical >= PI / 2. - 1e-9 ? 1. : std::min(1., p.layer_height * std::tan(angle_from_vertical) / grading_width);
    };
    std::vector<Pending> pending;
    for (const auto& s : surfaces) {
        const size_t      n = s.its.indices.size();
        std::vector<char> overhang(n, 0), shallow(n, 0), flat(n, 0), wall(n, 0), top(n, 0);
        for (size_t f = 0; f < n; ++f) {
            if (!s.visible[f] || s.areas[f] <= 0.)
                continue;
            const double nz = s.normals[f].z();
            if (nz < 0.) {
                const double highest = std::max({s.vertex(int(f), 0).z(), s.vertex(int(f), 1).z(), s.vertex(int(f), 2).z()});
                overhang[f]          = highest > first_slice_z && unsupported(std::asin(std::min(1., -nz))) >= 0.5;
            } else {
                const double slope = std::acos(std::min(1., nz));
                flat[f]            = slope < FLAT_TOLERANCE;
                shallow[f]         = !flat[f] && slope < shallow_limit;
            }
            wall[f] = std::abs(nz) < 0.5;
            top[f]  = nz >= 0.5;
        }
        const auto any = [](int, int) { return true; };
        for (const auto& faces : regions(s, overhang, any)) {
            auto   item    = face_feature("overhang", s, faces);
            auto&  feature = item.feature;
            double lowest = PI, steepest = 0.;
            for (int f : faces) {
                const double angle = std::asin(std::min(1., double(-s.normals[f].z())));
                lowest             = std::min(lowest, angle);
                steepest           = std::max(steepest, angle);
            }
            if (feature.significance < min_area)
                continue;
            const double fraction                    = unsupported(steepest);
            feature.measures["angle_from_vertical_deg"] = {degrees(lowest), degrees(steepest)};
            feature.measures["unsupported_percent"]     = round_to(100. * fraction, 1.);
            feature.measures["overhang_speed_setting"]  = fraction >= 0.75 ? "overhang_4_4_speed" : "overhang_3_4_speed";
            feature.measures["needs_support"]           = 90. - steepest * 180. / PI < p.support_angle;
            pending.push_back(std::move(item));
        }
        for (const auto& faces : regions(s, shallow, any)) {
            auto   item    = face_feature("shallow_slope", s, faces);
            auto&  feature = item.feature;
            double lowest  = PI / 2., highest = 0.;
            for (int f : faces) {
                const double slope = std::acos(std::min(1., double(s.normals[f].z())));
                lowest             = std::min(lowest, slope);
                highest            = std::max(highest, slope);
            }
            if (feature.significance < min_area)
                continue;
            feature.measures["slope_deg"]           = {degrees(lowest), degrees(highest)};
            feature.measures["widest_step_mm"]      = round_to(p.layer_height / std::tan(lowest), 0.01);
            pending.push_back(std::move(item));
        }
        for (const auto& faces : regions(s, flat, any)) {
            auto  item    = face_feature("flat_top", s, faces);
            auto& feature = item.feature;
            if (feature.significance < min_area)
                continue;
            feature.measures["z_mm"] = round_to(feature.box.max.z(), 0.01);
            pending.push_back(std::move(item));
        }
        for (const auto* orientation : {"wall", "top"}) {
            const auto& member = std::string(orientation) == "wall" ? wall : top;
            const auto grown = regions(s, member, [&](int f, int g) { return normal_angle(s, f, g) < SHARP_ANGLE; });
            for (const auto& faces : grown) {
                const double spread = normal_spread(s, faces);
                if (spread < SHARP_ANGLE)
                    continue;
                auto  item    = face_feature("curved_surface", s, faces);
                auto& feature = item.feature;
                if (feature.significance < min_area)
                    continue;
                feature.measures["orientation"]      = orientation;
                feature.measures["normal_spread_deg"] = degrees(spread);
                pending.push_back(std::move(item));
            }
        }
        // Sharp, mostly vertical edges: where seams hide (concave) and where
        // ringing starts (convex). Chains join edges that share a vertex.
        struct Edge
        {
            int    a, b;
            bool   convex;
            double angle;
        };
        std::vector<Edge> edges;
        for (int f = 0; f < int(n); ++f)
            for (int e = 0; e < 3; ++e) {
                const int g = s.neighbors[f][e];
                if (g <= f || !s.visible[f] || !s.visible[g])
                    continue;
                const double angle = normal_angle(s, f, g);
                if (angle < SHARP_ANGLE)
                    continue;
                const int   a = int(s.its.indices[f][e]), b = int(s.its.indices[f][(e + 1) % 3]);
                const Vec3d d = s.its.vertices[b].cast<double>() - s.its.vertices[a].cast<double>();
                if (std::abs(d.z()) < d.head<2>().norm())
                    continue;
                int opposite = 0;
                for (int c = 0; c < 3; ++c)
                    if (int(s.its.indices[g][c]) != a && int(s.its.indices[g][c]) != b)
                        opposite = int(s.its.indices[g][c]);
                const bool convex = (s.its.vertices[opposite].cast<double>() - s.its.vertices[a].cast<double>())
                                        .dot(s.normals[f].cast<double>()) < 0.;
                edges.push_back({a, b, convex, angle});
            }
        std::vector<int> parent(edges.size());
        std::iota(parent.begin(), parent.end(), 0);
        // Not recursive: a long chain of edges would otherwise be as deep a call stack.
        auto root = [&](int i) {
            for (; parent[i] != i; i = parent[i])
                parent[i] = parent[parent[i]];
            return i;
        };
        std::map<std::pair<int, bool>, int> by_vertex;
        for (int i = 0; i < int(edges.size()); ++i)
            for (int v : {edges[i].a, edges[i].b}) {
                auto [it, inserted] = by_vertex.emplace(std::make_pair(v, edges[i].convex), i);
                if (!inserted)
                    parent[root(i)] = root(it->second);
            }
        std::map<int, std::vector<int>> chains;
        for (int i = 0; i < int(edges.size()); ++i)
            chains[root(i)].push_back(i);
        for (const auto& [chain_root, members] : chains) {
            Pending item;
            auto&   feature = item.feature;
            double  length = 0., angle = 0.;
            auto         end    = [&](int i, bool second) { return s.its.vertices[second ? edges[i].b : edges[i].a].cast<double>(); };
            for (int i : members) {
                feature.box.merge(end(i, false));
                feature.box.merge(end(i, true));
                length += (end(i, true) - end(i, false)).norm();
                angle = std::max(angle, edges[i].angle);
            }
            if (length < p.layer_height)
                continue;
            for (int i : members)
                item.triangles.push_back({end(i, false), end(i, true), end(i, true)});
            feature.kind              = "sharp_edge";
            feature.measures          = {{"length_mm", round_to(length, 0.01)},
                                         {"angle_between_faces_deg", degrees(angle)},
                                         {"convex", edges[members.front()].convex}};
            feature.significance      = length;
            pending.push_back(std::move(item));
        }
    }
    outline_all(pending, p, out);
}

// ---------------------------------------------------------------- layers ----

struct SliceLayer
{
    double                  z_lo = 0., z_hi = 0.; // world mm
    ExPolygons              solid;
    std::vector<ExPolygons> parts; // per model part, kept only for material boundaries
};

// Everything slice_layers takes from the settings: the layer boundaries the
// slicer plans, bottom up in pairs above the object's base, and the closing
// radius it applies to each slice. The report's key hashes exactly this.
struct LayerGrid
{
    std::vector<coordf_t> bounds;
    float                 closing_radius = 0.f;
};

LayerGrid layer_grid(const ModelObject& object, size_t instance, const DynamicPrintConfig& config)
{
    const auto            height = object.instance_bounding_box(instance).size().z();
    SlicingParameters     params = PrintObject::slicing_parameters(config, object, float(height), Vec3d::Ones());
    std::vector<coordf_t> profile;
    PrintObject::update_layer_height_profile(object, params, profile);
    LayerGrid grid{generate_object_layers(params, profile, config.has("precise_z_height") && config.opt_bool("precise_z_height"))};
    if (config.has("slice_closing_radius"))
        grid.closing_radius = float(config.opt_float("slice_closing_radius"));
    return grid;
}

std::vector<SliceLayer> slice_layers(const ModelObject&        object,
                                     size_t                    instance,
                                     const DynamicPrintConfig& config,
                                     bool                      keep_parts,
                                     const std::function<void()>& cancel)
{
    const auto              box    = object.instance_bounding_box(instance);
    const auto              grid   = layer_grid(object, instance, config);
    const auto&             bounds = grid.bounds;
    std::vector<SliceLayer> layers(bounds.size() / 2);
    std::vector<float>      zs(layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        layers[i].z_lo = box.min.z() + bounds[2 * i];
        layers[i].z_hi = box.min.z() + bounds[2 * i + 1];
        zs[i]          = float((layers[i].z_lo + layers[i].z_hi) / 2.);
    }
    MeshSlicingParamsEx slicing;
    slicing.closing_radius = grid.closing_radius;
    const auto& inst = *object.instances[instance];
    std::vector<std::vector<ExPolygons>> part_slices, negative_slices;
    for (const auto* volume : object.volumes) {
        if (!volume->is_model_part() && volume->type() != ModelVolumeType::NEGATIVE_VOLUME)
            continue;
        indexed_triangle_set its = volume->mesh().its;
        slicing.trafo            = inst.get_matrix() * volume->get_matrix();
        if (slicing.trafo.rotation().determinant() < 0.)
            its_flip_triangles(its);
        (volume->is_model_part() ? part_slices : negative_slices).push_back(slice_mesh_ex(its, zs, slicing, cancel ? cancel : [] {}));
    }
    for (size_t i = 0; i < layers.size(); ++i) {
        ExPolygons parts, negatives;
        for (const auto& slices : part_slices) {
            append(parts, slices[i]);
            if (keep_parts)
                layers[i].parts.push_back(slices[i]);
        }
        for (const auto& slices : negative_slices)
            append(negatives, slices[i]);
        layers[i].solid = negatives.empty() ? union_ex(parts) : diff_ex(union_ex(parts), negatives);
        if (keep_parts && !negatives.empty())
            for (auto& part : layers[i].parts)
                part = diff_ex(part, negatives);
    }
    return layers;
}

struct Island
{
    size_t    layer;
    double    z_lo, z_hi;
    ExPolygon shape;
};

// Islands of consecutive layers that overlap belong to one feature.
std::vector<std::vector<size_t>> group_islands(const std::vector<Island>& islands)
{
    std::vector<size_t> parent(islands.size());
    std::iota(parent.begin(), parent.end(), size_t(0));
    auto root = [&](size_t i) {
        for (; parent[i] != i; i = parent[i])
            parent[i] = parent[parent[i]];
        return i;
    };
    std::map<size_t, std::vector<size_t>> by_layer;
    for (size_t i = 0; i < islands.size(); ++i)
        by_layer[islands[i].layer].push_back(i);
    for (const auto& [layer, members] : by_layer) {
        const auto below = by_layer.find(layer - 1);
        if (layer == 0 || below == by_layer.end())
            continue;
        for (size_t i : members)
            for (size_t j : below->second)
                if (get_extents(islands[i].shape).overlap(get_extents(islands[j].shape)) &&
                    !intersection_ex(ExPolygons{islands[i].shape}, ExPolygons{islands[j].shape}).empty())
                    parent[root(i)] = root(j);
    }
    std::map<size_t, std::vector<size_t>> groups;
    for (size_t i = 0; i < islands.size(); ++i)
        groups[root(i)].push_back(i);
    std::vector<std::vector<size_t>> result;
    for (auto& [group_root, members] : groups)
        result.push_back(std::move(members));
    return result;
}

// The union of shapes that largely cover each other, as one wall's outline does on each of its layers.
// Clipper slows down sharply when hundreds of outlines nearly coincide (fourteen of the eighteen seconds
// a two-million-triangle piece took at 0.08 mm layers), so they are joined a few at a time. Each set is
// a union already.
ExPolygons merged(std::vector<ExPolygons> sets)
{
    constexpr size_t AT_ONCE = 4;
    while (sets.size() > 1) {
        std::vector<ExPolygons> next((sets.size() + AT_ONCE - 1) / AT_ONCE);
        tbb::parallel_for(size_t(0), next.size(), [&](size_t i) {
            ExPolygons all;
            for (size_t k = AT_ONCE * i; k < std::min(sets.size(), AT_ONCE * (i + 1)); ++k)
                append(all, std::move(sets[k]));
            next[i] = union_ex(all);
        });
        sets = std::move(next);
    }
    return sets.empty() ? ExPolygons{} : std::move(sets.front());
}

ModelFeature island_feature(const std::string& kind, const std::vector<Island>& islands, const std::vector<size_t>& group)
{
    ModelFeature feature;
    feature.kind  = kind;
    double lo = std::numeric_limits<double>::max(), hi = std::numeric_limits<double>::lowest(), largest = 0.;
    std::set<size_t> layers;
    for (size_t i : group) {
        lo      = std::min(lo, islands[i].z_lo);
        hi      = std::max(hi, islands[i].z_hi);
        largest = std::max(largest, mm2(islands[i].shape.area()));
        layers.insert(islands[i].layer);
    }
    // Consecutive layers share a slab, at most MAX_BANDS of them.
    const size_t                  first = *layers.begin(), per_slab = (*layers.rbegin() - first) / MAX_BANDS + 1;
    std::map<size_t, FeatureSlab> slabs;
    for (size_t i : group) {
        const auto [it, created] = slabs.try_emplace((islands[i].layer - first) / per_slab);
        auto& slab               = it->second;
        slab.z_lo                = created ? islands[i].z_lo : std::min(slab.z_lo, islands[i].z_lo);
        slab.z_hi                = created ? islands[i].z_hi : std::max(slab.z_hi, islands[i].z_hi);
        slab.shape.push_back(islands[i].shape);
    }
    std::vector<FeatureSlab*> each;
    for (auto& [index, slab] : slabs)
        each.push_back(&slab);
    tbb::parallel_for(size_t(0), each.size(), [&](size_t k) { each[k]->shape = union_ex(each[k]->shape); });
    // Seen from above, the feature is its slabs together.
    std::vector<ExPolygons> shapes;
    for (const auto* slab : each)
        shapes.push_back(slab->shape);
    feature.footprint = merged(std::move(shapes));
    for (auto* slab : each)
        feature.slabs.push_back(std::move(*slab));
    const auto extents = get_extents(feature.footprint);
    feature.box        = BoundingBoxf3(Vec3d(unscaled(extents.min.x()), unscaled(extents.min.y()), lo),
                                       Vec3d(unscaled(extents.max.x()), unscaled(extents.max.y()), hi));
    feature.measures   = {{"layers", layers.size()}, {"largest_area_mm2", round_to(largest, 0.01)}};
    feature.significance = largest * double(layers.size());
    return feature;
}

void add_islands(const std::string& kind, const std::vector<Island>& islands, std::vector<ModelFeature>& out,
                 const std::function<void(ModelFeature&, const std::vector<size_t>&)>& measure = {})
{
    for (const auto& group : group_islands(islands)) {
        auto feature = island_feature(kind, islands, group);
        if (measure)
            measure(feature, group);
        out.push_back(std::move(feature));
    }
}

// Minimum width of a convex polygon (rotating calipers, brute force).
double min_width(const Polygon& hull)
{
    double best = std::numeric_limits<double>::max();
    for (size_t i = 0; i < hull.points.size(); ++i) {
        const Vec2d a = hull.points[i].cast<double>(), b = hull.points[(i + 1) % hull.points.size()].cast<double>();
        const Vec2d d = (b - a).normalized();
        double      reach = 0.;
        for (const auto& point : hull.points)
            reach = std::max(reach, std::abs(d.x() * (point.y() - a.y()) - d.y() * (point.x() - a.x())));
        best = std::min(best, reach);
    }
    return unscaled(best);
}

// cancel is asked once a layer: this is the longest stage for a large object, and stopping it must not wait.
// lap is told when each part of the work ends, so that its time can be noted.
void detect_layers(const std::vector<SliceLayer>& layers, const FeatureParams& p, double object_height, std::vector<ModelFeature>& out,
                   const std::function<void()>& cancel, const std::function<void(const char*)>& lap)
{
    if (layers.empty())
        return;
    const float  w        = float(scale_(p.line_width));
    const double min_area = p.line_width * p.line_width;
    auto         keep     = [&](const ExPolygon& shape) { return mm2(shape.area()) >= min_area; };

    // Bed contact: the first layer, its sharp corners and how tall the part is
    // compared with its narrowest base.
    {
        const auto& first = layers.front();
        ModelFeature feature;
        feature.kind      = "bed_contact";
        feature.footprint = first.solid;
        const auto extents = get_extents(first.solid);
        feature.box = BoundingBoxf3(Vec3d(unscaled(extents.min.x()), unscaled(extents.min.y()), first.z_lo),
                                    Vec3d(unscaled(extents.max.x()), unscaled(extents.max.y()), first.z_hi));
        double area = 0.;
        json   corners = json::array();
        size_t sharp   = 0;
        for (const auto& island : first.solid) {
            area += mm2(island.area());
            Polygon contour = island.contour;
            const auto simplified = contour.simplify(scale_(p.ear_detection));
            if (!simplified.empty())
                contour = simplified.front();
            const auto& pts = contour.points;
            for (size_t i = 0; i < pts.size(); ++i) {
                const Vec2d prev = pts[(i + pts.size() - 1) % pts.size()].cast<double>(), cur = pts[i].cast<double>(),
                            next = pts[(i + 1) % pts.size()].cast<double>();
                const Vec2d u = prev - cur, v = next - cur;
                if (u.x() * v.y() - u.y() * v.x() > 0.) // concave on a CCW contour
                    continue;
                const double angle = std::acos(std::clamp(u.normalized().dot(v.normalized()), -1., 1.)) * 180. / PI;
                if (angle > p.ear_max_angle)
                    continue;
                ++sharp;
                if (corners.size() < 8)
                    corners.push_back({round_to(unscaled(cur.x()), 0.01), round_to(unscaled(cur.y()), 0.01)});
            }
        }
        Points points;
        for (const auto& island : first.solid)
            append(points, island.contour.points);
        const double width = points.size() >= 3 ? min_width(Geometry::convex_hull(points)) : 0.;
        feature.measures   = {{"area_mm2", round_to(area, 0.01)},
                              {"islands", first.solid.size()},
                              {"narrowest_base_mm", round_to(width, 0.01)},
                              {"height_mm", round_to(object_height, 0.01)},
                              {"height_to_base", width > 0. ? round_to(object_height / width, 0.01) : 0.},
                              {"sharp_corners", sharp},
                              {"sharp_corner_points_mm", corners}};
        feature.significance = area;
        out.push_back(std::move(feature));
    }

    std::vector<Island> bridges, floating, thin, fine, small, plates, gaps;
    std::map<size_t, double> bridge_span, bridge_angle;
    const double small_r      = DEFAULT_SMALL_PERIMETER_R;
    const double small_length = scale_(2. * PI * small_r);
    // Layers are independent here; collect per layer in parallel, merge in order.
    struct Found
    {
        std::vector<Island> bridges, floating, thin, fine, small, gaps;
        std::vector<double> spans, angles;
    };
    std::vector<Found> found(layers.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            cancel();
            const auto& layer = layers[i];
            auto&       here  = found[i];
            auto        add   = [&](std::vector<Island>& list, const ExPolygons& shapes) {
                for (const auto& shape : shapes)
                    if (keep(shape))
                        list.push_back({i, layer.z_lo, layer.z_hi, shape});
            };
            if (i > 0) {
                // Areas over air. Those that reach less than a line width beyond the
                // layer below are overhanging walls, which the face pass grades.
                const auto& lower  = layers[i - 1].solid;
                const auto  beyond = diff_ex(layer.solid, offset_ex(lower, w));
                for (const auto& island : beyond.empty() ? ExPolygons{} : diff_ex(layer.solid, lower)) {
                    double reach = 0.;
                    for (const auto& part : intersection_ex(ExPolygons{island}, beyond))
                        reach += mm2(part.area());
                    if (reach < min_area)
                        continue;
                    if (intersection_ex(offset_ex(island, w / 2.f), lower).empty()) {
                        here.floating.push_back({i, layer.z_lo, layer.z_hi, island});
                        continue;
                    }
                    // The detector grows the area itself to find anchors on the layer
                    // below; a bridge needs them at both ends.
                    BridgeDetector detector(island, lower, coord_t(w));
                    if (!detector.detect_angle())
                        continue;
                    // Coverage keeps the strips that reach two separate anchors. Most
                    // of a bridge spans like that; a cantilever's lines only run along
                    // its one anchored edge.
                    double spanned = 0.;
                    for (const auto& part : intersection_ex(union_ex(detector.coverage()), ExPolygons{island}))
                        spanned += part.area();
                    if (spanned < 0.5 * island.area())
                        continue;
                    ExPolygon aligned = island;
                    aligned.rotate(-detector.angle);
                    here.spans.push_back(unscaled(get_extents(aligned).size().x()));
                    here.angles.push_back(detector.angle);
                    here.bridges.push_back({i, layer.z_lo, layer.z_hi, island});
                }
            }
            const auto too_fine = diff_ex(layer.solid, opening_ex(layer.solid, w / 2.f));
            add(here.fine, too_fine);
            add(here.thin, diff_ex(diff_ex(layer.solid, opening_ex(layer.solid, w)), offset_ex(too_fine, w / 4.f)));
            for (const auto& island : layer.solid)
                if (island.contour.length() <= small_length)
                    here.small.push_back({i, layer.z_lo, layer.z_hi, island});
            add(here.gaps, diff_ex(closing_ex(layer.solid, w / 2.f), layer.solid));
        }
    });
    for (auto& layer : found) {
        for (size_t k = 0; k < layer.bridges.size(); ++k) {
            bridge_span[bridges.size()]  = layer.spans[k];
            bridge_angle[bridges.size()] = layer.angles[k];
            bridges.push_back(std::move(layer.bridges[k]));
        }
        for (auto [from, to] : {std::make_pair(&layer.floating, &floating), std::make_pair(&layer.thin, &thin),
                                std::make_pair(&layer.fine, &fine), std::make_pair(&layer.small, &small), std::make_pair(&layer.gaps, &gaps)})
            to->insert(to->end(), std::make_move_iterator(from->begin()), std::make_move_iterator(from->end()));
    }
    lap("each layer");
    // Thin plates: a bottom surface that becomes a top surface within fewer
    // layers than the top and bottom shells together.
    // Two layers of a round wall are never quite the same outline, and what one has that the other
    // lacks is a film nanometres wide. It is no surface, an offset of it comes out wider than it is,
    // and there is one on every layer: only pieces of at least one line width squared go on.
    auto surfaces = [&](ExPolygons shapes) {
        shapes.erase(std::remove_if(shapes.begin(), shapes.end(), [&](const ExPolygon& shape) { return !keep(shape); }), shapes.end());
        return shapes;
    };
    std::vector<ExPolygons> bottoms(layers.size()), tops(layers.size());
    tbb::parallel_for(tbb::blocked_range<size_t>(0, layers.size()), [&](const tbb::blocked_range<size_t>& range) {
        for (size_t i = range.begin(); i < range.end(); ++i) {
            cancel();
            bottoms[i] = surfaces(i == 0 ? layers[i].solid : diff_ex(layers[i].solid, layers[i - 1].solid));
            tops[i]    = surfaces(i + 1 == layers.size() ? layers[i].solid : diff_ex(layers[i].solid, layers[i + 1].solid));
        }
    });
    lap("tops and bottoms");
    std::map<size_t, double> plate_thickness;
    for (size_t b = 0; b < layers.size(); ++b) {
        if (bottoms[b].empty())
            continue;
        cancel();
        ExPolygons claimed;
        for (size_t t = b; t < layers.size() && int(t - b) < p.shell_layers - 1; ++t) {
            if (tops[t].empty())
                continue;
            // Slivers narrower than two lines, such as a sphere's equator, print
            // as walls rather than top and bottom shells. An opening never reaches
            // past the shape it opens: cut back to that shape, a wrong offset of a
            // thin piece cannot add area.
            const auto shared = surfaces(diff_ex(intersection_ex(bottoms[b], tops[t]), claimed));
            if (!shared.empty())
                for (const auto& patch : intersection_ex(opening_ex(shared, w), shared))
                    if (keep(patch)) {
                        plate_thickness[plates.size()] = layers[t].z_hi - layers[b].z_lo;
                        plates.push_back({b, layers[b].z_lo, layers[t].z_hi, patch});
                    }
            append(claimed, tops[t]);
        }
    }

    lap("plates");
    add_islands("bridge", bridges, out, [&](ModelFeature& f, const std::vector<size_t>& group) {
        double span = 0., angle = 0.;
        for (size_t i : group)
            if (bridge_span[i] > span) {
                span  = bridge_span[i];
                angle = bridge_angle[i];
            }
        f.measures["span_mm"]   = round_to(span, 0.01);
        f.measures["direction_deg"] = degrees(angle);
    });
    add_islands("floating", floating, out);
    add_islands("thin_wall", thin, out, [&](ModelFeature& f, const std::vector<size_t>&) {
        f.measures["narrower_than_mm"] = round_to(2. * p.line_width, 0.01);
    });
    add_islands("fine_detail", fine, out, [&](ModelFeature& f, const std::vector<size_t>&) {
        f.measures["narrower_than_mm"] = round_to(p.line_width, 0.01);
    });
    add_islands("small_section", small, out, [&](ModelFeature& f, const std::vector<size_t>& group) {
        double outline = 0.;
        for (size_t i : group)
            outline = std::max(outline, unscaled(small[i].shape.contour.length()));
        f.measures["longest_outline_mm"] = round_to(outline, 0.01);
        f.measures["outline_limit_mm"]   = round_to(2. * PI * small_r, 0.01);
        // small_perimeter_threshold is a radius: a loop is small up to 2 pi times it.
        f.measures["threshold_to_cover_mm"] = std::ceil(outline / (2. * PI) * 10.) / 10.;
        f.significance                   = f.box.size().z();
    });
    lap("joining walls and sections");
    add_islands("thin_plate", plates, out, [&](ModelFeature& f, const std::vector<size_t>& group) {
        double thinnest = std::numeric_limits<double>::max();
        for (size_t i : group)
            thinnest = std::min(thinnest, plate_thickness[i]);
        f.measures["thinnest_mm"]  = round_to(thinnest, 0.01);
        f.measures["shell_layers"] = p.shell_layers;
    });
    add_islands("narrow_gap", gaps, out, [&](ModelFeature& f, const std::vector<size_t>&) {
        f.measures["narrower_than_mm"] = round_to(p.line_width, 0.01);
    });

    lap("joining layers");
    // Holes in the slices: open at an end they are holes, capped at both ends
    // enclosed cavities.
    std::vector<Island> holes;
    for (size_t i = 0; i < layers.size(); ++i)
        for (const auto& island : layers[i].solid)
            for (Polygon hole : island.holes) {
                hole.reverse();
                ExPolygon shape(hole);
                if (2. * std::sqrt(mm2(shape.area()) / PI) >= p.line_width)
                    holes.push_back({i, layers[i].z_lo, layers[i].z_hi, std::move(shape)});
            }
    for (const auto& group : group_islands(holes)) {
        size_t first = holes[group.front()].layer, last = first;
        for (size_t i : group) {
            first = std::min(first, holes[i].layer);
            last  = std::max(last, holes[i].layer);
        }
        auto covered = [&](size_t layer, size_t neighbour) {
            ExPolygons shapes;
            for (size_t i : group)
                if (holes[i].layer == layer)
                    shapes.push_back(holes[i].shape);
            double total = 0.;
            for (const auto& shape : shapes)
                total += shape.area();
            double open = 0.;
            for (const auto& shape : diff_ex(shapes, layers[neighbour].solid))
                open += shape.area();
            return open < 0.05 * total;
        };
        const bool capped_below = first > 0 && covered(first, first - 1);
        const bool capped_above = last + 1 < layers.size() && covered(last, last + 1);
        auto       feature      = island_feature(capped_below && capped_above ? "cavity" : "vertical_hole", holes, group);
        double     narrowest = std::numeric_limits<double>::max(), volume = 0.;
        const ExPolygon* narrow = nullptr;
        for (size_t i : group) {
            const double area = mm2(holes[i].shape.area());
            volume += area * (holes[i].z_hi - holes[i].z_lo);
            if (area < narrowest) {
                narrowest = area;
                narrow    = &holes[i].shape;
            }
        }
        if (feature.kind == "cavity") {
            feature.measures["volume_mm3"] = round_to(volume, 0.1);
        } else {
            const double perimeter               = unscaled(narrow->contour.length());
            feature.measures["diameter_mm"]      = round_to(2. * std::sqrt(narrowest / PI), 0.01);
            feature.measures["circularity"]      = round_to(4. * PI * narrowest / (perimeter * perimeter), 0.01);
            feature.measures["depth_mm"]         = round_to(feature.box.size().z(), 0.01);
            feature.measures["open_at_bottom"]   = !capped_below;
            feature.measures["open_at_top"]      = !capped_above;
        }
        out.push_back(std::move(feature));
    }
}

// Where parts with different filaments meet: the band of one part within a line
// width of the other.
void detect_material_boundaries(const std::vector<SliceLayer>& layers, const std::vector<Body>& parts, const FeatureParams& p,
                                std::vector<ModelFeature>& out)
{
    const float w = float(scale_(p.line_width));
    for (size_t a = 0; a < parts.size(); ++a)
        for (size_t b = a + 1; b < parts.size(); ++b) {
            if (parts[a].filament == parts[b].filament)
                continue;
            std::vector<Island> bands;
            for (size_t i = 0; i < layers.size(); ++i)
                for (const auto& band : intersection_ex(offset_ex(layers[i].parts[a], w), layers[i].parts[b]))
                    if (mm2(band.area()) >= p.line_width * p.line_width)
                        bands.push_back({i, layers[i].z_lo, layers[i].z_hi, band});
            add_islands("material_boundary", bands, out, [&](ModelFeature& f, const std::vector<size_t>&) {
                f.measures["filaments"] = {parts[a].filament, parts[b].filament};
                f.measures["part_ids"]  = {parts[a].id, parts[b].id};
            });
        }
}

// Horizontal holes: circles on vertical faces with air inside and solid around.
void detect_horizontal_holes(const std::vector<Body>& bodies, const SolidTest& test, const FeatureParams& p, double extent,
                             std::vector<ModelFeature>& out)
{
    struct Hole
    {
        Vec3d  center, axis;
        double radius, depth;
        bool   through;
    };
    std::vector<Hole> found;
    const double      step = p.line_width;
    for (const auto& body : bodies) {
        const bool        negative = body.volume && body.volume->type() == ModelVolumeType::NEGATIVE_VOLUME;
        Measure::Measuring measuring(body.its);
        for (int plane = 0; plane < measuring.get_num_of_planes(); ++plane) {
            for (const auto& feature : measuring.get_plane_features(unsigned(plane))) {
                if (feature.get_type() != Measure::SurfaceFeatureType::Circle)
                    continue;
                // Copies: C++17 lambdas cannot capture structured bindings.
                const auto   circle = feature.get_circle();
                const Vec3d  center = std::get<0>(circle), normal = std::get<2>(circle);
                const double radius = std::get<1>(circle);
                if (std::abs(normal.z()) > std::sin(FLAT_TOLERANCE) || 2. * radius < p.line_width)
                    continue;
                // Model part faces point out of the solid and the hole runs into it;
                // a negative volume's cap points out of the hole it cuts.
                const Vec3d axis  = -normal.normalized();
                const Vec3d side  = axis.cross(Vec3d::UnitZ()).normalized();
                auto        core  = [&](double d) { return test.solid(center + axis * d); };
                auto        ring  = [&](double d) {
                    int solid = 0;
                    for (const Vec3d& u : {side, Vec3d(-side), Vec3d(Vec3d::UnitZ()), Vec3d(-Vec3d::UnitZ())})
                        solid += test.solid(center + axis * d + u * (radius + p.line_width));
                    return solid >= 3;
                };
                // A negative cylinder's cap usually sits outside the part; start
                // where the hole enters solid material.
                double start = negative ? 0. : step;
                if (negative)
                    while (start < extent && !ring(start))
                        start += step;
                if (start >= extent || core(start) || !ring(start))
                    continue;
                double depth = start;
                while (depth < extent && !core(depth) && ring(depth))
                    depth += step;
                // A teardrop has a long circular arc too. Only give round-roof
                // advice if material actually closes the circle at its crown.
                // Sample away from both mouths so a countersink does not hide it.
                const Vec3d up = side.cross(axis).normalized();
                const Vec3d crown = center + up * (radius + std::min(0.15 * radius, 0.4 * step));
                const double span = std::max(0., depth - step - start);
                if (!test.solid(crown + axis * (start + 0.5 * span)) &&
                    !test.solid(crown + axis * (start + 0.25 * span)) &&
                    !test.solid(crown + axis * (start + 0.75 * span)))
                    continue;
                found.push_back({center + axis * (start - step), axis, radius, depth - start + step, !core(depth)});
            }
        }
    }
    // A through hole shows a circle at each end; keep one.
    std::vector<char> dropped(found.size(), 0);
    for (size_t i = 0; i < found.size(); ++i)
        for (size_t j = i + 1; j < found.size(); ++j) {
            const Vec3d offset = found[j].center - found[i].center;
            if (!dropped[j] && std::abs(found[i].radius - found[j].radius) < 0.02 * found[i].radius &&
                std::abs(found[i].axis.dot(found[j].axis)) > std::cos(FLAT_TOLERANCE) &&
                (offset - found[i].axis * offset.dot(found[i].axis)).norm() < found[i].radius / 4.)
                dropped[j] = 1;
        }
    for (size_t i = 0; i < found.size(); ++i) {
        if (dropped[i])
            continue;
        const auto&  hole = found[i];
        ModelFeature feature;
        feature.kind = "horizontal_hole";
        for (const Vec3d& end : {hole.center, Vec3d(hole.center + hole.axis * hole.depth)})
            for (int axis = 0; axis < 3; ++axis) {
                const double reach = hole.radius * std::sqrt(std::max(0., 1. - hole.axis[axis] * hole.axis[axis]));
                Vec3d        lo = end, hi = end;
                lo[axis] -= reach;
                hi[axis] += reach;
                feature.box.merge(lo);
                feature.box.merge(hi);
            }
        Polygon rectangle({Point::new_scale(feature.box.min.x(), feature.box.min.y()), Point::new_scale(feature.box.max.x(), feature.box.min.y()),
                           Point::new_scale(feature.box.max.x(), feature.box.max.y()), Point::new_scale(feature.box.min.x(), feature.box.max.y())});
        feature.footprint    = {ExPolygon(rectangle)};
        feature.measures     = {{"diameter_mm", round_to(2. * hole.radius, 0.01)},
                                {"axis", vec(hole.axis)},
                                {"depth_mm", round_to(hole.depth, 0.01)},
                                {"through", hole.through}};
        feature.significance = hole.radius;
        out.push_back(std::move(feature));
    }
}

void detect_parts(const ModelObject& object, const Transform3d& instance, const FeatureParams& p, std::vector<ModelFeature>& out)
{
    for (const auto* volume : object.volumes) {
        const Transform3d world = instance * volume->get_matrix();
        auto              add   = [&](const std::string& kind, const indexed_triangle_set& its, json measures) {
            ModelFeature feature;
            feature.kind = kind;
            for (const auto& v : its.vertices)
                feature.box.merge(world * v.cast<double>());
            if (!feature.box.defined)
                return;
            Triangles triangles;
            triangles.reserve(its.indices.size());
            for (const auto& tri : its.indices)
                triangles.push_back({world * its.vertices[tri[0]].cast<double>(), world * its.vertices[tri[1]].cast<double>(),
                                     world * its.vertices[tri[2]].cast<double>()});
            set_outline(feature, triangles, p);
            feature.measures     = std::move(measures);
            feature.measures["volume_id"] = std::to_string(volume->id().id);
            feature.significance = feature.box.size().prod();
            out.push_back(std::move(feature));
        };
        if (volume->text_configuration || volume->emboss_shape)
            add("text", volume->mesh().its,
                {{"text", volume->text_configuration ? volume->text_configuration->text.substr(0, 64) : std::string()},
                 {"mode", !volume->text_configuration ? "svg" : volume->is_model_part() ? "raised" : "engraved"}});
        if (volume->is_model_part() && !volume->mmu_segmentation_facets.empty()) {
            std::vector<indexed_triangle_set> per_state;
            volume->mmu_segmentation_facets.get_facets(*volume, per_state);
            for (size_t state = 1; state < per_state.size(); ++state)
                if (!per_state[state].indices.empty())
                    add("painted_region", per_state[state], {{"filament", state}});
        }
    }
}

// A level overhang between two anchors is a bridge, which needs no support.
// Record how much of each overhang the bridge detector covers.
void mark_bridged(std::vector<ModelFeature>& features, double layer_height)
{
    for (auto& overhang : features) {
        if (overhang.kind != "overhang")
            continue;
        ExPolygons bridged;
        for (const auto& bridge : features)
            if (bridge.kind == "bridge" && bridge.box.max.z() >= overhang.box.min.z() - layer_height &&
                bridge.box.min.z() <= overhang.box.max.z() + layer_height)
                append(bridged, bridge.footprint);
        double total = 0., covered = 0.;
        for (const auto& shape : overhang.footprint)
            total += shape.area();
        for (const auto& shape : intersection_ex(overhang.footprint, bridged))
            covered += shape.area();
        overhang.measures["bridged_percent"] = total > 0. ? round_to(std::min(100., 100. * covered / total), 1.) : 0.;
    }
}

void mark_filtered_overhangs(FeatureReport& report, const std::function<void()>& cancel);

const std::map<std::string, const char*>& definitions()
{
    static const std::map<std::string, const char*> text = {
        {"overhang", "Downward faces where at least half the outer wall line hangs over air, the slicer's two steepest overhang "
                     "speed bands. needs_support checks the threshold and layer geometry. support_exemption names a filtered area. "
                     "bridged_percent is how much of "
                     "it the slicer can bridge instead."},
        {"shallow_slope", "Upward faces so shallow that each layer leaves a step wider than a line: visible stair-stepping."},
        {"flat_top", "Level upward faces: top surfaces, candidates for ironing."},
        {"curved_surface", "Smooth walls or tops that turn at least as far as a sharp corner without one; seams cannot hide there."},
        {"sharp_edge", "Mostly vertical edges where faces meet at a corner the seam placer snaps to. Concave corners hide seams; "
                       "ringing starts after convex ones."},
        {"bed_contact", "The first layer: contact area, sharp corners that brim ears would get, and height compared with the narrowest base."},
        {"bridge", "Areas printed over air with anchors at both ends, found with the slicer's own bridge detector."},
        {"floating", "Areas that start in mid-air with nothing below: they need support."},
        {"thin_wall", "Sections narrower than two outer wall lines: room for one wall loop only."},
        {"fine_detail", "Sections narrower than one outer wall line: Classic walls drop them unless detect_thin_wall is on."},
        {"small_section", "Islands whose outline is shorter than 40.8 mm, the loop of a 6.5 mm radius: pins, spires and tips. Whether "
                          "their walls are slowed depends on small_perimeter_threshold, which threshold_to_cover_mm is the value for."},
        {"thin_plate", "Horizontal sections with fewer layers than the top and bottom shells together."},
        {"vertical_hole", "Holes through the slices, open at one or both ends."},
        {"cavity", "Enclosed voids, capped above and below."},
        {"narrow_gap", "Gaps narrower than one outer wall line, between parts or inside slots; they may fuse."},
        {"horizontal_hole", "Round holes with a horizontal axis; their tops overhang or bridge."},
        {"material_boundary", "Where parts printed with different filaments meet."},
        {"painted_region", "Faces painted with a filament."},
        {"text", "Text and SVG parts made with the text and SVG tools."}};
    return text;
}
} // namespace

const std::vector<std::string>& feature_kinds()
{
    static const std::vector<std::string> kinds = [] {
        std::vector<std::string> result;
        for (const auto& [kind, text] : definitions())
            result.push_back(kind);
        return result;
    }();
    return kinds;
}

FeatureParams feature_params(const DynamicPrintConfig& config)
{
    FeatureParams p;
    // Per-extruder settings use the first extruder's value.
    auto number = [&](const char* key, double fallback) -> double {
        const auto* option = config.option(key);
        if (!option)
            return fallback;
        if (const auto* floats = dynamic_cast<const ConfigOptionFloats*>(option))
            return floats->values.empty() ? fallback : floats->values.front();
        if (const auto* floats = dynamic_cast<const ConfigOptionFloatsNullable*>(option))
            return floats->values.empty() || floats->is_nil(0) ? fallback : floats->values.front();
        if (option->type() == coInt)
            return option->getInt();
        return option->getFloat();
    };
    p.nozzle_diameter    = number("nozzle_diameter", p.nozzle_diameter);
    p.layer_height       = number("layer_height", p.layer_height);
    p.first_layer_height = number("initial_layer_print_height", p.layer_height);
    p.support_angle      = number("support_threshold_angle", p.support_angle);
    p.ear_max_angle      = number("brim_ears_max_angle", p.ear_max_angle);
    p.ear_detection      = number("brim_ears_detection_length", p.ear_detection);
    p.shell_layers       = int(number("top_shell_layers", 3) + number("bottom_shell_layers", 3));
    if (config.has("outer_wall_line_width")) {
        const auto* width = config.option<ConfigOptionFloatOrPercent>("outer_wall_line_width");
        const double value = width->get_abs_value(p.nozzle_diameter);
        p.line_width       = value > 0. ? value : Flow::auto_extrusion_width(frExternalPerimeter, float(p.nozzle_diameter));
    }
    p.support_width = p.line_width;
    if (const auto* width = config.option<ConfigOptionFloatOrPercent>("line_width")) {
        const double value = width->get_abs_value(p.nozzle_diameter);
        if (value > 0.)
            p.support_width = value;
    }
    if (const auto* type = config.option<ConfigOptionEnum<SupportType>>("support_type"))
        p.tree_support = is_tree(type->value);
    if (config.has("support_remove_small_overhang"))
        p.remove_small_overhangs = config.opt_bool("support_remove_small_overhang");
    return p;
}

json design_profile(const DynamicPrintConfig& config, double printable_height)
{
    const auto p = feature_params(config);
    const int filament = config.has("extruder") && config.opt_int("extruder") > 0 ? config.opt_int("extruder") :
                         config.has("wall_filament") ? std::max(1, config.opt_int("wall_filament")) : 1;
    const auto* types   = config.option<ConfigOptionStrings>("filament_type");
    const auto* nozzles = config.option<ConfigOptionFloats>("nozzle_diameter");
    const auto  index   = static_cast<unsigned>(filament - 1);
    const bool  has_nozzle = nozzles && !nozzles->values.empty();
    const auto  width = [&](const char* key, double fallback) {
        return has_nozzle && config.has(key) && config.has("line_width") ? Flow::extrusion_width(key, config, index) : fallback;
    };
    const double line = width("line_width", p.support_width);
    const double outer = width("outer_wall_line_width", p.line_width);
    const double inner = width("inner_wall_line_width", line);
    // Use the wider wall line so the recommended thickness fits three lines of either kind.
    return {{"material", types && index < types->values.size() ? json(types->values[index]) : json(nullptr)},
            {"wall_filament", filament},
            {"printable_height_mm", round_to(printable_height, 0.001)},
            {"nozzle_diameter_mm", round_to(has_nozzle ? nozzles->get_at(index) : p.nozzle_diameter, 0.001)},
            {"layer_height_mm", round_to(p.layer_height, 0.001)},
            {"first_layer_height_mm", round_to(p.first_layer_height, 0.001)},
            {"line_width_mm", round_to(line, 0.001)},
            {"outer_wall_line_width_mm", round_to(outer, 0.001)},
            {"inner_wall_line_width_mm", round_to(inner, 0.001)},
            {"min_wall_mm", round_to(3. * std::max(outer, inner), 0.001)},
            {"support_threshold_angle_deg_from_horizontal", p.support_angle},
            {"supports_enabled", config.has("enable_support") && config.opt_bool("enable_support")}};
}

// The fingerprint of a volume's mesh. Hashing every vertex takes a while on a large mesh, and the key
// is asked for at every check of the plate, so the answer is kept for as long as the mesh lives. The
// two places that change a mesh in place, centring and scaling it after creation, move every vertex,
// which the sampled vertices show.
static std::uint64_t volume_fingerprint(const ModelVolume& volume)
{
    struct Known
    {
        std::weak_ptr<const TriangleMesh> mesh;
        size_t                            vertices = 0, faces = 0;
        std::uint64_t                     sample = 0, key = 0;
    };
    static std::mutex                                     guard;
    static std::unordered_map<const TriangleMesh*, Known> known;
    const auto                                            mesh = volume.mesh_ptr();
    if (!mesh)
        return 0;
    const auto&   its    = mesh->its;
    std::uint64_t sample = 14695981039346656037ull;
    for (size_t i = 0, step = std::max<size_t>(1, its.vertices.size() / 16); i < its.vertices.size(); i += step) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(its.vertices[i].data());
        for (size_t b = 0; b < 3 * sizeof(float); ++b)
            sample = (sample ^ bytes[b]) * 1099511628211ull;
    }
    std::lock_guard lock(guard);
    if (const auto found = known.find(mesh.get());
        found != known.end() && found->second.mesh.lock() == mesh && found->second.vertices == its.vertices.size() &&
        found->second.faces == its.indices.size() && found->second.sample == sample)
        return found->second.key;
    // The meshes that are gone make room once there are many.
    if (known.size() >= 256)
        for (auto it = known.begin(); it != known.end();)
            it = it->second.mesh.expired() ? known.erase(it) : std::next(it);
    const auto key    = mesh_fingerprint(its);
    known[mesh.get()] = {mesh, its.vertices.size(), its.indices.size(), sample, key};
    return key;
}

std::uint64_t feature_geometry_key(const ModelObject& object, size_t instance, const DynamicPrintConfig& config)
{
    std::uint64_t hash = 14695981039346656037ull;
    auto          feed = [&](const void* data, size_t size) {
        const auto* bytes = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < size; ++i)
            hash = (hash ^ bytes[i]) * 1099511628211ull;
    };
    // Field by field: the struct's padding bytes are indeterminate.
    const auto p = feature_params(config);
    for (double value : {p.layer_height, p.first_layer_height, p.line_width, p.nozzle_diameter, p.support_angle, p.ear_max_angle,
                         p.ear_detection, double(p.shell_layers), p.support_width, double(p.tree_support), double(p.remove_small_overhangs)})
        feed(&value, sizeof(value));
    const Transform3d placed = object.instances[instance]->get_matrix();
    // The advice reads the name, so a renamed object is read again.
    feed(object.name.data(), object.name.size());
    for (const auto* volume : object.volumes) {
        // Modifiers and support volumes change no detected geometry.
        if (!volume->is_model_part() && volume->type() != ModelVolumeType::NEGATIVE_VOLUME)
            continue;
        const auto key    = volume_fingerprint(*volume);
        const auto type   = int(volume->type());
        const auto filler = volume->extruder_id();
        const auto paint  = volume->mmu_segmentation_facets.timestamp();
        feed(&key, sizeof(key));
        feed(&type, sizeof(type));
        feed(&filler, sizeof(filler));
        feed(&paint, sizeof(paint));
        // Where the part stands in the world, to a millionth: deleting an object's last modifier
        // moves the remaining part's own transform into the instance's and leaves the part where it was.
        const Transform3d world = placed * volume->get_matrix();
        for (int row = 0; row < 3; ++row)
            for (int column = 0; column < 4; ++column) {
                const auto value = std::llround(world(row, column) * 1e6);
                feed(&value, sizeof(value));
            }
    }
    // The layer grid covers the raft, first-layer, variable-height and
    // height-range settings without naming each one.
    const auto grid = layer_grid(object, instance, config);
    for (const auto& value : grid.bounds)
        feed(&value, sizeof(value));
    feed(&grid.closing_radius, sizeof(grid.closing_radius));
    return hash;
}

FeatureReport detect_model_features(const ModelObject& object, size_t instance, const DynamicPrintConfig& config,
                                    const std::function<void()>& throw_on_cancel)
{
    if (instance >= object.instances.size())
        throw std::runtime_error("That instance no longer exists.");
    FeatureReport report;
    report.object_id    = std::to_string(object.id().id);
    report.object_name  = object.name;
    report.instance_id  = std::to_string(object.instances[instance]->id().id);
    report.params       = feature_params(config);
    const auto        cancel = [&] {
        if (throw_on_cancel)
            throw_on_cancel();
    };
    // Each stage's time goes into the report, and each stage ends by asking whether to go on.
    auto       since = std::chrono::steady_clock::now();
    const auto stage = [&](const char* name) {
        const auto now = std::chrono::steady_clock::now();
        report.phase_ms.emplace_back(name, std::chrono::duration<double, std::milli>(now - since).count());
        since = now;
        cancel();
    };
    report.geometry_key = feature_geometry_key(object, instance, config);
    stage("key");
    const Transform3d inst = object.instances[instance]->get_matrix();
    std::vector<Body> parts, negatives;
    const int         object_filament = object.config.has("extruder") ? std::max(1, object.config.get().opt_int("extruder")) : 1;
    for (const auto* volume : object.volumes) {
        if (!volume->is_model_part() && volume->type() != ModelVolumeType::NEGATIVE_VOLUME)
            continue;
        TriangleMesh mesh = volume->mesh();
        mesh.transform(inst * volume->get_matrix(), true);
        Body body{std::to_string(volume->id().id), std::move(mesh.its), volume->extruder_id() > 0 ? volume->extruder_id() : object_filament,
                  volume};
        (volume->is_model_part() ? parts : negatives).push_back(std::move(body));
    }
    if (parts.empty())
        throw std::runtime_error("The object has no solid parts.");
    for (const auto* bodies : {&parts, &negatives})
        for (const auto& body : *bodies)
            report.triangles += body.its.indices.size();
    stage("meshes");
    // Every stage reads the whole mesh, however large. Measured on meshes of up to five million
    // triangles, the stages that walk the faces take well under a second per million, where a
    // simplified copy for them to read took ten times as long to make.
    const auto box = object.instance_bounding_box(instance);
    SolidTest  test(parts, negatives);
    {
        const auto surfaces = printed_surfaces(parts, negatives, test, report.params.line_width);
        stage("surfaces");
        detect_faces(surfaces, report.params, box.min.z(), report.features);
        stage("faces");
    }
    const bool several_filaments = std::any_of(parts.begin(), parts.end(), [&](const Body& b) { return b.filament != parts.front().filament; });
    const auto layers            = slice_layers(object, instance, config, several_filaments, cancel);
    stage("slice");
    // The longest stage: its parts are timed one by one, under names that begin with "layers: ".
    auto lap_since = std::chrono::steady_clock::now();
    detect_layers(layers, report.params, box.size().z(), report.features, cancel, [&](const char* name) {
        const auto now = std::chrono::steady_clock::now();
        report.phase_ms.emplace_back(std::string("layers: ") + name, std::chrono::duration<double, std::milli>(now - lap_since).count());
        lap_since = now;
    });
    mark_bridged(report.features, report.params.layer_height);
    stage("layers");
    if (several_filaments) {
        detect_material_boundaries(layers, parts, report.params, report.features);
        stage("materials");
    }
    {
        std::vector<Body> all = parts;
        all.insert(all.end(), negatives.begin(), negatives.end());
        detect_horizontal_holes(all, test, report.params, box.size().norm(), report.features);
        stage("holes");
    }
    detect_parts(object, inst, report.params, report.features);
    stage("parts");
    report.solid.reserve(layers.size());
    for (const auto& layer : layers)
        report.solid.push_back({layer.z_lo, layer.z_hi, layer.solid});
    mark_filtered_overhangs(report, cancel);
    stage("support filter");
    // Largest first within each kind, so IDs and truncation favour what matters.
    std::stable_sort(report.features.begin(), report.features.end(), [](const ModelFeature& a, const ModelFeature& b) {
        return a.kind != b.kind ? a.kind < b.kind : a.significance > b.significance;
    });
    std::map<std::string, int> counters;
    for (auto& feature : report.features)
        feature.id = feature.kind + "-" + std::to_string(++counters[feature.kind]);
    return report;
}

namespace {
// The print experts' rules from the v0.7 test review, applied to the measures
// here so the same model gets the same answer on every run, whatever it is called.
constexpr double SUPPORT_BRIDGE_SPAN_MM = 10.; // a longer bridge gets support
constexpr double BRIDGED_PERCENT        = 90.; // an overhang bridged this far is judged as a bridge
constexpr double BRIM_HEIGHT_TO_BASE    = 5.;  // a part this many times taller than its narrowest base gets a brim
constexpr double SEPARATE_PARTS_MM      = 1.;  // a brim would join first-layer islands closer than this
constexpr double SUPPORT_MARK_AREA_MM2  = 50.; // supports leave marks worth asking about on a surface this large
constexpr size_t MAX_ADVICE_ITEMS       = 8;
constexpr double LEVEL_UNDERSIDE_DEG        = 89.; // from vertical: an underside this level prints in the air without support
// The advice as get_model_features gives it; what the application's own checks need of it goes into advice.
json advice_json(const FeatureReport& report, FeatureAdvice& advice)
{
    const auto&                      p = report.params;
    std::vector<const ModelFeature*> cavities;
    const ModelFeature*              bed = nullptr;
    for (const auto& feature : report.features) {
        if (feature.kind == "cavity")
            cavities.push_back(&feature);
        else if (feature.kind == "bed_contact")
            bed = &feature;
    }
    // Supports that start inside a closed void cannot be taken out, so what
    // lies in one is no reason to turn supports on.
    auto enclosed = [&](const ModelFeature& feature) {
        const double dz = 2. * p.layer_height, dxy = p.line_width;
        return std::any_of(cavities.begin(), cavities.end(), [&](const ModelFeature* cavity) {
            const auto &a = feature.box, &b = cavity->box;
            return a.min.z() >= b.min.z() - dz && a.max.z() <= b.max.z() + dz && a.min.x() >= b.min.x() - dxy &&
                   a.max.x() <= b.max.x() + dxy && a.min.y() >= b.min.y() - dxy && a.max.y() <= b.max.y() + dxy;
        });
    };

    // Where the object stands, for saying where on it a surface is: from its solid,
    // or from its features when a report carries none.
    BoundingBoxf3 whole;
    for (const auto& slab : report.solid) {
        if (slab.shape.empty())
            continue;
        const auto xy = get_extents(slab.shape);
        whole.merge(Vec3d(unscaled<double>(xy.min.x()), unscaled<double>(xy.min.y()), slab.z_lo));
        whole.merge(Vec3d(unscaled<double>(xy.max.x()), unscaled<double>(xy.max.y()), slab.z_hi));
    }
    if (!whole.defined)
        for (const auto& feature : report.features)
            whole.merge(feature.box);
    // The third of the object a surface's middle lies in, seen from above: front is -Y, right is +X.
    auto side = [&](const BoundingBoxf3& box) {
        const Vec3d middle = box.center(), size = whole.size();
        const char* depth  = middle.y() < whole.min.y() + size.y() / 3. ? "front" : middle.y() > whole.max.y() - size.y() / 3. ? "back" : "";
        const char* width  = middle.x() < whole.min.x() + size.x() / 3. ? "left" : middle.x() > whole.max.x() - size.x() / 3. ? "right" : "";
        std::string name   = depth;
        if (*depth && *width)
            name += " ";
        name += width;
        return name.empty() ? std::string("middle") : name;
    };
    auto above_base = [&](double z) { return std::round((z - whole.min.z()) * 10.) / 10.; };

    json   holes = json::array();
    size_t hole_count = 0;
    json   because = json::array(), inside = json::array(), touches = json::array();
    size_t more = 0, small = 0, resting = 0;
    auto   reason  = [&](const ModelFeature& feature, json item) {
        item["feature"] = feature.id;
        const bool hidden = enclosed(feature);
        // Every reason, however many the report lists.
        if (!hidden)
            advice.because.push_back({feature.id, item.at("reason").get<std::string>()});
        auto& list      = hidden ? inside : because;
        if (list.size() < MAX_ADVICE_ITEMS)
            list.push_back(std::move(item));
        else if (&list == &because)
            ++more;
    };
    const double steepest_unsupported = 90. - p.support_angle;
    for (const auto& feature : report.features) {
        const auto& m = feature.measures;
        if (feature.kind == "horizontal_hole") {
            ++hole_count;
            if (holes.size() < MAX_ADVICE_ITEMS)
                holes.push_back(feature.id);
        }
        if (feature.kind == "overhang" && m.contains("support_exemption")) {
            if (m.at("support_exemption") == "small_overhang")
                ++small;
            else
                ++resting;
            continue;
        }
        if (feature.kind == "overhang" && m.value("needs_support", false) && m.value("bridged_percent", 0.) < BRIDGED_PERCENT) {
            reason(feature, {{"reason", "overhang_steeper_than_deg"}, {"value", m.at("angle_from_vertical_deg").at(1)}, {"limit", steepest_unsupported}});
            // Supports leave marks where they meet the part: on a large surface the user may care which one,
            // and has to be told which is which.
            if (m.value("area_mm2", 0.) >= SUPPORT_MARK_AREA_MM2 && !enclosed(feature) && touches.size() < MAX_ADVICE_ITEMS)
                // A level underside prints in the air without support, so keeping it clean means turning
                // the object; a sloping one can go without and may sag.
                touches.push_back({{"feature", feature.id},
                                   {"area_mm2", m.at("area_mm2")},
                                   {"side", side(feature.box)},
                                   {"height_mm", {above_base(feature.box.min.z()), above_base(feature.box.max.z())}},
                                   {"keep_clean", m.at("angle_from_vertical_deg").at(1).get<double>() >= LEVEL_UNDERSIDE_DEG ?
                                                      "turn_the_object" :
                                                      "block_supports"}});
        }
        else if (feature.kind == "bridge" && m.value("span_mm", 0.) > SUPPORT_BRIDGE_SPAN_MM)
            reason(feature, {{"reason", "bridge_longer_than_mm"}, {"value", m.at("span_mm")}, {"limit", SUPPORT_BRIDGE_SPAN_MM}});
        else if (feature.kind == "floating")
            reason(feature, {{"reason", "starts_in_mid_air"}});
    }
    json supports = {{"needed", !because.empty()}, {"because", std::move(because)}};
    advice.supports_needed = !advice.because.empty();
    advice.test_piece      = looks_like_test_piece(report.object_name);
    // Largest first, as the features are ordered.
    for (const auto* cavity : cavities)
        advice.cavities.push_back(cavity->id);
    if (advice.test_piece)
        supports["test_piece"] = true;
    if (more > 0)
        supports["more_reasons"] = more;
    if (small > 0)
        supports["small_overhangs_not_counted"] = small;
    if (resting > 0)
        supports["narrow_ledges_not_counted"] = resting;
    if (!inside.empty())
        supports["not_counted_inside_cavities"] = std::move(inside);
    if (!touches.empty())
        supports["touches"] = std::move(touches);
    if (supports["needed"] == true && !cavities.empty()) {
        // Largest first, as the features are ordered.
        supports["block_inside"] = json::array();
        for (size_t i = 0; i < std::min(cavities.size(), MAX_ADVICE_ITEMS); ++i)
            supports["block_inside"].push_back(cavities[i]->id);
        if (cavities.size() > MAX_ADVICE_ITEMS)
            supports["more_cavities"] = cavities.size() - MAX_ADVICE_ITEMS;
    }

    json brim = {{"decision", "leave"}, {"because", json::array()}};
    if (bed != nullptr) {
        // A brim around parts that must stay apart joins them at the first layer.
        if (bed->footprint.size() > 1 &&
            offset_ex(bed->footprint, float(scale_(SEPARATE_PARTS_MM / 2.))).size() < bed->footprint.size())
            brim["because"].push_back({{"reason", "first_layer_islands_closer_than_mm"}, {"limit", SEPARATE_PARTS_MM}});
        for (const auto& feature : report.features)
            if (feature.kind == "narrow_gap" && feature.box.min.z() <= bed->box.max.z() + EPSILON &&
                brim["because"].size() < MAX_ADVICE_ITEMS)
                brim["because"].push_back({{"reason", "narrow_gap_at_first_layer"}, {"feature", feature.id}});
        if (!brim["because"].empty())
            brim["decision"] = "avoid";
        const double ratio = bed->measures.value("height_to_base", 0.);
        if (ratio >= BRIM_HEIGHT_TO_BASE) {
            brim["because"].push_back({{"reason", "height_to_narrowest_base"}, {"value", ratio}, {"limit", BRIM_HEIGHT_TO_BASE}});
            if (brim["decision"] == "leave")
                brim["decision"] = "add";
        }
    }
    json result = {{"supports", std::move(supports)},
            {"brim", std::move(brim)},
            {"rules",
             "Fixed rules on the measures above, the same on every run. supports.needed: an overhang steeper than limit degrees from "
             "vertical that is not a bridge, a bridge longer than 10 mm, or an area that starts in mid-air; what lies inside an "
             "enclosed cavity is excluded because supports there cannot be removed. The layer outlines and support threshold "
             "determine whether a ledge rests on the layer below. When support_remove_small_overhang is on, the support type "
             "and default line width determine which small regions are skipped. "
             "block_inside: cavities supports must stay out of, which the application sees to itself, with a support "
             "blocker in each, whenever supports are turned on. touches: undersides of 50 mm2 or more that supports would mark, each with side, the "
             "third of the object its middle lies in seen from above (front is -Y, right is +X), and height_mm, how far above "
             "the object's base it starts and ends, and keep_clean, how it is kept free of marks: block_supports where it "
             "slopes and can print without them, turn_the_object where it is level and would print in the air. test_piece: the "
             "object's "
             "name says it tests what the printer can do, which such a piece shows only without supports. brim.decision: add = tall "
             "for its narrowest base; avoid = a brim would join parts that "
             "must stay separate; leave = keep the brim settings as they are."}};
    if (hole_count)
        result["design_notes"] = {{"round_horizontal_holes", hole_count},
                                  {"features", std::move(holes)},
                                  {"suggestion", "Round horizontal holes can sag at the top. For a new design, consider a teardrop roof "
                                                 "if the fit allows. This note alone is no reason to enable supports."}};
    return result;
}
} // namespace

FeatureAdvice feature_advice(const FeatureReport& report)
{
    FeatureAdvice advice;
    advice.json = advice_json(report, advice);
    return advice;
}

json design_feature_feedback(const FeatureReport& report, size_t limit)
{
    limit = std::min<size_t>(limit, 12);
    // Keep the slicer's exclusions for supported ledges, short bridges and enclosed cavities.
    // A round horizontal hole is a design note, never by itself a reason to require supports.
    const auto            advice = feature_advice(report);
    std::set<std::string> support_reasons;
    for (const auto& reason : advice.because)
        support_reasons.insert(reason.feature);
    constexpr std::array<const char*, 8> priority = {
        "floating", "fine_detail", "thin_wall", "narrow_gap", "bridge", "overhang", "thin_plate", "horizontal_hole"};
    std::array<std::vector<const ModelFeature*>, priority.size()> groups;
    json   counts = json::object(), issues = json::array();
    size_t total = 0;
    for (const auto& f : report.features) {
        const auto kind = std::find(priority.begin(), priority.end(), f.kind);
        if (kind == priority.end())
            continue;
        if ((f.kind == "floating" || f.kind == "bridge" || f.kind == "overhang") && !support_reasons.count(f.id))
            continue;
        ++total;
        counts[f.kind] = counts.value(f.kind, size_t(0)) + 1;
        auto& group = groups[size_t(kind - priority.begin())];
        if (group.size() < limit)
            group.push_back(&f);
    }

    // Features are already largest first within a kind. Give different problems a turn
    // before repeating any one of them, so a row of fins cannot hide an unsupported roof.
    for (size_t i = 0; i < limit && issues.size() < std::min(total, limit); ++i)
        for (const auto& group : groups) {
            if (i >= group.size() || issues.size() >= limit)
                continue;
            const auto& f = *group[i];
            json item = {{"id", f.id},
                         {"kind", f.kind},
                         {"box_min_mm", vec(f.box.min)},
                         {"box_max_mm", vec(f.box.max)},
                         {"size_mm", vec(f.box.size())}};
            // A detector's width bound is not an exact measurement. The box spans the
            // affected region, which may be curved or tilted relative to its thin axis.
            for (const char* key : {"narrower_than_mm", "largest_area_mm2", "layers", "span_mm", "area_mm2", "thinnest_mm",
                                    "shell_layers", "diameter_mm", "depth_mm", "axis"})
                if (f.measures.contains(key))
                    item[key] = f.measures.at(key);
            if (f.kind == "bridge")
                item["span_limit_mm"] = SUPPORT_BRIDGE_SPAN_MM;
            else if (f.kind == "overhang") {
                item["min_angle_deg_from_horizontal"] = round_to(90. - f.measures.at("angle_from_vertical_deg").at(1).get<double>(), 0.1);
                item["support_threshold_angle_deg_from_horizontal"] = report.params.support_angle;
            } else if (f.kind == "horizontal_hole")
                item["design_note"] = "The roof may sag. Consider a teardrop roof if the fit allows.";
            issues.push_back(std::move(item));
        }
    const auto omitted = total - issues.size();
    return {{"coordinates", "print_xyz_mm"}, {"supports_needed", advice.supports_needed}, {"counts", std::move(counts)},
            {"issues", std::move(issues)}, {"omitted", omitted}};
}

json feature_report_json(const FeatureReport& report, const std::vector<std::string>& kinds, size_t limit, bool print_guidance)
{
    for (const auto& kind : kinds)
        if (!definitions().count(kind))
            throw std::runtime_error("Unknown feature kind: " + kind + ".");
    json features = json::array(), counts = json::object(), defined = json::object();
    size_t omitted = 0;
    const auto wanted = [&kinds](const ModelFeature& feature) {
        return kinds.empty() || std::find(kinds.begin(), kinds.end(), feature.kind) != kinds.end();
    };
    // A report stays in the conversation and is sent again with every later call. When the kinds
    // asked for hold more features than one report may list, every kind lists fewer of its largest.
    std::map<std::string, size_t> totals;
    for (const auto& feature : report.features)
        if (wanted(feature))
            ++totals[feature.kind];
    const auto listed = [&totals](size_t per_kind) {
        size_t sum = 0;
        for (const auto& [kind, count] : totals)
            sum += std::min(count, per_kind);
        return sum;
    };
    const size_t asked = limit;
    while (limit > 1 && listed(limit) > MAX_LISTED_FEATURES)
        --limit;
    std::map<std::string, size_t> shown;
    for (const auto& feature : report.features) {
        if (!wanted(feature))
            continue;
        counts[feature.kind] = counts.value(feature.kind, 0) + 1;
        defined[feature.kind] = definitions().at(feature.kind);
        if (shown[feature.kind]++ >= limit) {
            ++omitted;
            continue;
        }
        json item = {{"id", feature.id},
                     {"kind", feature.kind},
                     {"box_min_mm", vec(feature.box.min)},
                     {"box_max_mm", vec(feature.box.max)}};
        item.update(feature.measures);
        features.push_back(std::move(item));
    }
    const auto& p = report.params;
    json result = {{"object_id", report.object_id},
                   {"instance_id", report.instance_id},
            {"detected_with",
             {{"layer_height_mm", p.layer_height},
              {"outer_wall_line_width_mm", round_to(p.line_width, 0.001)},
              {"nozzle_diameter_mm", p.nozzle_diameter},
              {"support_threshold_angle_deg", p.support_angle},
              {"line_width_mm", round_to(p.support_width, 0.001)},
              {"tree_support", p.tree_support},
              {"support_remove_small_overhang", p.remove_small_overhangs},
              {"shell_layers", p.shell_layers}}},
            {"triangles", report.triangles},
            {"counts", counts},
            {"features", features},
            {"omitted", omitted},
            {"definitions", defined},
            {"coordinates", "World millimetres, like get_model_context."}};
    // Derive advice from the full report only when requested. The cached measurements are shared.
    if (print_guidance)
        result["advice"] = feature_advice(report).json;
    if (limit < asked)
        result["listed_per_kind"] = {{"listed", limit},
                                     {"asked", asked},
                                     {"note", "A report lists at most " + std::to_string(MAX_LISTED_FEATURES) +
                                                  " features, so each kind shows fewer of its largest. Ask for fewer kinds to see more "
                                                  "of each; counts cover every feature."}};
    return result;
}

namespace {
ExPolygons grown(const ExPolygons& shapes, double margin)
{
    return margin > 0. ? offset_ex(shapes, float(scale_(margin))) : union_ex(shapes);
}

// Simplified by about a footprint cell, so the grid's steps do not become facets;
// a modifier needs no finer outline.
ExPolygons simplified(const ExPolygons& shapes)
{
    ExPolygons result;
    for (const auto& island : shapes)
        append(result, island.simplify(scale_(0.25)));
    return result;
}

double total_area(const ExPolygons& shapes)
{
    double area = 0.;
    for (const auto& shape : shapes)
        area += shape.area();
    return area;
}

void add_prism(indexed_triangle_set& its, const ExPolygons& shape, double z0, double z1)
{
    auto prism = Emboss::polygons2model(shape, Emboss::ProjectZ(scale_(z1 - z0)));
    for (auto& v : prism.vertices)
        v = Vec3f(float(v.x() * SCALING_FACTOR), float(v.y() * SCALING_FACTOR), float(z0 + v.z() * SCALING_FACTOR));
    its_merge(its, prism);
}

// Prisms band by band. Each band takes the slabs within margin of it, grown by
// margin, so the stack is the feature grown in every direction. Bands are no
// finer than the margin, which blurs finer steps anyway, and neighbours that
// barely differ share a prism, so a straight wall stays one piece.
void add_stack(indexed_triangle_set& its, const std::vector<FeatureSlab>& slabs, double lo, double hi, double margin)
{
    const int    count = std::clamp(int(std::ceil((hi - lo) / std::max(margin, 0.1) - 1e-9)), 1, MAX_BANDS);
    const double band  = (hi - lo) / count;
    struct Prism
    {
        int        last_band;
        double     z0, z1, area;
        ExPolygons shape;
    };
    std::vector<Prism> prisms;
    for (int k = 0; k < count; ++k) {
        // The same expression for a band's top and the next band's bottom, so
        // neighbouring prisms meet exactly.
        const double z0 = lo + k * band, z1 = k + 1 == count ? hi : lo + (k + 1) * band;
        ExPolygons   shapes;
        for (const auto& slab : slabs)
            if (slab.z_hi >= z0 - margin && slab.z_lo <= z1 + margin)
                append(shapes, slab.shape);
        // Compared before simplifying, which picks different corners from
        // nearly equal outlines.
        auto shape = shapes.empty() ? ExPolygons{} : grown(shapes, margin);
        if (shape.empty())
            continue;
        const double area = total_area(shape);
        if (!prisms.empty() && prisms.back().last_band == k - 1) {
            auto&        last    = prisms.back();
            const double changed = total_area(diff_ex(shape, last.shape)) + total_area(diff_ex(last.shape, shape));
            if (changed <= 0.01 * std::max(last.area, area)) {
                append(last.shape, std::move(shape));
                last.shape     = union_ex(last.shape);
                last.area      = total_area(last.shape);
                last.z1        = z1;
                last.last_band = k;
                continue;
            }
        }
        prisms.push_back({k, z0, z1, area, std::move(shape)});
    }
    for (const auto& prism : prisms)
        add_prism(its, simplified(prism.shape), prism.z0, prism.z1);
}

// Every feature as slabs: its own, its footprint over its height, or its
// bounding box. lo and hi are the heights they span.
std::vector<FeatureSlab> group_slabs(const std::vector<const ModelFeature*>& features, bool follow, double& lo, double& hi)
{
    std::vector<FeatureSlab> slabs;
    lo = std::numeric_limits<double>::max();
    hi = std::numeric_limits<double>::lowest();
    for (const auto* feature : features) {
        if (!feature->box.defined)
            throw std::runtime_error("The feature " + feature->id + " has no geometry.");
        const double z0 = feature->box.min.z(), z1 = feature->box.max.z();
        lo = std::min(lo, z0);
        hi = std::max(hi, z1);
        if (follow && !feature->slabs.empty())
            slabs.insert(slabs.end(), feature->slabs.begin(), feature->slabs.end());
        else if (follow && !feature->footprint.empty())
            slabs.push_back({z0, z1, feature->footprint});
        else {
            const auto &a = feature->box.min, &b = feature->box.max;
            slabs.push_back({z0, z1,
                             {ExPolygon(Polygon{Point::new_scale(a.x(), a.y()), Point::new_scale(b.x(), a.y()), Point::new_scale(b.x(), b.y()),
                                                Point::new_scale(a.x(), b.y())})}});
        }
    }
    return slabs;
}
} // namespace

indexed_triangle_set feature_modifier_mesh(const ModelFeature& feature, bool follow, double margin)
{
    if (!feature.box.defined)
        throw std::runtime_error("This feature has no geometry.");
    margin = std::max(0., margin);
    // A level feature without a margin still gets a printable thickness.
    const double pad = std::max(0., 0.1 - feature.box.size().z() - 2. * margin) / 2.;
    const double z0 = feature.box.min.z() - margin - pad, z1 = feature.box.max.z() + margin + pad;
    indexed_triangle_set its;
    if (follow && !feature.slabs.empty())
        add_stack(its, feature.slabs, z0, z1, margin);
    else if (follow && !feature.footprint.empty())
        add_prism(its, simplified(grown(feature.footprint, margin)), z0, z1);
    else {
        const Vec3d lo = feature.box.min - Vec3d(margin, margin, margin + pad);
        const Vec3d size = feature.box.max + Vec3d(margin, margin, margin + pad) - lo;
        its              = its_make_cube(size.x(), size.y(), size.z());
        for (auto& v : its.vertices)
            v += lo.cast<float>();
    }
    if (its.indices.empty())
        throw std::runtime_error("The modifier mesh is empty.");
    return its;
}

indexed_triangle_set feature_modifier_mesh(const std::vector<const ModelFeature*>& features, bool follow, double margin)
{
    if (features.empty())
        throw std::runtime_error("No features to wrap.");
    if (features.size() == 1)
        return feature_modifier_mesh(*features.front(), follow, margin);
    margin = std::max(0., margin);
    // The stack unites whatever shares a band.
    double     lo = 0., hi = 0.;
    const auto slabs = group_slabs(features, follow, lo, hi);
    // A level group without a margin still gets a printable thickness.
    const double         pad = std::max(0., 0.1 - (hi - lo) - 2. * margin) / 2.;
    indexed_triangle_set its;
    add_stack(its, slabs, lo - margin - pad, hi + margin + pad, margin);
    if (its.indices.empty())
        throw std::runtime_error("The modifier mesh is empty.");
    return its;
}

// ------------------------------------------------- what supports would hold up ----

namespace {
// A blocker reaches at least this far past what it covers: the layers the slicer plans and
// the ones worked out here differ by a line's width at most.
constexpr double BLOCKER_MARGIN_MM = 1.;

// These features with the overhangs that adjoin them, and those that adjoin those. One
// underside is often found as a large patch with slivers along its rim, where its faces
// meet at a corner only, and the supports reach for each of them.
std::vector<const ModelFeature*> with_adjoining_overhangs(const FeatureReport& report, std::vector<const ModelFeature*> features)
{
    const double beside = report.params.line_width, level = report.params.layer_height;
    const auto   slabs_of = [](const ModelFeature& feature) {
        double lo = 0., hi = 0.;
        return group_slabs({&feature}, true, lo, hi);
    };
    const auto adjoin = [&](const ModelFeature& a, const ModelFeature& b) {
        for (int axis = 0; axis < 3; ++axis) {
            const double pad = axis == 2 ? level : beside;
            if (a.box.min[axis] > b.box.max[axis] + pad || b.box.min[axis] > a.box.max[axis] + pad)
                return false;
        }
        const auto other = slabs_of(b);
        for (const auto& mine : slabs_of(a)) {
            const auto grown_shape = offset_ex(mine.shape, float(scale_(beside)));
            for (const auto& theirs : other)
                if (mine.z_lo <= theirs.z_hi + level && theirs.z_lo <= mine.z_hi + level && !intersection_ex(grown_shape, theirs.shape).empty())
                    return true;
        }
        return false;
    };
    for (size_t next = 0; next < features.size(); ++next) {
        if (features[next]->kind != "overhang" || !features[next]->box.defined)
            continue;
        for (const auto& other : report.features)
            if (other.kind == "overhang" && other.box.defined && std::find(features.begin(), features.end(), &other) == features.end() &&
                adjoin(*features[next], other))
                features.push_back(&other);
    }
    return features;
}
// Cache the layer differences across features. The outline of a detected face only tells us where to
// look. Its bounding box cannot distinguish a long lip along a wall from a thin arm sticking out.
struct OverhangLayer
{
    bool                     known = false;
    ExPolygons               pieces;
    std::vector<BoundingBox> boxes;
    std::vector<char>        taken;
};

using OverhangRegions = std::map<int, ExPolygons>;

OverhangRegions find_undersides(const FeatureReport& report, const std::vector<const ModelFeature*>& features,
                                 std::vector<OverhangLayer>& found)
{
    const auto& layers = report.solid;
    if (layers.size() < 2 || features.empty())
        return {};
    const auto& p = report.params;
    const double angle = std::min(p.support_angle > EPSILON ? p.support_angle + 1. : 30., 89.) * PI / 180.;
    const float touch = float(scale_(p.support_width));
    const auto overhangs = [&](size_t i) -> OverhangLayer& {
        auto& layer = found[i];
        if (!layer.known) {
            layer.known = true;
            const auto& below = layers[i - 1];
            const float reach = float(scale_((below.z_hi - below.z_lo) / std::tan(angle)));
            layer.pieces = diff_ex(layers[i].shape, offset_ex(below.shape, reach, ClipperLib::jtSquare, 0.));
            for (const auto& piece : layer.pieces)
                layer.boxes.push_back(get_extents(piece));
            layer.taken.assign(layer.pieces.size(), 0);
        }
        return layer;
    };
    // Start with pieces under the features, then follow pieces touching in the next or previous layer.
    std::vector<std::pair<size_t, size_t>> queue;
    const auto take = [&](size_t i, const ExPolygons& shape, const BoundingBox& box) {
        auto& layer = overhangs(i);
        for (size_t k = 0; k < layer.pieces.size(); ++k)
            if (!layer.taken[k] && layer.boxes[k].overlap(box) && !intersection_ex(shape, ExPolygons{layer.pieces[k]}).empty()) {
                layer.taken[k] = 1;
                queue.emplace_back(i, k);
            }
    };
    double     lo = 0., hi = 0.;
    const auto slabs = group_slabs(features, true, lo, hi);
    for (const auto& slab : slabs) {
        const auto shape = offset_ex(slab.shape, touch);
        const auto box   = get_extents(shape);
        for (size_t i = 1; i < layers.size(); ++i)
            // The layer the surface is the bottom of, which starts where the surface is or just above.
            if (layers[i].z_hi > slab.z_lo - EPSILON && layers[i].z_lo < slab.z_hi + (layers[i].z_hi - layers[i].z_lo) + EPSILON)
                take(i, shape, box);
    }
    for (size_t next = 0; next < queue.size(); ++next) {
        const auto [i, k]  = queue[next];
        const auto shape   = offset_ex(ExPolygons{found[i].pieces[k]}, touch);
        const auto box     = get_extents(shape);
        if (i > 1)
            take(i - 1, shape, box);
        if (i + 1 < layers.size())
            take(i + 1, shape, box);
    }
    OverhangRegions result;
    // Keep the slicer's polygon order within a layer when two clusters meet.
    std::sort(queue.begin(), queue.end());
    for (const auto& [i, k] : queue) {
        result[int(i)].push_back(found[i].pieces[k]);
        found[i].taken[k] = false;
    }
    return result;
}

bool small_overhang(const FeatureReport& report, const OverhangRegions& regions)
{
    const auto& p = report.params;
    if (!p.remove_small_overhangs || regions.empty())
        return false;
    const float width = float(scale_(p.support_width));
    const auto outline = [&](int i) -> const ExPolygons& { return report.solid[i].shape; };
    for (const auto& [i, pieces] : regions) {
        // Preserve cantilevers and islands. Measure reach away from the support beneath the piece,
        // never length along its edge. Floating islands are also reported independently.
        const auto& below = outline(i - 1);
        if (!diff_ex(pieces, offset_ex(below, float(scale_(3.)) + width)).empty())
            return false;
    }
    if (p.tree_support)
        return TreeSupport::only_small_overhangs(regions, width, outline);

    // Normal supports expand the candidate back to the full unsupported area before the
    // opening and two-line-width test in SupportMaterial.cpp.
    ExPolygons merged;
    for (const auto& [i, pieces] : regions) {
        const auto& below = report.solid[i - 1];
        const double angle = std::min(p.support_angle + 1., 89.) * PI / 180.;
        const float reach = float(scale_((below.z_hi - below.z_lo) / std::tan(angle)));
        auto full = diff_ex(intersection_ex(offset_ex(pieces, reach, ClipperLib::jtSquare, 0.), outline(i)), below.shape);
        append(merged, offset_ex(full, width));
    }
    const auto opened = offset_ex(union_ex(merged), -width);
    if (opened.empty())
        return true;
    const auto size = get_extents(opened).size();
    return size.x() < 2. * width || size.y() < 2. * width;
}

// Do the polygon work once on the detection worker. Risk cards and tool calls read the same result.
void mark_filtered_overhangs(FeatureReport& report, const std::function<void()>& cancel)
{
    if (report.solid.size() < 2)
        return;
    std::vector<OverhangLayer> found(report.solid.size());
    const auto& p = report.params;
    for (auto& feature : report.features) {
        auto& m = feature.measures;
        if (feature.kind != "overhang" || !m.value("needs_support", false) || m.value("bridged_percent", 0.) >= BRIDGED_PERCENT ||
            feature.footprint.empty())
            continue;
        cancel();
        const auto regions = find_undersides(report, {&feature}, found);
        if (regions.empty() && feature.box.size().z() <= p.layer_height + EPSILON)
            m["support_exemption"] = "rests_on_layer_below";
        else if (small_overhang(report, regions))
            m["support_exemption"] = "small_overhang";
        else
            continue;
        m["needs_support"] = false;
    }
}
} // namespace

std::vector<FeatureSlab> supported_undersides(const FeatureReport& report, const std::vector<const ModelFeature*>& features)
{
    std::vector<OverhangLayer> found(report.solid.size());
    std::vector<FeatureSlab> result;
    auto regions = find_undersides(report, features, found);
    for (auto& [i, pieces] : regions)
        result.push_back({report.solid[i].z_lo, report.solid[i].z_hi, std::move(pieces)});
    return result;
}

indexed_triangle_set support_blocker_mesh(const FeatureReport&                    report,
                                          const std::vector<const ModelFeature*>& features,
                                          bool                                    follow,
                                          double                                  margin,
                                          double*                                 held_up_mm2)
{
    if (held_up_mm2)
        *held_up_mm2 = 0.;
    // A box is used as it is.
    if (!follow)
        return feature_modifier_mesh(features, false, margin);
    const auto whole = with_adjoining_overhangs(report, features);
    auto       under = supported_undersides(report, whole);
    // So is a feature with nothing over it to hold up and no neighbour.
    if (under.empty() && whole.size() == features.size())
        return feature_modifier_mesh(features, true, margin);
    double lo = 0., hi = 0.;
    auto   slabs = group_slabs(whole, true, lo, hi);
    ExPolygons all;
    for (auto& slab : under) {
        lo = std::min(lo, slab.z_lo);
        hi = std::max(hi, slab.z_hi);
        append(all, slab.shape);
        slabs.push_back(std::move(slab));
    }
    if (held_up_mm2)
        *held_up_mm2 = total_area(union_ex(all)) * SCALING_FACTOR * SCALING_FACTOR;
    margin = std::max(margin, BLOCKER_MARGIN_MM);
    indexed_triangle_set its;
    add_stack(its, slabs, lo - margin, hi + margin, margin);
    if (its.indices.empty())
        throw std::runtime_error("The blocker mesh is empty.");
    return its;
}

// ------------------------------------------------- modifiers fitted to solid ----

namespace {
struct Band
{
    double z0, z1;      // world mm
    size_t first, last; // layers of the report's solid
};

// Whole groups of the planned layers, at least a millimetre thick and no more
// than MAX_BANDS of them. Every modifier of the object is built from the same
// ones, so two of them never differ inside a band, and their limits are layer
// boundaries, which no slicing plane lies on.
std::vector<Band> modifier_bands(const std::vector<FeatureSlab>& layers)
{
    std::vector<Band> bands;
    const double      target = std::max(1., (layers.back().z_hi - layers.front().z_lo) / MAX_BANDS);
    for (size_t i = 0; i < layers.size(); ++i) {
        if (bands.empty() || bands.back().z1 - bands.back().z0 >= target - EPSILON)
            bands.push_back({layers[i].z_lo, layers[i].z_hi, i, i});
        else {
            bands.back().z1   = layers[i].z_hi;
            bands.back().last = i;
        }
    }
    return bands;
}

ExPolygons spread(const ExPolygons& shapes, double by)
{
    // Square corners stay within the distance asked for and add few points.
    return offset_ex(shapes, float(scale_(by)), ClipperLib::jtSquare);
}

// What is left of `side` once its fringes are gone: the parts within `width` of
// `other` that have no body of their own behind them. A strip along a cut goes;
// a wall that is cut across stays.
ExPolygons without_fringe(const ExPolygons& side, const ExPolygons& other, double width)
{
    if (side.empty() || other.empty())
        return side;
    const auto core = diff_ex(side, spread(other, width));
    if (core.empty())
        return {};
    // A little further back than it was taken, so that rounding leaves no hairline.
    return intersection_ex(side, spread(core, 1.05 * width));
}

// The solid a modifier should hold in one band: `wanted` cut out of `solid`, with
// the cuts cleaned. `others` are the modifiers already there, as they cover this
// band: the solid falls into cells along their cuts. Within one connected piece
// of a cell, a strip narrower than `fringe` joins the side it lies along. So a
// cut either stays that far from the surface and from the other cuts, or falls
// exactly on a cut that is already there. Pieces are judged one at a time: what
// lies across an air gap is no reason to drop a wall. With whole_only a piece is
// held entire or not at all, for a band the features only come near.
ExPolygons held_solid(const ExPolygons& wanted, const ExPolygons& solid, const std::vector<ExPolygons>& others, double fringe, bool whole_only)
{
    std::vector<ExPolygons> cells{solid};
    for (const auto& other : others) {
        if (other.empty())
            continue;
        std::vector<ExPolygons> split;
        for (const auto& cell : cells) {
            auto inside = intersection_ex(cell, other), outside = diff_ex(cell, other);
            if (!inside.empty())
                split.push_back(std::move(inside));
            if (!outside.empty())
                split.push_back(std::move(outside));
        }
        cells = std::move(split);
    }
    ExPolygons held;
    for (const auto& cell : cells)
        for (const auto& piece : cell) {
            const ExPolygons whole{piece};
            auto             in = intersection_ex(whole, wanted);
            if (in.empty())
                continue;
            in = without_fringe(in, diff_ex(whole, in), fringe);
            if (in.empty())
                continue;
            const auto out = without_fringe(diff_ex(whole, in), in, fringe);
            if (out.empty())
                append(held, whole);
            else if (!whole_only)
                append(held, diff_ex(whole, out));
        }
    return union_ex(held);
}

double outline_mm(const ExPolygons& shapes)
{
    double length = 0.;
    for (const auto& shape : shapes) {
        length += shape.contour.length();
        for (const auto& hole : shape.holes)
            length += hole.length();
    }
    return unscaled<double>(length);
}

// How far the border between held and other solid runs through material: both
// sides' outlines count it once more than the solid's own outline does.
double cut_length(const ExPolygons& held, const ExPolygons& solid)
{
    const double cut = (outline_mm(held) + outline_mm(diff_ex(solid, held)) - outline_mm(solid)) / 2.;
    return cut < 0.05 ? 0. : cut;
}

// Outline points on a grid of 1/64 mm, which is exact as a float and in scaled
// coordinates alike. Two modifiers that share a cut then slice to the very same
// points, whatever origin each mesh is stored around; a few nanometres between
// them would be a region of its own.
ExPolygons on_grid(const ExPolygons& shapes)
{
    const double grid = scale_(1. / 64.);
    const auto   snap = [&](Polygon& polygon) {
        for (auto& point : polygon.points)
            point = Point(coord_t(std::llround(std::round(double(point.x()) / grid) * grid)),
                          coord_t(std::llround(std::round(double(point.y()) / grid) * grid)));
    };
    ExPolygons result = shapes;
    for (auto& shape : result) {
        snap(shape.contour);
        for (auto& hole : shape.holes)
            snap(hole);
    }
    // Snapping can fold a sliver over itself; the union drops what that leaves.
    return union_ex(result);
}

// Snapping moves an outline by up to 0.016 mm.
constexpr double GRID_SLACK = 0.02;
// A prism's faces keep at least this far from every surface they do not cut.
constexpr double SURFACE_CLEARANCE = 0.05;

// The prism outline for one band: the held solid and the air around it out to
// `reach`, but never as near to solid it does not hold as to solid it does. Its
// faces pass through material along the cut only, and through air clear of
// every surface, down to gaps of twice the clearance.
ExPolygons outline_around(const ExPolygons& held, const ExPolygons& solid, double reach)
{
    // What snapping shaved off the held side must not count as solid left out.
    const auto rest = diff_ex(solid, spread(held, GRID_SLACK));
    if (rest.empty())
        return spread(held, reach);
    ExPolygons outline = held;
    for (double step : {SURFACE_CLEARANCE, 0.1, 0.25, 0.5, 1., 2., 4., 8., 20.}) {
        const double by = std::min(step, reach);
        append(outline, diff_ex(spread(held, by), spread(rest, by)));
        if (step >= reach)
            break;
    }
    return union_ex(outline);
}

bool same_shape(const ExPolygons& a, const ExPolygons& b) { return diff_ex(a, b).empty() && diff_ex(b, a).empty(); }
} // namespace

ModifierShape fitted_feature_modifier(const FeatureReport&                      report,
                                      const std::vector<const ModelFeature*>&   features,
                                      bool                                      follow,
                                      double                                    margin,
                                      const std::vector<indexed_triangle_set>& other_modifiers)
{
    if (features.empty())
        throw std::runtime_error("No features to wrap.");
    margin = std::max(0., margin);
    ModifierShape result;
    // A report without layers, as tests build by hand, gives the plain mesh.
    if (report.solid.empty()) {
        result.mesh = feature_modifier_mesh(features, follow, margin);
        return result;
    }
    double     lo = 0., hi = 0.;
    const auto slabs = group_slabs(features, follow, lo, hi);
    // A level group without a margin still takes the band it lies in.
    const double pad    = std::max(0., 0.1 - (hi - lo) - 2. * margin) / 2.;
    const double up     = margin + pad;
    const double reach  = std::max(margin, SURFACE_CLEARANCE);
    const double fringe = 2. * report.params.line_width;
    std::vector<Band>  bands;
    std::vector<float> heights;
    for (const auto& band : modifier_bands(report.solid))
        if (band.z1 > lo - up + EPSILON && band.z0 < hi + up - EPSILON) {
            bands.push_back(band);
            heights.push_back(float((band.z0 + band.z1) / 2.));
        }
    // The modifiers already there, as they cover each band.
    std::vector<std::vector<ExPolygons>> others;
    for (const auto& mesh : other_modifiers)
        if (!mesh.indices.empty() && !heights.empty())
            others.push_back(slice_mesh_ex(mesh, heights, MeshSlicingParamsEx{}, [] {}));

    struct Prism
    {
        size_t     last_band;
        double     z0, z1;
        ExPolygons shape;
    };
    std::vector<Prism> prisms;
    for (size_t k = 0; k < bands.size(); ++k) {
        const auto& band = bands[k];
        ExPolygons  shapes, solid;
        for (size_t i = band.first; i <= band.last; ++i)
            append(solid, report.solid[i].shape);
        solid = union_ex(solid);
        if (solid.empty())
            continue;
        // A band the features pass through gives them their margin of material.
        // One they only come near, above or below, is held where that needs no
        // cut: the base under a pin keeps its top whole. A level face that lies
        // on a band's limit passes through the band its material is in, which
        // is the one that has solid under more than its edge.
        bool through = false;
        for (const auto& slab : slabs) {
            const bool inside = slab.z_hi > band.z0 + EPSILON && slab.z_lo < band.z1 - EPSILON;
            const bool level  = slab.z_hi - slab.z_lo < EPSILON;
            const bool on     = level && !inside && slab.z_hi >= band.z0 - EPSILON && slab.z_lo <= band.z1 + EPSILON;
            if (inside || (on && total_area(intersection_ex(slab.shape, solid)) > 0.1 * total_area(slab.shape)))
                through = true;
            else if (!(slab.z_hi + up > band.z0 + EPSILON && slab.z_lo - up < band.z1 - EPSILON))
                continue;
            append(shapes, slab.shape);
        }
        if (shapes.empty())
            continue;
        const auto wanted = simplified(grown(shapes, margin));
        if (!follow) {
            // A box is used as it is: it cuts wherever it ends.
            result.cut_mm = std::max(result.cut_mm, cut_length(intersection_ex(solid, wanted), solid));
            continue;
        }
        std::vector<ExPolygons> cells;
        for (const auto& other : others)
            cells.push_back(other[k]);
        const auto fitted = held_solid(wanted, solid, cells, fringe, !through);
        if (fitted.empty())
            continue;
        result.cut_mm = std::max(result.cut_mm, cut_length(fitted, solid));
        auto shape    = outline_around(on_grid(fitted), solid, reach);
        if (shape.empty())
            continue;
        // Bands that hold the same solid share a prism, so a straight wall stays one piece.
        if (!prisms.empty() && prisms.back().last_band + 1 == k && same_shape(prisms.back().shape, shape)) {
            prisms.back().z1        = band.z1;
            prisms.back().last_band = k;
        } else
            prisms.push_back({k, band.z0, band.z1, std::move(shape)});
    }
    result.cut_mm = std::round(result.cut_mm * 10.) / 10.;
    if (!follow) {
        result.mesh = feature_modifier_mesh(features, false, margin);
        return result;
    }
    if (prisms.empty())
        throw std::runtime_error("Nothing solid is left inside this modifier once strips thinner than two walls are left to their "
                                 "surroundings, so it would change nothing. Give it a larger margin_mm if it is meant to take in the "
                                 "material around the feature, or put the setting on the object.");
    for (const auto& prism : prisms)
        add_prism(result.mesh, prism.shape, prism.z0, prism.z1);
    if (result.mesh.indices.empty())
        throw std::runtime_error("The modifier mesh is empty.");
    return result;
}

bool looks_like_test_piece(const std::string& name)
{
    std::string lower = name;
    for (auto& c : lower)
        if (static_cast<unsigned char>(c) < 0x80)
            c = char(std::tolower(static_cast<unsigned char>(c)));
    // A test piece suppresses ordinary overhang warnings. Keep token starts,
    // camelCase and the common FDMTest name, but don't match "latest.stl".
    for (size_t i = lower.find("test"); i != std::string::npos; i = lower.find("test", i + 4))
        if (i == 0 || lower[i - 1] < 'a' || lower[i - 1] > 'z' ||
            (name[i] == 'T' && name[i - 1] >= 'a' && name[i - 1] <= 'z'))
            return true;
    // The last seven are the Chinese for test, calibration (two words), overhang,
    // bridging, tolerance and stringing, as UTF-8 bytes.
    for (const char* word : {"fdmtest", "calib", "benchmark", "benchy", "torture", "tolerance", "overhang", "bridging", "stringing",
                             "retraction", "\xE6\xB5\x8B\xE8\xAF\x95", "\xE6\xA0\xA1\xE5\x87\x86", "\xE6\xA0\x87\xE5\xAE\x9A",
                             "\xE6\x82\xAC\xE5\x9E\x82", "\xE6\xA1\xA5\xE6\x8E\xA5", "\xE5\x85\xAC\xE5\xB7\xAE",
                             "\xE6\x8B\x89\xE4\xB8\x9D"})
        if (lower.find(word) != std::string::npos)
            return true;
    return false;
}

} // namespace Slic3r::AIPrintAssistant
