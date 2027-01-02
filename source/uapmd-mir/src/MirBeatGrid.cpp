#include "MirBeatGrid.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace uapmd_mir {
namespace {

// Beat This! timestamps have a 20 ms step. A single displaced pulse or a
// one-frame fluctuation should not create a new tempo section.
constexpr double kNoiseSeconds = 0.020;
constexpr double kDriftSeconds = 0.030;
constexpr size_t kMinIntervals = 4;

struct Line {
    double start;
    double period;

    double at(size_t beat) const { return start + period * beat; }
};

// Robust regression of time on beat number. Downweight large residuals on
// successive passes (Huber loss), including errors on the first or last beat.
Line fitLine(std::span<const double> times) {
    const auto last = times.size() - 1;
    Line line{times.front(), (times.back() - times.front()) / last};
    const double center = last * 0.5;
    for (int pass = 0; pass < 6; ++pass) {
        double weight = 0, x = 0, y = 0, xx = 0, xy = 0;
        for (size_t i = 0; i <= last; ++i) {
            const double error = std::abs(times[i] - line.at(i));
            const double w = pass == 0 || error <= kNoiseSeconds ? 1.0 : kNoiseSeconds / error;
            const double offset = i - center;
            weight += w;
            x += w * offset;
            y += w * times[i];
            xx += w * offset * offset;
            xy += w * offset * times[i];
        }
        const double period = (xy - x * y / weight) / (xx - x * x / weight);
        line = {y / weight - period * (center + x / weight), period};
    }
    return line;
}

double median(double a, double b, double c) {
    return std::clamp(b, std::min(a, c), std::max(a, c));
}

bool fits(std::span<const double> times, Line line) {
    auto error = [&](size_t i) { return times[i] - line.at(i); };
    for (size_t i = 1; i + 1 < times.size(); ++i)
        if (std::abs(median(error(i - 1), error(i), error(i + 1))) > kDriftSeconds)
            return false;
    return true;
}

// The largest departure from the line joining the ends locates a tempo
// change even when one side is much longer. Estimate each end locally
// so a bad first or last timestamp does not bias the split.
size_t splitBeat(std::span<const double> times) {
    const size_t last = times.size() - 1;
    const size_t window = std::min(last / 2, size_t{8}) + 1;
    const double start = fitLine(times.first(window)).start;
    const double end = fitLine(times.last(window)).at(window - 1);
    const Line chord{start, (end - start) / last};
    auto error = [&](size_t i) { return times[i] - chord.at(i); };
    size_t split = kMinIntervals;
    double peak = 0;
    for (size_t i = kMinIntervals; i <= last - kMinIntervals; ++i) {
        const double deviation = std::abs(median(error(i - 1), error(i), error(i + 1)));
        if (deviation > peak || (deviation == peak && std::abs(error(i)) > std::abs(error(split)))) {
            peak = deviation;
            split = i;
        }
    }
    return split;
}

struct Region {
    size_t first;
    size_t last;
    Line line;
};

} // namespace

std::vector<BeatGridPoint> fitBeatGrid(std::span<const double> beats, BeatGridMode mode) {
    if (beats.size() < 2)
        throw std::runtime_error("Fewer than two beats detected");
    std::vector<BeatGridPoint> grid;
    if (mode == BeatGridMode::FollowPerformance) {
        for (size_t i = 0; i < beats.size(); ++i)
            grid.push_back({i, beats[i]});
        return grid;
    }

    // Process left to right without recursion. Refit neighboring regions
    // together whenever their combined timing error permits a single tempo.
    std::vector<Region> regions;
    std::vector<size_t> ends{beats.size() - 1};
    size_t first = 0;
    while (!ends.empty()) {
        const size_t last = ends.back();
        const auto times = beats.subspan(first, last - first + 1);
        auto line = fitLine(times);
        if (mode == BeatGridMode::Automatic && last - first >= 2 * kMinIntervals && !fits(times, line)) {
            ends.push_back(first + splitBeat(times));
            continue;
        }
        while (!regions.empty()) {
            const auto previous = regions.back().first;
            const auto combined = beats.subspan(previous, last - previous + 1);
            const auto merged = fitLine(combined);
            if (!fits(combined, merged))
                break;
            first = previous;
            line = merged;
            regions.pop_back();
        }
        regions.push_back({first, last, line});
        first = last;
        ends.pop_back();
    }

    // Prefer an integer BPM only if rounding changes the length of the
    // entire grid by less than half a detection frame. Keep its center fixed.
    if (regions.size() == 1) {
        auto& line = regions.front().line;
        const double bpm = std::round(60.0 / line.period);
        if (bpm > 0) {
            const double delta = (line.period - 60.0 / bpm) * (beats.size() - 1);
            if (std::abs(delta) < kNoiseSeconds / 2) {
                line.start += delta / 2;
                line.period = 60.0 / bpm;
            }
        }
        // A forced constant fit can extrapolate before the source. Move
        // the whole grid forward so clipping the start cannot change BPM.
        line.start = std::max(0.0, line.start);
    }

    // Share each boundary rather than accumulating independently fitted
    // periods. This keeps every segment aligned to absolute project time.
    for (const auto& region : regions) {
        if (grid.empty())
            grid.push_back({0, std::max(0.0, region.line.start)});
        else
            grid.back().seconds = (grid.back().seconds + region.line.start) / 2;
        grid.push_back({region.last, region.line.at(region.last - region.first)});
    }
    return grid;
}

} // namespace uapmd_mir
