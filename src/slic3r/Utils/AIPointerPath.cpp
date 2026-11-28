#include "AIPointerPath.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Slic3r::AIPrintAssistant {
namespace {
constexpr double PI = 3.14159265358979323846;

// All in device-independent pixels.
constexpr double START_GAP   = 3.;   // between the button and the tail
constexpr double END_GAP     = 6.;   // between the head and the target
constexpr double EDGE_INSET  = 10.;  // the head keeps this far from a target's corners
constexpr double MIN_LENGTH  = 36.;  // nearer than this, an arrow says nothing
constexpr double MARGIN      = 16.;  // kept from the edge of the window
constexpr double HEAD_LENGTH = 13.;
constexpr double HEAD_WING   = 5.6; // half the head's width
constexpr double HEAD_NOTCH  = 0.66; // the back of the head is drawn in to here
constexpr double TAIL_WIDTH  = 1.;
constexpr double LINE_WIDTH  = 3.4;
constexpr double KEEP_LENGTH = 46.;

constexpr double APPEAR_MS = 90.;
constexpr double DRAIN_MS  = 420.;
constexpr double LINGER_MS = 700.;
constexpr double FADE_MS   = 320.;

PathPoint centre(const PathRect& rect) { return {rect.x + rect.w / 2., rect.y + rect.h / 2.}; }

double ease(double t)
{
    t = std::clamp(t, 0., 1.);
    return t < 0.5 ? 2. * t * t : 1. - (2. - 2. * t) * (2. - 2. * t) / 2.;
}

// Where the straight way from a point outside a rectangle to a point inside it meets the rectangle.
PathPoint edge_crossing(const PathRect& rect, const PathPoint& outside, const PathPoint& inside)
{
    const double dx = inside.x - outside.x, dy = inside.y - outside.y;
    double       enter = 0., leave = 1.;
    const auto   clip  = [&](double p, double q) {
        if (p == 0.)
            return q >= 0.;
        const double t = q / p;
        if (p < 0.) {
            if (t > leave)
                return false;
            enter = std::max(enter, t);
        } else {
            if (t < enter)
                return false;
            leave = std::min(leave, t);
        }
        return true;
    };
    if (clip(-dx, outside.x - rect.x) && clip(dx, rect.x + rect.w - outside.x) && clip(-dy, outside.y - rect.y) &&
        clip(dy, rect.y + rect.h - outside.y))
        return {outside.x + enter * dx, outside.y + enter * dy};
    return inside;
}

// Numbers between 0 and 1 that are the same for the same seed on every platform, which the
// standard library's distributions do not promise.
struct Dice
{
    std::uint64_t state;
    double        roll()
    {
        state += 0x9E3779B97F4A7C15ull;
        std::uint64_t mixed = state;
        mixed               = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
        mixed               = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
        mixed ^= mixed >> 31;
        return double(mixed >> 11) / 9007199254740992.;
    }
    double between(double low, double high) { return low + (high - low) * roll(); }
};

// The way from start to end: an arc that bulges by height to one side, swayed by a second bend
// that makes an S of it.
std::vector<PathPoint> trace(const PathPoint& start, const PathPoint& end, double side, double height, double sway)
{
    const double           dx = end.x - start.x, dy = end.y - start.y, length = std::hypot(dx, dy);
    const PathPoint        along{dx / length, dy / length}, across{side * along.y, -side * along.x};
    const double           step = std::clamp(length / 400., 2., 6.);
    std::vector<PathPoint> points;
    points.reserve(size_t(length / step) + 2);
    for (double x = 0.; x < length; x += step) {
        const double bulge = height * std::sin(PI * x / length) + sway * std::sin(2. * PI * x / length);
        points.push_back({start.x + along.x * x + across.x * bulge, start.y + along.y * x + across.y * bulge});
    }
    points.push_back(end);
    return points;
}

// How far the farthest point is outside a rectangle; 0 when all are inside.
double overflow(const std::vector<PathPoint>& points, const PathRect& rect)
{
    double worst = 0.;
    for (const auto& point : points)
        worst = std::max({worst, rect.x - point.x, point.x - (rect.x + rect.w), rect.y - point.y, point.y - (rect.y + rect.h)});
    return worst;
}
} // namespace

PathPoint PointerPath::at(double length) const
{
    if (points.empty())
        return {};
    if (length <= 0. || points.size() == 1)
        return points.front();
    if (length >= lengths.back())
        return points.back();
    const size_t next  = size_t(std::upper_bound(lengths.begin(), lengths.end(), length) - lengths.begin());
    const double span  = lengths[next] - lengths[next - 1];
    const double share = span > 0. ? (length - lengths[next - 1]) / span : 0.;
    return {points[next - 1].x + (points[next].x - points[next - 1].x) * share, points[next - 1].y + (points[next].y - points[next - 1].y) * share};
}

