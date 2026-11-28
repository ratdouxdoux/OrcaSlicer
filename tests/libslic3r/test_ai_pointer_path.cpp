#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include "slic3r/Utils/AIPointerPath.hpp"

namespace AI = Slic3r::AIPrintAssistant;
using Catch::Matchers::WithinAbs;

namespace {
// How far a point is outside a rectangle; 0 inside it.
double outside(const AI::PathRect& rect, const AI::PathPoint& point)
{
    const double dx = std::max({rect.x - point.x, 0., point.x - (rect.x + rect.w)});
    const double dy = std::max({rect.y - point.y, 0., point.y - (rect.y + rect.h)});
    return std::hypot(dx, dy);
}

// The sum of the turns the path makes, in radians: a loop would add a whole turn.
double turned(const AI::PointerPath& path)
{
    double sum = 0.;
    for (size_t i = 2; i < path.points.size(); ++i) {
        const double ax = path.points[i - 1].x - path.points[i - 2].x, ay = path.points[i - 1].y - path.points[i - 2].y;
        const double bx = path.points[i].x - path.points[i - 1].x, by = path.points[i].y - path.points[i - 1].y;
        if (std::hypot(ax, ay) < 1e-9 || std::hypot(bx, by) < 1e-9)
            continue;
        sum += std::atan2(ax * by - ay * bx, ax * bx + ay * by);
    }
    return sum;
}

const AI::PathRect WINDOW{0., 0., 2868., 1692.};
} // namespace

TEST_CASE("Assistant arrow flies from the button to what it shows along an arc", "[AIPrintAssistant][fast]")
{
    // A Show button in the chat at the right, a setting's line in the sidebar at the left.
    const AI::PathRect button{2600., 900., 120., 48.}, line{18., 1267., 640., 58.};
    const auto         path = AI::pointer_path(button, line, WINDOW, 2.);
    REQUIRE_FALSE(path.empty());
    REQUIRE(path.points.size() == path.lengths.size());

    // It leaves just outside the button and lands just outside the line, at the end that faces the button.
    CHECK_FALSE(button.contains(path.points.front()));
    CHECK(outside(button, path.points.front()) < 10.);
    CHECK_FALSE(line.contains(path.points.back()));
    CHECK(outside(line, path.points.back()) < 16.);
    CHECK(path.points.back().x > line.x + line.w);

    // It bends, and nowhere near a whole turn: no loop.
    CHECK(std::abs(turned(path)) > 0.3);
    CHECK(std::abs(turned(path)) < 1.6);

    double worst = 0.;
    bool   rising = true;
    for (size_t i = 0; i < path.points.size(); ++i) {
        worst = std::max(worst, outside(WINDOW, path.points[i]));
        if (i > 0 && path.lengths[i] <= path.lengths[i - 1])
            rising = false;
    }
    CHECK_THAT(worst, WithinAbs(0., 1e-9));
    CHECK(rising);
    CHECK_THAT(path.lengths.front(), WithinAbs(0., 1e-12));
    // Longer than the straight way, but no wandering.
    const double straight = std::hypot(path.points.back().x - path.points.front().x, path.points.back().y - path.points.front().y);
    CHECK(path.length() > straight);
    CHECK(path.length() < 1.15 * straight);

    // A point along it, by length.
    const auto half = path.at(path.length() / 2.);
    CHECK(outside(WINDOW, half) < 1e-9);
    CHECK_THAT(path.at(-5.).x, WithinAbs(path.points.front().x, 1e-12));
    CHECK_THAT(path.at(path.length() + 5.).y, WithinAbs(path.points.back().y, 1e-12));
}

TEST_CASE("Assistant arrow is a plain arc on a short way and no arrow at all beside its target", "[AIPrintAssistant][fast]")
{
    const AI::PathRect button{900., 600., 80., 30.};
    // A target a hand's width away: a small arc.
    const auto near = AI::pointer_path(button, {700., 600., 80., 30.}, WINDOW, 1.);
    REQUIRE_FALSE(near.empty());
    CHECK(std::abs(turned(near)) < 1.6);
    // Touching targets, a target that holds the button, and empty rectangles get none.
    CHECK(AI::pointer_path(button, {985., 600., 80., 30.}, WINDOW, 1.).empty());
    CHECK(AI::pointer_path(button, {800., 500., 400., 300.}, WINDOW, 1.).empty());
    CHECK(AI::pointer_path(button, {}, WINDOW, 1.).empty());
    CHECK(AI::pointer_path({}, button, WINDOW, 1.).empty());
    // The same two are far enough apart for an arrow at one scale and too near at four times it.
    CHECK_FALSE(AI::pointer_path(button, {780., 600., 80., 30.}, WINDOW, 0.25).empty());
    CHECK(AI::pointer_path(button, {780., 600., 80., 30.}, WINDOW, 1.).empty());
}

