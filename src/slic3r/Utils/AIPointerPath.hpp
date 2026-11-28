#pragma once

#include <cstdint>
#include <vector>

// The way of the arrow that flies, once, from a button in the print assistant's chat to what the
// button shows in the application's window: an arc, sometimes bent into an S. Only the sums are
// here, in pixels of the screen, so that they can be tested without a window.
namespace Slic3r::AIPrintAssistant {
struct PathPoint
{
    double x = 0., y = 0.;
};

struct PathRect
{
    double x = 0., y = 0., w = 0., h = 0.;
    bool   empty() const { return w <= 0. || h <= 0.; }
    bool   contains(const PathPoint& point) const { return point.x >= x && point.x <= x + w && point.y >= y && point.y <= y + h; }
};

struct PointerPath
{
    std::vector<PathPoint> points;
    // How far along the path each point is.
    std::vector<double> lengths;
    // How much longer than usual the flight along it takes: 1 is the usual time.
    double pace = 1.;

    bool      empty() const { return points.size() < 2; }
    double    length() const { return lengths.empty() ? 0. : lengths.back(); }
    PathPoint at(double length) const;
};

// What makes one flight unlike the last: the arrow goes where it must, by a way of its own. The
// values here are the plain way; pointer_whim rolls others.
struct PointerWhim
{
    double side = 1.; // 1 arcs toward the top of the screen when there is room, -1 away from it
    double arc  = 1.; // how far it arcs, as a share of the usual
    double sway = 0.; // a second bend that makes an S of the arc, as a share of its height, to either side
    double pace = 1.; // how long the flight takes, as a share of the usual
};
// A whim from a seed: the same seed gives the same whim on every platform.
PointerWhim pointer_whim(std::uint64_t seed);

// From just outside the button to just outside the target, on the side of each that faces the
// other, without leaving bounds. scale is pixels to a device-independent one. There is no path
// at all (empty) when the two are too close for an arrow to say anything. Whatever the whim,
// the way starts and ends at the same places.
PointerPath pointer_path(const PathRect& from, const PathRect& to, const PathRect& bounds, double scale, const PointerWhim& whim = {});

// One moment of the arrow: the part of the path that is drawn, as shares of its length from
// tail to head, and how strongly, from 0 to 1.
struct PointerFrame
{
    double tail    = 0.;
    double head    = 0.;
    double opacity = 0.;
    bool   done    = false;
};

// How long the head takes from the button to the target, in milliseconds: longer for a longer way.
double pointer_flight_ms(const PointerPath& path, double scale);
// The share of the path that stays behind the head once it has landed: a short arrow at the target.
double pointer_keep(const PointerPath& path, double scale);
// The arrow flies out, its line is drawn in after it, lingers as a short arrow at the target and fades.
PointerFrame pointer_frame(double elapsed_ms, double flight_ms, double keep);
double       pointer_total_ms(double flight_ms);

// The outlines to fill for one moment: a line that is thin at its tail and thickens toward the
// head, and the head itself, a dart.
struct PointerShape
{
    std::vector<PathPoint> ribbon;
    std::vector<PathPoint> head;
    PathPoint              tip;
    PathPoint              direction;

    bool empty() const { return head.empty(); }
};
PointerShape pointer_shape(const PointerPath& path, double tail, double head, double scale);
} // namespace Slic3r::AIPrintAssistant