PointerWhim pointer_whim(std::uint64_t seed)
{
    Dice dice{seed};
    // Every value is rolled, whether it is used or not, so that each has its own roll.
    const double side = dice.roll(), arc = dice.between(0.55, 1.45), swayed = dice.roll(), sway = dice.between(0.2, 0.45), sway_side = dice.roll();
    const double pace = dice.between(0.88, 1.18);
    PointerWhim  whim;
    whim.side = side < 0.65 ? 1. : -1.;
    whim.arc  = arc;
    whim.sway = swayed < 0.4 ? 0. : sway_side < 0.5 ? -sway : sway;
    whim.pace = pace;
    return whim;
}

PointerPath pointer_path(const PathRect& from, const PathRect& to, const PathRect& bounds, double scale, const PointerWhim& whim)
{
    PointerPath path;
    scale = std::max(scale, 0.25);
    if (from.empty() || to.empty())
        return path;
    const PathPoint origin = centre(from);
    if (to.contains(origin))
        return path;
    // The head lands on the side of the target that faces the button, away from its corners.
    const double    inset_x = std::min(EDGE_INSET * scale, to.w / 2.), inset_y = std::min(EDGE_INSET * scale, to.h / 2.);
    const PathPoint aim{std::clamp(origin.x, to.x + inset_x, to.x + to.w - inset_x), std::clamp(origin.y, to.y + inset_y, to.y + to.h - inset_y)};
    const PathPoint landing = edge_crossing(to, origin, aim);
    double          dx = landing.x - origin.x, dy = landing.y - origin.y, distance = std::hypot(dx, dy);
    if (distance < 1.)
        return path;
    const PathPoint end{landing.x - dx / distance * END_GAP * scale, landing.y - dy / distance * END_GAP * scale};
    if (from.contains(end))
        return path;
    const PathPoint leaving = edge_crossing(from, end, origin);
    dx = end.x - leaving.x, dy = end.y - leaving.y, distance = std::hypot(dx, dy);
    if (distance < (MIN_LENGTH + START_GAP) * scale)
        return path;
    const PathPoint start{leaving.x + dx / distance * START_GAP * scale, leaving.y + dy / distance * START_GAP * scale};
    const double    length = distance - START_GAP * scale;

    // Arcing to the side the whim asks for when there is room for that, to the other otherwise, and
    // flatter, in the end straight, when the window leaves room for neither.
    const double   over  = dx >= 0. ? 1. : -1.;
    const double   first = whim.side < 0. ? -over : over;
    const PathRect inner = bounds.empty() ? PathRect{-1e9, -1e9, 2e9, 2e9} :
                                            PathRect{bounds.x + MARGIN * scale, bounds.y + MARGIN * scale,
                                                     std::max(0., bounds.w - 2. * MARGIN * scale), std::max(0., bounds.h - 2. * MARGIN * scale)};
    const double height = std::clamp(0.15 * length, 10. * scale, 120. * scale) * std::clamp(whim.arc, 0.25, 2.);
    const double sway   = height * std::clamp(whim.sway, -0.6, 0.6);
    // The two ends may themselves be nearer the edge than the margin: only what the arc adds counts.
    const double ends   = std::max(overflow({start, end}, inner), 0.);
    double       shrink = 1.;
    for (int attempt = 0; attempt < 4 && path.points.empty(); ++attempt, shrink *= 0.6)
        for (const double side : {first, -first}) {
            auto points = trace(start, end, side, height * shrink, sway * shrink);
            if (overflow(points, inner) <= ends + 0.5) {
                path.points = std::move(points);
                break;
            }
        }
    if (path.points.empty())
        path.points = trace(start, end, over, 0., 0.);
    path.pace = std::clamp(whim.pace, 0.5, 2.);

    path.lengths.reserve(path.points.size());
    double run = 0.;
    for (size_t i = 0; i < path.points.size(); ++i) {
        if (i > 0)
            run += std::hypot(path.points[i].x - path.points[i - 1].x, path.points[i].y - path.points[i - 1].y);
        path.lengths.push_back(run);
    }
    return path;
}

double pointer_flight_ms(const PointerPath& path, double scale)
{
    return std::clamp(360. + 0.45 * path.length() / std::max(scale, 0.25), 520., 1150.) * path.pace;
}