TEST_CASE("Assistant arrow stays inside the window", "[AIPrintAssistant][fast]")
{
    auto reach = [](const AI::PointerPath& path) {
        double worst = 0.;
        for (const auto& point : path.points)
            worst = std::max(worst, outside(WINDOW, point));
        return worst;
    };
    // To the Prepare tab at the top of the window.
    const auto to_tab = AI::pointer_path({2600., 900., 120., 48.}, {92., 63., 272., 72.}, WINDOW, 2.);
    REQUIRE_FALSE(to_tab.empty());
    CHECK_THAT(reach(to_tab), WithinAbs(0., 1e-9));

    // Along the top edge there is no room to arc over: it arcs under.
    const AI::PathRect high{2600., 30., 120., 40.}, tab{92., 30., 272., 40.};
    const auto         under = AI::pointer_path(high, tab, WINDOW, 2.);
    REQUIRE_FALSE(under.empty());
    CHECK_THAT(reach(under), WithinAbs(0., 1e-9));
    double lowest = 0.;
    for (const auto& point : under.points)
        lowest = std::max(lowest, point.y);
    CHECK(lowest > 90.);

    // A window with room for neither gets the straight way.
    const AI::PathRect slit{0., 0., 2868., 100.};
    const auto         flat = AI::pointer_path(high, tab, slit, 2.);
    REQUIRE_FALSE(flat.empty());
    for (const auto& point : flat.points) {
        CHECK(point.y > 29.);
        CHECK(point.y < 71.);
    }
}

TEST_CASE("Assistant arrow is drawn in behind its head, drains to a short arrow and fades", "[AIPrintAssistant][fast]")
{
    const auto   path   = AI::pointer_path({2600., 900., 120., 48.}, {18., 1267., 640., 58.}, WINDOW, 2.);
    const double flight = AI::pointer_flight_ms(path, 2.), keep = AI::pointer_keep(path, 2.), total = AI::pointer_total_ms(flight);
    CHECK(flight >= 520.);
    CHECK(flight <= 1150.);
    CHECK(keep > 0.);
    CHECK(keep < 0.2);
    CHECK(total < 3000.);
    // A short way takes less time than a long one.
    CHECK(AI::pointer_flight_ms(AI::pointer_path({900., 600., 80., 30.}, {700., 600., 80., 30.}, WINDOW, 1.), 1.) < flight);

    const auto start = AI::pointer_frame(0., flight, keep);
    CHECK_THAT(start.head, WithinAbs(0., 1e-12));
    CHECK_THAT(start.opacity, WithinAbs(0., 1e-12));
    double head = 0.;
    for (double at = 0.; at <= flight; at += flight / 40.) {
        const auto frame = AI::pointer_frame(at, flight, keep);
        CHECK(frame.head >= head);
        CHECK_THAT(frame.tail, WithinAbs(0., 1e-12));
        CHECK_FALSE(frame.done);
        head = frame.head;
    }
    const auto landed = AI::pointer_frame(flight, flight, keep);
    CHECK_THAT(landed.head, WithinAbs(1., 1e-12));
    CHECK_THAT(landed.opacity, WithinAbs(1., 1e-12));
    // The line then follows the head in, as far as a short arrow.
    const auto draining = AI::pointer_frame(flight + 200., flight, keep);
    CHECK(draining.tail > 0.);
    CHECK(draining.tail < 1. - keep);
    const auto lingering = AI::pointer_frame(flight + 600., flight, keep);
    CHECK_THAT(lingering.tail, WithinAbs(1. - keep, 1e-12));
    CHECK_THAT(lingering.opacity, WithinAbs(1., 1e-12));
    CHECK_FALSE(lingering.done);
    const auto fading = AI::pointer_frame(total - 100., flight, keep);
    CHECK(fading.opacity > 0.);
    CHECK(fading.opacity < 1.);
    CHECK_FALSE(fading.done);
    const auto gone = AI::pointer_frame(total + 1., flight, keep);
    CHECK(gone.done);
    CHECK_THAT(gone.opacity, WithinAbs(0., 1e-12));
}

