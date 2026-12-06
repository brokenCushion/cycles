/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "deep/reconstruction.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_set>

CCL_NAMESPACE_BEGIN

namespace deep {
namespace {

/* Compensated summation keeps small weighted contributions visible. */
class Sum {
 public:
  void add(const double value)
  {
    const double corrected = value - correction_;
    const double next = value_ + corrected;
    correction_ = (next - value_) - corrected;
    value_ = next;
  }
  double value() const
  {
    return value_;
  }

 private:
  double value_ = 0.0;
  double correction_ = 0.0;
};

struct Boundary {
  double depth;
  double alpha;
  size_t sample;
  int object;
  int facing;
};

}  // namespace

std::vector<SurfaceSample> reconstruct(const PixelLedger &pixel, const bool with_ids)
{
  std::unordered_set<uint64_t> ids;
  std::vector<const CameraSample *> samples;
  double max_weight = 0.0;
  for (const CameraSample &sample : pixel.samples) {
    if (!sample.complete) {
      throw std::invalid_argument("Deep sample visibility chain is incomplete");
    }
    if (!ids.insert(sample.id).second) {
      throw std::invalid_argument("Duplicate deep camera sample identity");
    }
    if (!std::isfinite(sample.weight) || sample.weight < 0.0) {
      throw std::invalid_argument("Deep sample weight must be finite and nonnegative");
    }
    for (const SurfaceEvent &event : sample.events) {
      if (!std::isfinite(event.depth) || event.depth <= 0.0 || !std::isfinite(event.alpha) ||
          event.alpha < 0.0 || event.alpha > 1.0)
      {
        throw std::invalid_argument("Invalid deep surface depth or local opacity");
      }
    }
    max_weight = std::max(max_weight, sample.weight);
    samples.push_back(&sample);
  }
  if (max_weight == 0.0) {
    throw std::invalid_argument("Deep pixel requires positive total sample weight");
  }
  std::sort(
      samples.begin(), samples.end(), [](const auto *a, const auto *b) { return a->id < b->id; });

  std::vector<double> weights, transmittance(samples.size(), 1.0);
  std::vector<Boundary> boundaries;
  Sum total;
  for (size_t i = 0; i < samples.size(); ++i) {
    /* Common scaling avoids overflow when individually valid weights sum above
     * DBL_MAX. It cancels in the before/after ratio. */
    const double weight = samples[i]->weight / max_weight;
    weights.push_back(weight);
    total.add(weight);
    if (weight == 0.0) {
      continue;
    }
    for (const SurfaceEvent &event : samples[i]->events) {
      if (event.alpha > 0.0) {
        boundaries.push_back({event.depth, event.alpha, i, event.object, event.facing});
      }
    }
  }
  std::sort(
      boundaries.begin(), boundaries.end(), [with_ids](const Boundary &a, const Boundary &b) {
        if (a.depth != b.depth) {
          return a.depth < b.depth;
        }
        if (with_ids && a.object != b.object) {
          return a.object < b.object;
        }
        if (a.sample != b.sample) {
          return a.sample < b.sample;
        }
        return a.alpha < b.alpha;
      });

  std::vector<SurfaceSample> result;
  double before = total.value();
  for (size_t i = 0; i < boundaries.size() && before > 0.0;) {
    const double depth = boundaries[i].depth;
    const int object = boundaries[i].object;
    if (with_ids && object < 0) {
      throw std::invalid_argument("Deep ID surface lacks an object index");
    }
    int provenance = object, facing = boundaries[i].facing;
    do {
      const Boundary &event = boundaries[i++];
      if (event.object != provenance || event.facing != facing) {
        provenance = -1;
        facing = 0;
      }
      transmittance[event.sample] *= 1.0 - event.alpha;
    } while (i < boundaries.size() && boundaries[i].depth == depth &&
             (!with_ids || boundaries[i].object == object));

    Sum remaining;
    for (size_t j = 0; j < samples.size(); ++j) {
      remaining.add(weights[j] * transmittance[j]);
    }
    double after = remaining.value();
    if (after > before) {
      /* Only rounding-sized increases may be clamped. */
      if (after - before > 8.0 * std::numeric_limits<double>::epsilon() * before) {
        throw std::runtime_error("Deep transmittance unexpectedly increased");
      }
      after = before;
    }
    if (after < before) {
      result.push_back({depth, 1.0 - after / before, with_ids ? object : provenance, facing});
    }
    before = after;
  }
  return result;
}

}  // namespace deep

CCL_NAMESPACE_END