double pointer_keep(const PointerPath& path, double scale)
{
    const double length = path.length();
    return length > 0. ? std::clamp(KEEP_LENGTH * std::max(scale, 0.25) / length, 0., 1.) : 1.;
}

double pointer_total_ms(double flight_ms) { return flight_ms + DRAIN_MS + LINGER_MS + FADE_MS; }

PointerFrame pointer_frame(double elapsed_ms, double flight_ms, double keep)
{
    PointerFrame frame;
    elapsed_ms = std::max(elapsed_ms, 0.);
    flight_ms  = std::max(flight_ms, 1.);
    keep       = std::clamp(keep, 0., 1.);
    if (elapsed_ms <= flight_ms) {
        frame.head    = ease(elapsed_ms / flight_ms);
        frame.opacity = std::min(1., elapsed_ms / APPEAR_MS);
        return frame;
    }
    frame.head    = 1.;
    frame.opacity = 1.;
    double since  = elapsed_ms - flight_ms;
    if (since <= DRAIN_MS) {
        frame.tail = (1. - keep) * ease(since / DRAIN_MS);
        return frame;
    }
    frame.tail = 1. - keep;
    since -= DRAIN_MS;
    if (since <= LINGER_MS)
        return frame;
    since -= LINGER_MS;
    if (since < FADE_MS) {
        frame.opacity = 1. - since / FADE_MS;
        return frame;
    }
    frame.opacity = 0.;
    frame.done    = true;
    return frame;
}

PointerShape pointer_shape(const PointerPath& path, double tail, double head, double scale)
{
    PointerShape shape;
    scale = std::max(scale, 0.25);
    if (path.empty())
        return shape;
    const double total = path.length();
    const double to    = std::clamp(head, 0., 1.) * total, from = std::clamp(tail, 0., std::clamp(head, 0., 1.)) * total;
    if (to < scale)
        return shape;
    // The head grows out of the button over its first few lengths.
    const double    size = std::min(HEAD_LENGTH * scale, 0.85 * to);
    const PathPoint tip = path.at(to), behind = path.at(to - size);
    double          dx = tip.x - behind.x, dy = tip.y - behind.y;
    const double    reach = std::hypot(dx, dy);
    if (reach < 1e-6)
        return shape;
    dx /= reach, dy /= reach;
    const double wing = HEAD_WING / HEAD_LENGTH * size;
    shape.tip         = tip;
    shape.direction   = {dx, dy};
    shape.head        = {tip,
                         {tip.x - dx * size - dy * wing, tip.y - dy * size + dx * wing},
                         {tip.x - dx * size * HEAD_NOTCH, tip.y - dy * size * HEAD_NOTCH},
                         {tip.x - dx * size + dy * wing, tip.y - dy * size - dx * wing}};

    // The line ends inside the head, a little past its notch.
    const double until = to - (HEAD_NOTCH - 0.1) * size;
    if (until - from < 1.)
        return shape;
    std::vector<double> stops{from};
    for (auto it = std::upper_bound(path.lengths.begin(), path.lengths.end(), from); it != path.lengths.end() && *it < until; ++it)
        if (*it - stops.back() > 0.25)
            stops.push_back(*it);
    if (until - stops.back() > 0.25)
        stops.push_back(until);
    else
        stops.back() = until;
    if (stops.size() < 2)
        return shape;
    std::vector<PathPoint> middle;
    middle.reserve(stops.size());
    for (const double stop : stops)
        middle.push_back(path.at(stop));
    std::vector<PathPoint> left, right;
    left.reserve(middle.size());
    right.reserve(middle.size());
    for (size_t i = 0; i < middle.size(); ++i) {
        const PathPoint& before = middle[i > 0 ? i - 1 : i];
        const PathPoint& after  = middle[i + 1 < middle.size() ? i + 1 : i];
        double           wx = after.x - before.x, wy = after.y - before.y;
        const double     run = std::hypot(wx, wy);
        if (run < 1e-9)
            continue;
        wx /= run, wy /= run;
        const double share = (stops[i] - from) / (until - from);
        const double half  = (TAIL_WIDTH + (LINE_WIDTH - TAIL_WIDTH) * std::pow(share, 0.75)) * scale / 2.;
        left.push_back({middle[i].x - wy * half, middle[i].y + wx * half});
        right.push_back({middle[i].x + wy * half, middle[i].y - wx * half});
    }
    if (left.size() < 2)
        return shape;
    shape.ribbon = std::move(left);
    shape.ribbon.insert(shape.ribbon.end(), right.rbegin(), right.rend());
    return shape;
}
} // namespace Slic3r::AIPrintAssistant