TEST_CASE("Assistant arrow's outline is a line that thickens toward a dart at its head", "[AIPrintAssistant][fast]")
{
    const double scale = 2.;
    const auto   path  = AI::pointer_path({2600., 900., 120., 48.}, {18., 1267., 640., 58.}, WINDOW, scale);
    REQUIRE_FALSE(path.empty());
    CHECK(AI::pointer_shape(path, 0., 0., scale).empty());
    CHECK(AI::pointer_shape({}, 0., 1., scale).empty());

    for (const double head : {0.02, 0.3, 0.42, 0.7, 1.}) {
        DYNAMIC_SECTION("drawn to " << head)
        {
            const auto shape = AI::pointer_shape(path, 0., head, scale);
            REQUIRE(shape.head.size() == 4);
            const auto tip = path.at(head * path.length());
            CHECK_THAT(shape.tip.x, WithinAbs(tip.x, 1e-9));
            CHECK_THAT(shape.tip.y, WithinAbs(tip.y, 1e-9));
            CHECK_THAT(shape.head.front().x, WithinAbs(tip.x, 1e-9));
            CHECK_THAT(std::hypot(shape.direction.x, shape.direction.y), WithinAbs(1., 1e-9));
            // The head is as wide as it should be and no larger than the way flown.
            const double width = std::hypot(shape.head[1].x - shape.head[3].x, shape.head[1].y - shape.head[3].y);
            CHECK(width <= 11.2 * scale + 1e-6);
            CHECK(width > 0.);
            // The line: two sides of as many points, thin at the tail and thick at the head.
            REQUIRE(shape.ribbon.size() >= 4);
            REQUIRE(shape.ribbon.size() % 2 == 0);
            const size_t sides = shape.ribbon.size() / 2;
            const double thin  = std::hypot(shape.ribbon.front().x - shape.ribbon.back().x, shape.ribbon.front().y - shape.ribbon.back().y);
            const double thick = std::hypot(shape.ribbon[sides - 1].x - shape.ribbon[sides].x, shape.ribbon[sides - 1].y - shape.ribbon[sides].y);
            CHECK_THAT(thin, WithinAbs(1. * scale, 1e-6));
            CHECK_THAT(thick, WithinAbs(3.4 * scale, 1e-6));
            double worst = 0.;
            for (const auto& point : shape.ribbon)
                worst = std::max(worst, outside(WINDOW, point));
            CHECK_THAT(worst, WithinAbs(0., 1e-9));
        }
    }

    // What lingers at the target: the head and a short line behind it.
    const double keep  = AI::pointer_keep(path, scale);
    const auto   short_arrow = AI::pointer_shape(path, 1. - keep, 1., scale);
    REQUIRE(short_arrow.head.size() == 4);
    REQUIRE(short_arrow.ribbon.size() >= 4);
    double farthest = 0.;
    for (const auto& point : short_arrow.ribbon)
        farthest = std::max(farthest, std::hypot(point.x - short_arrow.tip.x, point.y - short_arrow.tip.y));
    CHECK(farthest < 50. * scale);
    // Nothing of a line when tail and head are the same place: the head alone.
    const auto head_only = AI::pointer_shape(path, 0.5, 0.5, scale);
    CHECK(head_only.head.size() == 4);
    CHECK(head_only.ribbon.empty());
}

TEST_CASE("Assistant arrow takes a way of its own each time and always arrives", "[AIPrintAssistant][fast]")
{
    const AI::PathRect button{2600., 900., 120., 48.}, line{18., 1267., 640., 58.};
    const auto         plain = AI::pointer_path(button, line, WINDOW, 2.);
    REQUIRE_FALSE(plain.empty());
    // Without a whim it is the plain way, whoever asks.
    const auto again = AI::pointer_path(button, line, WINDOW, 2., AI::PointerWhim{});
    REQUIRE(again.points.size() == plain.points.size());
    CHECK_THAT(again.length(), WithinAbs(plain.length(), 1e-12));

    const int      rolls = 300;
    int            arrived = 0, inside = 0, ordered = 0, forward = 0;
    int            one_side = 0, other_side = 0;
    std::set<long> lengths;
    for (std::uint64_t seed = 1; seed <= std::uint64_t(rolls); ++seed) {
        const auto path = AI::pointer_path(button, line, WINDOW, 2., AI::pointer_whim(seed));
        if (path.empty())
            continue;
        // It leaves and lands where the plain way does, whatever it does between.
        const double start_off = std::hypot(path.points.front().x - plain.points.front().x, path.points.front().y - plain.points.front().y);
        const double end_off   = std::hypot(path.points.back().x - plain.points.back().x, path.points.back().y - plain.points.back().y);
        if (start_off < 1e-9 && end_off < 1e-9)
            ++arrived;
        // The side of the straight way it strays farthest to, and whether every step of it is a
        // step nearer: an arrow that loops goes back on itself somewhere.
        const double dx = path.points.back().x - path.points.front().x, dy = path.points.back().y - path.points.front().y;
        double       worst = 0., farthest = 0.;
        bool         rising = true, onward = true;
        for (size_t i = 0; i < path.points.size(); ++i) {
            worst = std::max(worst, outside(WINDOW, path.points[i]));
            if (i > 0 && path.lengths[i] <= path.lengths[i - 1])
                rising = false;
            if (i > 0 && dx * (path.points[i].x - path.points[i - 1].x) + dy * (path.points[i].y - path.points[i - 1].y) <= 0.)
                onward = false;
            const double off = dx * (path.points[i].y - path.points.front().y) - dy * (path.points[i].x - path.points.front().x);
            if (std::abs(off) > std::abs(farthest))
                farthest = off;
        }
        if (worst < 1e-9)
            ++inside;
        if (rising)
            ++ordered;
        if (onward && std::abs(turned(path)) < 2.)
            ++forward;
        (farthest > 0. ? one_side : other_side) += 1;
        // To a hundredth of a pixel: whole pixels make different ways look alike.
        lengths.insert(std::lround(path.length() * 100.));
    }
    CHECK(arrived == rolls);
    CHECK(inside == rolls);
    CHECK(ordered == rolls);
    CHECK(forward == rolls);
    // No two alike, as good as, and to both sides.
    CHECK(lengths.size() > size_t(rolls) * 8 / 10);
    CHECK(one_side > rolls / 6);
    CHECK(other_side > rolls / 6);
}

TEST_CASE("Assistant arrow's whims come from a seed and stay within what an arrow can carry", "[AIPrintAssistant][fast]")
{
    // The same seed, the same whim and the same way; another seed, another.
    const auto one = AI::pointer_whim(42), same = AI::pointer_whim(42), other = AI::pointer_whim(43);
    CHECK_THAT(one.arc, WithinAbs(same.arc, 0.));
    CHECK_THAT(one.sway, WithinAbs(same.sway, 0.));
    CHECK_THAT(one.pace, WithinAbs(same.pace, 0.));
    CHECK_THAT(one.side, WithinAbs(same.side, 0.));
    CHECK(std::abs(one.arc - other.arc) + std::abs(one.sway - other.sway) + std::abs(one.pace - other.pace) > 1e-6);
    const AI::PathRect button{2600., 900., 120., 48.}, tab{92., 63., 272., 72.};
    const auto         first = AI::pointer_path(button, tab, WINDOW, 2., one), second = AI::pointer_path(button, tab, WINDOW, 2., same);
    REQUIRE(first.points.size() == second.points.size());
    CHECK_THAT(first.length(), WithinAbs(second.length(), 0.));

    int swayed = 0, low = 0, high = 0;
    for (std::uint64_t seed = 0; seed < 1000; ++seed) {
        const auto whim = AI::pointer_whim(seed);
        const bool bent = whim.sway != 0.;
        if (std::abs(whim.side) != 1. || whim.arc < 0.55 || whim.arc > 1.45 || std::abs(whim.sway) > 0.45 || (bent && std::abs(whim.sway) < 0.2) ||
            whim.pace < 0.88 || whim.pace > 1.18)
            FAIL("seed " << seed << " rolled a whim out of bounds");
        swayed += bent ? 1 : 0;
        low += whim.side < 0. ? 1 : 0;
        high += whim.side > 0. ? 1 : 0;
    }
    // Most arc over and more than half are bent a second time: but not all.
    CHECK(high > low);
    CHECK(low > 200);
    CHECK(swayed > 450);
    CHECK(swayed < 750);

    // A slower whim takes longer over the same way, and a short way is reached whatever the whim.
    AI::PointerWhim slow;
    slow.pace = 1.18;
    const auto plain = AI::pointer_path(button, tab, WINDOW, 2.), slower = AI::pointer_path(button, tab, WINDOW, 2., slow);
    CHECK(AI::pointer_flight_ms(slower, 2.) > AI::pointer_flight_ms(plain, 2.));
    int reached = 0;
    for (std::uint64_t seed = 1; seed <= 200; ++seed) {
        const auto near = AI::pointer_path({900., 600., 80., 30.}, {700., 600., 80., 30.}, WINDOW, 1., AI::pointer_whim(seed));
        if (!near.empty() && outside(WINDOW, near.points.back()) < 1e-9)
            ++reached;
    }
    CHECK(reached == 200);
}
