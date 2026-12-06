/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "deep/exr_writer.h"
#include "deep/atomic_file_publish.h"

#include <Imath/half.h>
#include <OpenEXR/ImfChannelList.h>
#include <OpenEXR/ImfDeepFrameBuffer.h>
#include <OpenEXR/ImfDeepScanLineOutputFile.h>
#include <OpenEXR/ImfDoubleAttribute.h>
#include <OpenEXR/ImfHeader.h>
#include <OpenEXR/ImfIntAttribute.h>
#include <OpenEXR/ImfPartType.h>
#include <OpenEXR/ImfStdIO.h>
#include <OpenEXR/ImfStringAttribute.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>
#include <tbb/task_group.h>

CCL_NAMESPACE_BEGIN

namespace deep {
namespace {
constexpr double export_error = 1e-6;

Imath::Box2i box(const ImageWindow &w)
{
  const int64_t width = int64_t(w.max_x) - w.min_x + 1;
  const int64_t height = int64_t(w.max_y) - w.min_y + 1;
  if (width <= 0 || height <= 0 || width > std::numeric_limits<int>::max() ||
      height > std::numeric_limits<int>::max())
  {
    throw std::invalid_argument("Invalid or oversized deep image window");
  }
  return {{w.min_x, w.min_y}, {w.max_x, w.max_y}};
}

struct FloatPixel {
  std::vector<float> z, a, back;
  std::vector<uint32_t> id;
};

/* Compare every interval of the two step functions, including either side of
 * their union of boundaries. A small Z rounding error can cause a large T error. */
double check_quantization(const std::vector<SurfaceSample> &source,
                          const FloatPixel &output,
                          const double tolerance = export_error)
{
  size_t i = 0, j = 0;
  double source_t = 1.0, output_t = 1.0, error = 0;
  while (i < source.size() || j < output.z.size()) {
    const double z = std::min(i < source.size() ? source[i].depth : INFINITY,
                              j < output.z.size() ? double(output.z[j]) : INFINITY);
    while (i < source.size() && source[i].depth == z) {
      source_t *= 1.0 - source[i++].alpha;
    }
    while (j < output.z.size() && double(output.z[j]) == z) {
      output_t *= 1.0 - double(output.a[j++]);
    }
    error = std::max(error, std::abs(source_t - output_t));
    if (error > tolerance) {
      throw std::invalid_argument("FLOAT depth/alpha exceeds deep transmittance error budget");
    }
  }
  return error;
}

void merge_pixel(const SurfaceImage &image,
                 FloatPixel &out,
                 const std::vector<SurfaceSample> &tags,
                 const double allowance)
{
  if (!image.error || !image.z_tolerance || image.compact) {
    return;
  }
  std::vector<IntervalSample> curve;
  curve.reserve(tags.size());
  for (size_t i = 0; i < tags.size(); ++i) {
    curve.push_back({out.z[i], out.z[i], out.a[i], tags[i].object, tags[i].facing});
  }
  curve = merge_surface_depths(curve, image.z_tolerance, std::max(0.0, allowance));
  out.z.clear();
  out.back.clear();
  out.a.clear();
  out.id.clear();
  for (const auto &v : curve) {
    out.z.push_back(float(v.front));
    out.back.push_back(float(v.back));
    out.a.push_back(float(v.alpha));
    if (image.ids) {
      out.id.push_back(image.object_manifest[v.object].first);
    }
  }
}

/* Feedback rounding moves each step at most half a HALF spacing of alpha
 * (<= 2^-12 for alpha in [.5, 1]) times the running transmittance, so the
 * worst pixel error is 2^-12; with every alpha below .5 it is 2^-13 and
 * below .03 it is 2^-17. Surface plans enable HALF only when the reserve
 * covers the feedback bound; volume plans need the 2e-5 minimum and rely on
 * measured escalation (a pixel that still does not fit fails with numbers). */
constexpr double half_feedback_bound = 2.5e-4;
constexpr double half_volume_minimum = 2e-5;

/* Exact difference of two step curves (point samples), no throw. */
double step_curve_error(const FloatPixel &a, const FloatPixel &b)
{
  size_t i = 0, j = 0;
  double ta = 1.0, tb = 1.0, error = 0;
  while (i < a.z.size() || j < b.z.size()) {
    const double z = std::min(i < a.z.size() ? double(a.z[i]) : INFINITY,
                              j < b.z.size() ? double(b.z[j]) : INFINITY);
    while (i < a.z.size() && double(a.z[i]) == z) {
      ta *= 1.0 - double(a.a[i++]);
    }
    while (j < b.z.size() && double(b.z[j]) == z) {
      tb *= 1.0 - double(b.a[j++]);
    }
    error = std::max(error, std::abs(ta - tb));
  }
  return error;
}

[[noreturn]] void compact_failure(const SurfaceImage &image,
                                  const size_t p,
                                  const char *what,
                                  const double spent,
                                  const double allowance)
{
  const size_t width = size_t(image.data_window.max_x) - image.data_window.min_x + 1;
  std::ostringstream message;
  message << std::setprecision(6) << "Compact deep " << what << " exceeds its allowance at pixel "
          << int64_t(image.data_window.min_x) + int64_t(p % width) << ','
          << int64_t(image.data_window.min_y) + int64_t(p / width) << ": " << spent << " > "
          << allowance;
  throw std::invalid_argument(message.str());
}

/* Compact surface pixel: out holds FLOAT z/a(/id) for tags, spent is the
 * already measured exact error (FLOAT quantization, optional reduction).
 * Same-object groups merge with the existing exact-product rule and are
 * written as point samples at the group's front depth; HALF rounding error is
 * measured exactly and charged to the same per-pixel ledger. */
void compact_surface_pixel(const SurfaceImage &image,
                           const CompactPlan &plan,
                           FloatPixel &out,
                           const std::vector<SurfaceSample> &tags,
                           double spent,
                           const size_t p)
{
  auto *stats = image.compact_statistics;
  if (stats) {
    stats->pixels++;
    stats->samples_in += out.z.size();
    stats->update(stats->max_quantization, spent);
  }
  std::vector<IntervalSample> curve;
  curve.reserve(tags.size());
  for (size_t i = 0; i < tags.size(); ++i) {
    curve.push_back({out.z[i], out.z[i], out.a[i], tags[i].object, tags[i].facing});
  }
  if (image.error && image.z_tolerance) {
    SurfaceMergeStatistics merge;
    curve = merge_surface_depths(
        curve, image.z_tolerance, std::max(0.0, plan.ledger - spent - plan.half_reserve), &merge);
    spent += merge.spent;
    if (stats) {
      stats->merge_groups += merge.groups;
      stats->merge_rejected += merge.rejected;
      stats->merge_removed += merge.removed;
      stats->update(stats->max_merge, merge.spent);
    }
    for (auto &v : curve) {
      v.alpha = double(float(v.alpha));
      v.back = v.front; /* Point at the group's front; product exact at its end. */
    }
  }
  if (plan.half) {
    FloatPixel before;
    for (const auto &v : curve) {
      before.z.push_back(float(v.front));
      before.a.push_back(float(v.alpha));
    }
    bool done = false;
    for (int level = 0; level < 2 && !done; ++level) {
      auto rounded = round_half_alpha(curve, level);
      FloatPixel after;
      for (const auto &v : rounded) {
        after.z.push_back(float(v.front));
        after.a.push_back(float(v.alpha));
      }
      const double error = step_curve_error(before, after);
      if (spent + error <= plan.ledger) {
        if (stats) {
          stats->half_level[level]++;
          stats->update(stats->max_half, error);
        }
        spent += error;
        curve = std::move(rounded);
        done = true;
      }
      else if (level == 1) {
        compact_failure(image, p, "HALF alpha rounding", spent + error, plan.ledger);
      }
    }
  }
  if (spent > plan.ledger) {
    compact_failure(image, p, "surface publication", spent, plan.ledger);
  }
  out.z.clear();
  out.back.clear();
  out.a.clear();
  out.id.clear();
  for (const auto &v : curve) {
    out.z.push_back(float(v.front));
    out.a.push_back(float(v.alpha));
    if (image.ids) {
      out.id.push_back(image.object_manifest[v.object].first);
    }
  }
  if (stats) {
    stats->samples_out += out.z.size();
    stats->update(stats->max_total, spent);
  }
}

std::vector<FloatPixel> prepare(const SurfaceImage &image)
{
  box(image.display_window);
  const auto dw = box(image.data_window);
  const size_t width = size_t(int64_t(dw.max.x) - dw.min.x + 1);
  const size_t height = size_t(int64_t(dw.max.y) - dw.min.y + 1);
  if (width > std::numeric_limits<size_t>::max() / height ||
      width * height != image.pixels.size() ||
      width > std::numeric_limits<size_t>::max() / sizeof(float *))
  {
    throw std::invalid_argument("Deep image pixel count does not match data window");
  }
  if (!std::isfinite(image.pixel_aspect) || image.pixel_aspect <= 0.0f || image.view.empty() ||
      image.view.find('\0') != std::string::npos)
  {
    throw std::invalid_argument("Invalid deep pixel aspect or view identity");
  }
  if (image.compression != DeepCompression::None && image.compression != DeepCompression::Zips) {
    throw std::invalid_argument("Unsupported deep compression");
  }
  std::vector<FloatPixel> result(image.pixels.size());
  for (size_t p = 0; p < image.pixels.size(); ++p) {
    const auto &pixel = image.pixels[p];
    if (pixel.size() > std::numeric_limits<unsigned int>::max()) {
      throw std::invalid_argument("Deep sample count exceeds UINT");
    }
    double previous = 0.0;
    for (const auto &sample : pixel) {
      if (!std::isfinite(sample.depth) ||
          (image.ids ? sample.depth < previous : sample.depth <= previous) ||
          sample.depth > std::numeric_limits<float>::max() || !std::isfinite(sample.alpha) ||
          sample.alpha <= 0.0 || sample.alpha > 1.0)
      {
        throw std::invalid_argument("Invalid or unsorted reconstructed surface sample");
      }
      const float z = float(sample.depth), a = float(sample.alpha);
      if (z <= 0.0f || a <= 0.0f) {
        throw std::invalid_argument("Surface sample underflows FLOAT export");
      }
      if (image.ids) {
        if (sample.object < 0 || size_t(sample.object) >= image.object_manifest.size()) {
          throw std::invalid_argument("Deep surface object outside manifest");
        }
        result[p].id.push_back(image.object_manifest[sample.object].first);
      }
      result[p].z.push_back(z);
      result[p].a.push_back(a);
      previous = sample.depth;
    }
    const double error = check_quantization(pixel, result[p]);
    if (image.compact) {
      compact_surface_pixel(image, compact_plan(image, false), result[p], pixel, error, p);
    }
    else {
      merge_pixel(image, result[p], pixel, export_error - error);
    }
  }
  return result;
}

/* Manifest keys are the raw MurmurHash3 hex values used by Cycles
 * Cryptomatte, not the exponent-adjusted FLOAT bit patterns. */
std::string id_manifest(const std::vector<std::pair<uint32_t, std::string>> &entries)
{
  std::map<uint32_t, std::string> names;
  for (const auto &entry : entries) {
    const auto inserted = names.emplace(entry);
    if (!inserted.second && inserted.first->second != entry.second) {
      throw std::invalid_argument("Deep ID name hash collision");
    }
  }
  std::ostringstream out;
  out << '{';
  bool first = true;
  for (const auto &entry : names) {
    if (!first) {
      out << ',';
    }
    first = false;
    out << '"' << std::hex << std::setfill('0') << std::setw(8) << entry.first << "\":\"";
    for (const unsigned char c : entry.second) {
      if (c == '"' || c == '\\') {
        out << '\\' << char(c);
      }
      else if (c < 32) {
        out << "\\u" << std::setw(4) << unsigned(c);
      }
      else {
        out << char(c);
      }
    }
    out << '"';
  }
  out << '}';
  return out.str();
}

void insert_ids(Imf::DeepFrameBuffer &fb,
                std::vector<FloatPixel> &pixels,
                const Imath::Box2i &bounds,
                std::vector<uint32_t *> &ids)
{
  ids.reserve(pixels.size());
  for (auto &pixel : pixels) {
    ids.push_back(pixel.id.data());
  }
  const size_t width = size_t(int64_t(bounds.max.x) - bounds.min.x + 1);
  const auto slice = Imf::Slice::Make(
      Imf::UINT, ids.data(), bounds, sizeof(uint32_t *), width * sizeof(uint32_t *));
  fb.insert("id",
            Imf::DeepSlice(Imf::UINT, slice.base, slice.xStride, slice.yStride, sizeof(uint32_t)));
}

Imf::Header make_header(const SurfaceImage &image, const bool volume = false)
{
  if (!std::isfinite(image.z_tolerance) || image.z_tolerance < 0) {
    throw std::invalid_argument("Invalid surface depth tolerance");
  }
  if (image.deep_samples < 0) {
    throw std::invalid_argument("Invalid deep sample limit");
  }
  if (!image.ids && !image.holdout_manifest.empty()) {
    throw std::invalid_argument("Deep holdout manifest requires IDs");
  }
  const auto budget = error_budget(image.error);
  const double declared_error = image.volume_shader_error ? double(image.volume_shader_error) :
                                                            budget.effective;
  if (image.error && image.reduction_error && image.reduction_error != budget.effective) {
    throw std::invalid_argument("Surface reduction must use the shared deep error setting");
  }
  const auto dw = box(image.data_window);
  Imf::Header header(box(image.display_window),
                     dw,
                     image.pixel_aspect,
                     Imath::V2f(0, 0),
                     1,
                     Imf::INCREASING_Y,
                     image.compression == DeepCompression::None ? Imf::NO_COMPRESSION :
                                                                  Imf::ZIPS_COMPRESSION);
  header.setType(Imf::DEEPSCANLINE);
  header.setVersion(1);
  if (image.volume_shader_error) {
    if (!(image.error > 0 && declared_error == 2 * budget.effective && image.volume_step_min > 0 &&
          std::isfinite(image.volume_step_min) && image.volume_step_max >= image.volume_step_min &&
          std::isfinite(image.volume_step_max)))
    {
      throw std::invalid_argument("Invalid shader-evaluated volume metadata/error split");
    }
    header.insert("cycles:deepVolumeMethod",
                  Imf::StringAttribute(image.volume_shader_adaptive ? "shader-eval-adaptive" :
                                                                      "shader-eval"));
    header.insert("cycles:deepVolumeStep", Imf::DoubleAttribute(image.volume_step_max));
    header.insert("cycles:deepVolumeStepMin", Imf::DoubleAttribute(image.volume_step_min));
    header.insert(
        "cycles:deepVolumeStepRule",
        Imf::StringAttribute(std::string(image.volume_shader_adaptive ?
                                             "adaptive midpoint step-doubling; step attributes "
                                             "are starting/maximum material steps; "
                                             "24 refinement levels, 65535 evaluations per ray; " :
                                             "fixed midpoint integration; ") +
                             "per-material minimum world-space voxel edge across its objects; "
                             "explicit world-unit step caps grids and is required without a grid; "
                             "final segment is clipped"));
    header.insert(
        "cycles:deepVolumeErrorProof",
        Imf::StringAttribute(
            "stated, not proven: features narrower than the finest evaluated step can be missed; "
            "validate against a 4x-finer step; reconstruction/publication bound is proven"));
    header.insert("cycles:deepVolumeStepError",
                  Imf::DoubleAttribute(declared_error - budget.effective));
    header.insert("cycles:deepReconstructionError", Imf::DoubleAttribute(budget.effective));
  }
  header.setView(image.view);
  const auto plan = compact_plan(image, volume);
  if (!plan.enabled) {
    for (const char *name : {"Z", "ZBack", "A"}) {
      header.channels().insert(name, Imf::Channel(Imf::FLOAT));
    }
  }
  else {
    header.channels().insert("Z", Imf::Channel(Imf::FLOAT));
    if (plan.zback) {
      header.channels().insert("ZBack", Imf::Channel(Imf::FLOAT));
    }
    header.channels().insert("A", Imf::Channel(plan.half ? Imf::HALF : Imf::FLOAT));
    header.insert("cycles:deepSize", Imf::StringAttribute("compact"));
    header.insert("cycles:deepCompactAlpha", Imf::StringAttribute(plan.half ? "half" : "float"));
    header.insert("cycles:deepCompactZBack",
                  Imf::StringAttribute(plan.zback ?
                                           (volume ? "kept" : "kept; point samples, ZBack = Z") :
                                           "omitted; point samples, ZBack = Z"));
    header.insert("cycles:deepCompactZTolerance",
                  Imf::DoubleAttribute(image.error ? double(image.z_tolerance) : 0.0));
    header.insert("cycles:deepCompactVolumeTolerance",
                  Imf::DoubleAttribute(plan.volume_allowance));
    header.insert("cycles:deepCompactHalfAllowance", Imf::DoubleAttribute(plan.half_reserve));
    header.insert("cycles:deepCompactLedger", Imf::DoubleAttribute(plan.ledger));
    header.insert(
        "cycles:deepCompactRule",
        Imf::StringAttribute(
            "per-pixel ledger: measured FLOAT quantization + volume simplification (exact curve "
            "error) "
            "+ surface merge FLOAT rounding + measured HALF rounding <= ledger; same-object "
            "surface "
            "groups within deepCompactZTolerance are point samples at the group front with exact "
            "product alpha; volume groups keep total optical depth"));
  }
  if (image.ids) {
    header.channels().insert("id", Imf::Channel(Imf::UINT));
    header.insert("cycles:deepIDManifest",
                  Imf::StringAttribute(id_manifest(image.object_manifest)));
    if (!image.holdout_manifest.empty()) {
      for (const auto &entry : image.holdout_manifest) {
        if (std::find(image.object_manifest.begin(), image.object_manifest.end(), entry) ==
            image.object_manifest.end())
        {
          throw std::invalid_argument(
              "Deep holdout manifest entry is absent from the ID manifest");
        }
      }
      header.insert("cycles:deepIDHoldoutManifest",
                    Imf::StringAttribute(id_manifest(image.holdout_manifest)));
    }
    header.insert("cycles:deepIDHash", Imf::StringAttribute("MurmurHash3_32_seed0"));
  }
  header.insert("cycles:frame", Imf::IntAttribute(image.frame));
  header.insert("cycles:depthConvention", Imf::StringAttribute("positive_axial_camera_z"));
  header.insert("cycles:depthUnits", Imf::StringAttribute("scene_units"));
  header.insert("cycles:beautyIdentity", Imf::StringAttribute(image.beauty_identity));
  header.insert("cycles:maxTransmittanceError",
                Imf::DoubleAttribute(
                    image.error ? declared_error :
                                  (image.reduction_error ? image.reduction_error : export_error)));
  if (image.error) {
    header.insert("cycles:deepError", Imf::DoubleAttribute(declared_error));
  }
  if (image.error && image.z_tolerance) {
    header.insert("cycles:deepZTolerance", Imf::DoubleAttribute(image.z_tolerance));
  }
  if (image.deep_samples) {
    header.insert("cycles:deepSamples", Imf::IntAttribute(image.deep_samples));
  }
  /* Do not advertise deepImageState: distinct double depths can round together. */
  try {
    header.sanityCheck();
  }
  catch (const std::exception &error) {
    throw std::invalid_argument(error.what());
  }
  return header;
}

/* Compact channels: HALF alpha (values already exactly representable) and an
 * omitted ZBack, decided by the header. Exact files never take this path. */
struct CompactChannels {
  bool half_alpha = false, zback = true;
  std::vector<std::vector<Imath::half>> alpha;
  std::vector<Imath::half *> pointers;
  explicit CompactChannels(const Imf::Header &header)
  {
    half_alpha = header.channels().findChannel("A")->type == Imf::HALF;
    zback = header.channels().findChannel("ZBack") != nullptr;
  }
  void prepare(std::vector<FloatPixel> &pixels)
  {
    if (!zback) {
      for (const auto &pixel : pixels) {
        for (size_t i = 0; i < pixel.back.size(); ++i) {
          if (pixel.back[i] != pixel.z[i]) {
            throw std::logic_error("Compact ZBack omission requires point samples");
          }
        }
      }
    }
    if (!half_alpha) {
      return;
    }
    alpha.resize(pixels.size());
    pointers.resize(pixels.size());
    for (size_t p = 0; p < pixels.size(); ++p) {
      alpha[p].clear();
      alpha[p].reserve(pixels[p].a.size());
      for (const float a : pixels[p].a) {
        alpha[p].push_back(Imath::half(a));
        if (float(alpha[p].back()) != a) {
          throw std::logic_error("Compact alpha is not HALF-representable");
        }
      }
      pointers[p] = alpha[p].empty() ? nullptr : alpha[p].data();
    }
  }
  void insert(Imf::DeepFrameBuffer &fb,
              const Imath::Box2i &bounds,
              std::vector<float *> &a,
              std::vector<float *> &back,
              const size_t width)
  {
    if (half_alpha) {
      const auto s = Imf::Slice::Make(Imf::HALF,
                                      pointers.data(),
                                      bounds,
                                      sizeof(Imath::half *),
                                      width * sizeof(Imath::half *));
      fb.insert("A", Imf::DeepSlice(Imf::HALF, s.base, s.xStride, s.yStride, sizeof(Imath::half)));
    }
    else {
      const auto s = Imf::Slice::Make(
          Imf::FLOAT, a.data(), bounds, sizeof(float *), width * sizeof(float *));
      fb.insert("A", Imf::DeepSlice(Imf::FLOAT, s.base, s.xStride, s.yStride, sizeof(float)));
    }
    if (zback) {
      const auto s = Imf::Slice::Make(
          Imf::FLOAT, back.data(), bounds, sizeof(float *), width * sizeof(float *));
      fb.insert("ZBack", Imf::DeepSlice(Imf::FLOAT, s.base, s.xStride, s.yStride, sizeof(float)));
    }
  }
};

bool compact_header(const Imf::Header &header)
{
  return header.findTypedAttribute<Imf::StringAttribute>("cycles:deepSize") != nullptr;
}

void serialize(Imf::OStream &stream, const Imf::Header &header, std::vector<FloatPixel> &pixels)
{
  const auto dw = header.dataWindow();
  const size_t width = size_t(int64_t(dw.max.x) - dw.min.x + 1);
  const int height = int(int64_t(dw.max.y) - dw.min.y + 1);
  std::vector<unsigned int> counts;
  std::vector<float *> z, a, back;
  for (auto &pixel : pixels) {
    counts.push_back(static_cast<unsigned int>(pixel.z.size()));
    z.push_back(pixel.z.empty() ? nullptr : pixel.z.data());
    a.push_back(pixel.a.empty() ? nullptr : pixel.a.data());
    back.push_back(pixel.back.empty() ? z.back() : pixel.back.data());
  }
  Imf::DeepFrameBuffer fb;
  fb.insertSampleCountSlice(Imf::Slice::Make(Imf::UINT, counts.data(), dw));
  /* Slice::Make handles signed window offsets without user-code pointer
   * subtraction outside the allocated array; the deep grid stores pointers. */
  const auto zs = Imf::Slice::Make(
      Imf::FLOAT, z.data(), dw, sizeof(float *), width * sizeof(float *));
  std::unique_ptr<CompactChannels> compact;
  if (compact_header(header)) {
    compact = std::make_unique<CompactChannels>(header);
    compact->prepare(pixels);
    fb.insert("Z", Imf::DeepSlice(Imf::FLOAT, zs.base, zs.xStride, zs.yStride, sizeof(float)));
    compact->insert(fb, dw, a, back, width);
  }
  else {
    const auto as = Imf::Slice::Make(
        Imf::FLOAT, a.data(), dw, sizeof(float *), width * sizeof(float *));
    const auto bs = Imf::Slice::Make(
        Imf::FLOAT, back.data(), dw, sizeof(float *), width * sizeof(float *));
    fb.insert("Z", Imf::DeepSlice(Imf::FLOAT, zs.base, zs.xStride, zs.yStride, sizeof(float)));
    fb.insert("ZBack", Imf::DeepSlice(Imf::FLOAT, bs.base, bs.xStride, bs.yStride, sizeof(float)));
    fb.insert("A", Imf::DeepSlice(Imf::FLOAT, as.base, as.xStride, as.yStride, sizeof(float)));
  }
  std::vector<uint32_t *> ids;
  if (header.channels().findChannel("id")) {
    insert_ids(fb, pixels, dw, ids);
  }
  Imf::DeepScanLineOutputFile file(stream, header, 1);
  file.setFrameBuffer(fb);
  file.writePixels(height);
}
}  // namespace

void write_deep_exr(const std::filesystem::path &path, const SurfaceImage &image)
{
  auto pixels = prepare(image);
  const auto header = make_header(image);
  AtomicOutput publication(path);
  std::ofstream output;
  output.exceptions(std::ios::badbit | std::ios::failbit);
  output.open(publication.temporary(), std::ios::binary | std::ios::trunc);
  {
    Imf::StdOFStream stream(output, path.string().c_str());
    serialize(stream, header, pixels);
  }
  output.flush();
  output.close();
  publication.publish();
}

void write_deep_exr(Imf::OStream &stream, const SurfaceImage &image)
{
  auto pixels = prepare(image);
  const auto header = make_header(image);
  serialize(stream, header, pixels);
}

/* Refit continuous volume runs at representable depth boundaries. Rounding
 * depths while retaining every local alpha shifts extinction between cells.
 * Sampling the original cumulative optical depth avoids that drift. Surface
 * steps and gaps remain separate; the full-curve check still decides acceptance. */
static std::vector<IntervalSample> project_volume_depths(const std::vector<IntervalSample> &source)
{
  std::vector<IntervalSample> result;
  result.reserve(source.size());
  for (size_t begin = 0; begin < source.size();) {
    if (source[begin].front == source[begin].back) {
      result.push_back({double(float(source[begin].front)),
                        double(float(source[begin].back)),
                        double(float(source[begin].alpha)),
                        source[begin].object,
                        source[begin].facing});
      ++begin;
      continue;
    }
    size_t end = begin + 1;
    while (end < source.size() && source[end].front == source[end - 1].back &&
           source[end].back > source[end].front)
    {
      ++end;
    }
    double total = 0;
    for (size_t i = begin; i < end; ++i) {
      total -= std::log1p(-source[i].alpha);
    }
    double front = double(float(source[begin].front));
    const double last = double(float(source[end - 1].back));
    if (front == last) {
      const float alpha = float(-std::expm1(-total));
      if (alpha > 0) {
        result.push_back({front, last, alpha});
      }
    }
    else {
      size_t cursor = begin;
      double completed = 0, published = 0;
      for (size_t i = begin; i < end; ++i) {
        const double back = double(float(source[i].back));
        if (back == front) {
          continue;
        }
        while (cursor < end && source[cursor].back <= back) {
          completed -= std::log1p(-source[cursor++].alpha);
        }
        double target = completed;
        if (back == last) {
          target = total;
        }
        else if (cursor < end) {
          const auto &s = source[cursor];
          target -= std::log1p(-s.alpha) *
                    std::clamp((back - s.front) / (s.back - s.front), 0.0, 1.0);
        }
        const float alpha = std::min(float(-std::expm1(-std::max(0.0, target - published))),
                                     std::nextafter(1.0f, 0.0f));
        if (alpha > 0) {
          result.push_back({front, back, alpha});
          published -= std::log1p(-double(alpha));
        }
        front = back;
      }
    }
    begin = end;
  }
  return result;
}

/* Best exact-mode FLOAT publication of one curve: projection, or plain
 * rounding when that is closer (as the exact writer chooses). */
static std::vector<IntervalSample> quantize_curve(const std::vector<IntervalSample> &source,
                                                  double &error)
{
  auto projected = project_volume_depths(source);
  error = interval_curve_error(source, projected);
  std::vector<IntervalSample> rounded;
  rounded.reserve(source.size());
  for (const auto &v : source) {
    rounded.push_back({double(float(v.front)),
                       double(float(v.back)),
                       double(float(v.alpha)),
                       v.object,
                       v.facing});
  }
  const double rounded_error = interval_curve_error(source, rounded);
  if (rounded_error < error) {
    error = rounded_error;
    return rounded;
  }
  return projected;
}

static size_t volume_count(const std::vector<IntervalSample> &curve)
{
  return std::count_if(curve.begin(), curve.end(), [](const auto &v) { return v.front < v.back; });
}

/* Compact volume pixel. Ledger per pixel (the exact writer's publication
 * allowance P): measured simplification + FLOAT error against the source
 * curve, plus surface merge FLOAT rounding, plus measured HALF rounding.
 * ID mode keeps one curve per object and sums the per-object errors
 * (product differences telescope). Never merges across objects. */
static FloatPixel prepare_volume_compact(const SurfaceImage &image,
                                         const std::vector<IntervalSample> &source,
                                         const double publication_scale,
                                         const size_t p)
{
  const auto plan = compact_plan(image, true);
  auto *stats = image.compact_statistics;
  const double ledger = plan.ledger * publication_scale;
  const double reserve = plan.half_reserve * publication_scale;
  const double max_alpha = plan.half ? .45 : -std::expm1(-2.0);
  std::map<int, std::vector<IntervalSample>> objects;
  if (image.ids) {
    for (const auto &v : source) {
      if (v.object < 0 || size_t(v.object) >= image.object_manifest.size()) {
        throw std::invalid_argument("Deep interval object outside manifest");
      }
      objects[v.object].push_back(v);
    }
    for (auto &entry : objects) {
      std::sort(entry.second.begin(), entry.second.end(), [](const auto &a, const auto &b) {
        if (a.front != b.front) {
          return a.front < b.front;
        }
        return a.back < b.back;
      });
    }
  }
  else if (!source.empty()) {
    objects[-1] = source;
  }
  if (source.size() > std::numeric_limits<unsigned int>::max()) {
    throw std::invalid_argument("Volume sample count exceeds UINT");
  }
  size_t total_volume = 0;
  for (const auto &entry : objects) {
    total_volume += volume_count(entry.second);
  }
  std::map<int, std::vector<IntervalSample>> quantized;
  std::map<int, double> errors;
  std::map<int, bool> simplified;
  for (const auto &entry : objects) {
    const size_t count = volume_count(entry.second);
    const double share = total_volume ? double(count) / total_volume : 0.0;
    std::vector<IntervalSample> curve = entry.second;
    bool changed = false;
    if (plan.volume_allowance > 0 && count > 1) {
      auto simple = simplify_volume_curve(entry.second, share * plan.volume_allowance, max_alpha);
      if (simple.skipped && stats) {
        stats->volume_skipped++;
      }
      changed = simple.curve.size() != entry.second.size();
      curve = std::move(simple.curve);
    }
    double error;
    auto published = quantize_curve(curve, error);
    if (changed) {
      error = interval_curve_error(entry.second, published);
    }
    /* Never keep more samples than the exact writer's own coalescing would,
     * when that result also fits this object's share of the ledger. */
    if (count > 1) {
      double exact_error;
      auto exact = quantize_curve(entry.second, exact_error);
      if (exact.size() > 64) {
        const auto reduced = reduce_interval_curve(
            exact,
            std::min(1e-2, share * error_budget(image.error).coalescing * publication_scale));
        if (reduced.size() < exact.size()) {
          auto projected = project_volume_depths(reduced);
          const double reduced_error = interval_curve_error(entry.second, projected);
          if (reduced_error <= share * (ledger - reserve)) {
            exact = std::move(projected);
            exact_error = reduced_error;
          }
        }
      }
      if (exact.size() < published.size() && exact_error <= share * (ledger - reserve)) {
        published = std::move(exact);
        error = exact_error;
        changed = false;
      }
    }
    quantized[entry.first] = std::move(published);
    errors[entry.first] = error;
    simplified[entry.first] = changed;
  }
  const auto sum = [&] {
    double total = 0;
    for (const auto &entry : errors) {
      total = std::nextafter(total + entry.second, INFINITY);
    }
    return total;
  };
  /* Undo simplification, largest error first, until the ledger leaves the
   * HALF reserve; counted as skipped curves. */
  while (sum() > ledger - reserve) {
    int worst = 0;
    double worst_error = -1;
    for (const auto &entry : errors) {
      if (simplified[entry.first] && entry.second > worst_error) {
        worst = entry.first;
        worst_error = entry.second;
      }
    }
    if (worst_error < 0) {
      break;
    }
    double error;
    quantized[worst] = quantize_curve(objects[worst], error);
    errors[worst] = error;
    simplified[worst] = false;
    if (stats) {
      stats->volume_skipped++;
    }
  }
  /* The exact writer's adjacent-interval coalescing, on what simplification
   * left: each object may spend its interval share of the remaining headroom
   * (before the HALF reserve), so compact never keeps more volume intervals
   * than that pass would. Errors stay measured against the source curve. */
  {
    const double remaining = ledger - reserve - sum();
    if (remaining > 0 && total_volume) {
      for (auto &entry : quantized) {
        auto &curve = entry.second;
        const size_t count = volume_count(curve);
        if (curve.size() <= 64 || !count) {
          continue;
        }
        const double share = double(volume_count(objects[entry.first])) / total_volume;
        const auto reduced = reduce_interval_curve(curve, std::min(1e-2, share * remaining));
        if (reduced.size() >= curve.size()) {
          continue;
        }
        auto projected = project_volume_depths(reduced);
        const double error = interval_curve_error(objects[entry.first], projected);
        if (error <= errors[entry.first] + share * remaining && projected.size() < curve.size()) {
          errors[entry.first] = error;
          curve = std::move(projected);
        }
      }
    }
  }
  double spent = sum();
  if (spent > ledger) {
    compact_failure(image, p, "FLOAT volume curve", spent, ledger);
  }
  if (stats) {
    stats->pixels++;
    stats->samples_in += source.size();
    size_t out = 0;
    for (const auto &entry : quantized) {
      out += volume_count(entry.second);
    }
    stats->volume_in += total_volume;
    stats->volume_out += out;
    stats->update(stats->max_quantization, spent);
  }
  if (image.error && image.z_tolerance) {
    std::vector<IntervalSample> merged;
    for (const auto &entry : quantized) {
      for (auto v : entry.second) {
        v.object = entry.first;
        merged.push_back(v);
      }
    }
    if (image.ids) {
      std::sort(merged.begin(), merged.end(), [&](const auto &a, const auto &b) {
        if (a.front != b.front) {
          return a.front < b.front;
        }
        if (a.back != b.back) {
          return a.back < b.back;
        }
        return image.object_manifest[a.object].first < image.object_manifest[b.object].first;
      });
    }
    /* Merged spans are hard surfaces (nonzero facing); volumes have none. */
    SurfaceMergeStatistics merge;
    merged = merge_surface_depths(
        merged, image.z_tolerance, std::max(0.0, ledger - spent - reserve), &merge);
    spent += merge.spent;
    if (stats) {
      stats->merge_groups += merge.groups;
      stats->merge_rejected += merge.rejected;
      stats->merge_removed += merge.removed;
      stats->update(stats->max_merge, merge.spent);
    }
    quantized.clear();
    for (auto v : merged) {
      if (v.facing && v.front < v.back) {
        v.back = v.front;
      }
      quantized[image.ids ? v.object : -1].push_back(v);
    }
  }
  if (plan.half) {
    bool done = false;
    for (int level = 0; level < 5 && !done; ++level) {
      std::map<int, std::vector<IntervalSample>> rounded;
      double error = 0;
      for (const auto &entry : quantized) {
        rounded[entry.first] = round_half_alpha(entry.second, level);
        error += interval_curve_error(entry.second, rounded[entry.first]);
      }
      if (spent + error <= ledger) {
        spent += error;
        quantized = std::move(rounded);
        done = true;
        if (stats) {
          stats->half_level[level]++;
          stats->update(stats->max_half, error);
        }
      }
      else if (level == 4) {
        compact_failure(image, p, "HALF alpha rounding", spent + error, ledger);
      }
    }
  }
  FloatPixel pixel;
  for (const auto &entry : quantized) {
    for (const auto &v : entry.second) {
      pixel.z.push_back(float(v.front));
      pixel.back.push_back(float(v.back));
      pixel.a.push_back(float(v.alpha));
      if (image.ids) {
        pixel.id.push_back(image.object_manifest[entry.first].first);
      }
    }
  }
  if (image.ids) {
    std::vector<size_t> order(pixel.z.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
      if (pixel.z[a] != pixel.z[b]) {
        return pixel.z[a] < pixel.z[b];
      }
      if (pixel.back[a] != pixel.back[b]) {
        return pixel.back[a] < pixel.back[b];
      }
      return pixel.id[a] < pixel.id[b];
    });
    FloatPixel sorted;
    for (const size_t i : order) {
      sorted.z.push_back(pixel.z[i]);
      sorted.back.push_back(pixel.back[i]);
      sorted.a.push_back(pixel.a[i]);
      sorted.id.push_back(pixel.id[i]);
    }
    pixel = std::move(sorted);
  }
  if (stats) {
    stats->samples_out += pixel.z.size();
    stats->update(stats->max_total, spent);
  }
  return pixel;
}

static std::vector<FloatPixel> prepare_volume(
    const SurfaceImage &image,
    const std::vector<std::vector<IntervalSample>> &source,
    const double publication_scale = 1,
    const size_t pixel_offset = 0)
{
  if (!image.pixels.empty() || image.reduction_error != 0) {
    throw std::invalid_argument(
        "Volume fixture writer requires empty surface pixels and no reduction");
  }
  /* Strict compact keeps the exact volume samples (no simplification). */
  if (image.compact && image.error) {
    std::vector<FloatPixel> output(source.size());
    for (size_t p = 0; p < source.size(); ++p) {
      output[p] = prepare_volume_compact(image, source[p], publication_scale, p + pixel_offset);
    }
    return output;
  }
  if (image.ids) {
    std::vector<FloatPixel> output(source.size());
    for (size_t p = 0; p < source.size(); ++p) {
      std::map<int, std::vector<IntervalSample>> objects;
      for (const auto &v : source[p]) {
        if (v.object < 0 || size_t(v.object) >= image.object_manifest.size()) {
          throw std::invalid_argument("Deep interval object outside manifest");
        }
        objects[v.object].push_back(v);
      }
      const auto budget = error_budget(image.error);
      const double allowance = budget.publication * publication_scale;
      std::map<int, std::vector<IntervalSample>> quantized;
      std::map<int, double> errors;
      size_t interval_count = 0;
      for (auto &entry : objects) {
        std::sort(entry.second.begin(), entry.second.end(), [](const auto &a, const auto &b) {
          if (a.front != b.front) {
            return a.front < b.front;
          }
          return a.back < b.back;
        });
        auto projected = project_volume_depths(entry.second);
        double error = interval_curve_error(entry.second, projected);
        std::vector<IntervalSample> rounded;
        rounded.reserve(entry.second.size());
        for (const auto &v : entry.second) {
          rounded.push_back({double(float(v.front)),
                             double(float(v.back)),
                             double(float(v.alpha)),
                             v.object,
                             v.facing});
        }
        const double rounded_error = interval_curve_error(entry.second, rounded);
        if (rounded_error < error) {
          error = rounded_error;
          projected = std::move(rounded);
        }
        interval_count += std::count_if(
            projected.begin(), projected.end(), [](const auto &v) { return v.front < v.back; });
        errors[entry.first] = error;
        quantized[entry.first] = std::move(projected);
      }
      auto check_sum = [&] {
        double sum = 0;
        for (const auto &entry : errors) {
          sum = std::nextafter(sum + entry.second, INFINITY);
        }
        if (sum > allowance) {
          std::vector<std::pair<int, double>> contributors(errors.begin(), errors.end());
          std::sort(contributors.begin(), contributors.end(), [](const auto &a, const auto &b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
          });
          const size_t width = size_t(image.data_window.max_x) - image.data_window.min_x + 1;
          std::ostringstream message;
          message << "FLOAT volume curve exceeds transmittance error budget at pixel "
                  << int64_t(image.data_window.min_x) + int64_t((p + pixel_offset) % width) << ','
                  << int64_t(image.data_window.min_y) + int64_t((p + pixel_offset) / width)
                  << ": sum=" << sum << " > " << allowance << ", objects=" << objects.size()
                  << ", top contributors=";
          for (size_t i = 0; i < std::min(size_t(5), contributors.size()); ++i) {
            const auto &entry = contributors[i];
            message << entry.first << ':' << image.object_manifest[entry.first].second << '='
                    << entry.second << ' ';
          }
          throw std::invalid_argument(message.str());
        }
        return sum;
      };
      const double remaining = std::max(0.0, allowance - check_sum());
      /* Product transmittance differences telescope: the sum of measured
       * object errors bounds the combined curve. Reserve actual FLOAT costs,
       * not an equal allowance per object. Surfaces cannot coalesce; distribute
       * remaining headroom by volume interval count. The extra coalescing
       * allocation permits proposals, not a larger final bound: every accepted
       * proposal fits its share of remaining publication headroom, and the
       * final measured sum must still fit the unchanged publication budget. */
      for (auto &entry : quantized) {
        auto &curve = entry.second;
        const size_t count = std::count_if(
            curve.begin(), curve.end(), [](const auto &v) { return v.front < v.back; });
        if (curve.size() > 64 && count) {
          const double share = double(count) / interval_count;
          const auto reduced = reduce_interval_curve(
              curve, share * (remaining + budget.coalescing * publication_scale));
          if (reduced.size() < curve.size()) {
            auto projected = project_volume_depths(reduced);
            const double error = interval_curve_error(objects.at(entry.first), projected);
            if (error <= errors.at(entry.first) + share * remaining) {
              errors[entry.first] = error;
              curve = std::move(projected);
            }
          }
        }
      }
      const double measured_error = check_sum();
      std::vector<IntervalSample> merged;
      if (image.error && image.z_tolerance) {
        for (const auto &entry : quantized) {
          for (auto v : entry.second) {
            v.object = entry.first;
            merged.push_back(v);
          }
        }
        std::sort(merged.begin(), merged.end(), [&](const auto &a, const auto &b) {
          if (a.front != b.front) {
            return a.front < b.front;
          }
          if (a.back != b.back) {
            return a.back < b.back;
          }
          return image.object_manifest[a.object].first < image.object_manifest[b.object].first;
        });
        merged = merge_surface_depths(
            merged, image.z_tolerance, std::max(0.0, allowance - measured_error));
        quantized.clear();
        for (const auto &v : merged) {
          quantized[v.object].push_back(v);
        }
      }
      auto &destination = output[p];
      for (const auto &entry : quantized) {
        for (const auto &v : entry.second) {
          destination.z.push_back(float(v.front));
          destination.back.push_back(float(v.back));
          destination.a.push_back(float(v.alpha));
          destination.id.push_back(image.object_manifest[entry.first].first);
        }
      }
      auto &pixel = output[p];
      std::vector<size_t> order(pixel.z.size());
      std::iota(order.begin(), order.end(), 0);
      std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (pixel.z[a] != pixel.z[b]) {
          return pixel.z[a] < pixel.z[b];
        }
        if (pixel.back[a] != pixel.back[b]) {
          return pixel.back[a] < pixel.back[b];
        }
        return pixel.id[a] < pixel.id[b];
      });
      FloatPixel sorted;
      for (const size_t i : order) {
        sorted.z.push_back(pixel.z[i]);
        sorted.back.push_back(pixel.back[i]);
        sorted.a.push_back(pixel.a[i]);
        sorted.id.push_back(pixel.id[i]);
      }
      pixel = std::move(sorted);
    }
    return output;
  }
  SurfaceImage metadata = image;
  metadata.pixels.resize(source.size());
  auto pixels = prepare(metadata);
  for (size_t p = 0; p < source.size(); ++p) {
    if (source[p].size() > std::numeric_limits<unsigned int>::max()) {
      throw std::invalid_argument("Volume sample count exceeds UINT");
    }
    /* Preserve cumulative extinction at FLOAT boundaries even when independent
     * rounding would pass this pixel's error allowance. Otherwise two nearby
     * device curves can drift in opposite directions during serialization. */
    auto quantized = project_volume_depths(source[p]);
    /* Reserve 1e-7 for cubic fitting, 5e-8 for sample reconstruction and
     * 4e-8 for FLOAT nonnegative density controls. For normal coefficients,
     * rounding changes tau by at most 2^-24 relatively; the corresponding
     * absolute exp(-tau) error is below 2.2e-8. The reserve also covers
     * subnormal contributions from the bounded number of cell records. */
    double error = interval_curve_error(source[p], quantized);
    const auto budget = error_budget(image.error);
    const double allowance = budget.publication * publication_scale;
    if (quantized.size() > 64) {
      /* Fewer small alpha contributions reduce consumer FLOAT accumulation
       * error as well as storage. Spend part of the existing export allowance;
       * the original source still checks EVERY boundary and interior extremum.
       * Do not merge steps/gaps or weaken the frame's 1e-6 curve budget. */
      const auto reduced = reduce_interval_curve(quantized, budget.coalescing * publication_scale);
      if (reduced.size() < quantized.size()) {
        auto projected = project_volume_depths(reduced);
        const double candidate_error = interval_curve_error(source[p], projected);
        if (candidate_error <= allowance) {
          quantized = std::move(projected);
          error = candidate_error;
        }
      }
    }
    if (error > allowance) {
      std::vector<IntervalSample> rounded;
      rounded.reserve(source[p].size());
      for (const auto &s : source[p]) {
        rounded.push_back({double(float(s.front)),
                           double(float(s.back)),
                           double(float(s.alpha)),
                           s.object,
                           s.facing});
      }
      const double rounded_error = interval_curve_error(source[p], rounded);
      if (rounded_error < error) {
        error = rounded_error;
        quantized = std::move(rounded);
      }
    }
    if (error > allowance) {
      const size_t width = size_t(image.data_window.max_x) - image.data_window.min_x + 1;
      std::ostringstream message;
      message << "FLOAT volume curve exceeds transmittance error budget at pixel "
              << int64_t(image.data_window.min_x) + int64_t(p % width) << ','
              << int64_t(image.data_window.min_y) + int64_t(p / width) << ": " << error << " > "
              << allowance;
      throw std::invalid_argument(message.str());
    }
    if (image.error && image.z_tolerance) {
      quantized = merge_surface_depths(
          quantized, image.z_tolerance, std::max(0.0, allowance - error));
    }
    pixels[p].z.reserve(quantized.size());
    pixels[p].back.reserve(quantized.size());
    pixels[p].a.reserve(quantized.size());
    for (const auto &s : quantized) {
      pixels[p].z.push_back(float(s.front));
      pixels[p].back.push_back(float(s.back));
      pixels[p].a.push_back(float(s.alpha));
    }
  }
  return pixels;
}

void write_volume_exr(const std::filesystem::path &path,
                      const SurfaceImage &image,
                      const std::vector<std::vector<IntervalSample>> &source)
{
  auto pixels = prepare_volume(image, source);
  auto header = make_header(image, true);
  header.insert("cycles:deepScope", Imf::StringAttribute("analytic_volume_reference"));
  AtomicOutput publication(path);
  std::ofstream output;
  output.exceptions(std::ios::badbit | std::ios::failbit);
  output.open(publication.temporary(), std::ios::binary | std::ios::trunc);
  {
    Imf::StdOFStream stream(output, path.string().c_str());
    serialize(stream, header, pixels);
  }
  output.flush();
  output.close();
  publication.publish();
}

void write_volume_exr_pixels(Imf::OStream &stream,
                             const SurfaceImage &image,
                             const VolumePixelProvider &pixel,
                             const RowCallback &begin_row,
                             const RowCallback &end_row)
{
  if (image.volume_export_workers <= 0) {
    throw std::invalid_argument("Deep export requires positive worker count");
  }
  auto header = make_header(image, true);
  header.insert("cycles:deepScope",
                Imf::StringAttribute(image.volume_shader_error ?
                                         "shader_evaluated_scalar_extinction" :
                                         "native_scalar_extinction"));
  const auto dw = header.dataWindow();
  const size_t width = size_t(int64_t(dw.max.x) - dw.min.x + 1);
  tbb::task_arena arena(image.volume_export_workers);
  tbb::task_group_context context;
  context.capture_fp_settings();
  {
    /* Rows are submitted synchronously. Zero workers keeps one OpenEXR line
     * buffer instead of the two allocated for one worker (capture budget). */
    Imf::DeepScanLineOutputFile file(stream, header, 0);
    for (int64_t y = dw.min.y; y <= dw.max.y; ++y) {
      if (begin_row) {
        begin_row(int(y));
      }
      std::vector<FloatPixel> pixels(width);
      std::atomic<size_t> row_samples{0};
      const auto prepare_pixel = [&](const size_t x) {
        const int file_x = int(int64_t(dw.min.x) + x);
        /* ID publication only reads settings/manifest. Borrow that immutable
         * frame metadata instead of copying every object name per pixel. */
        SurfaceImage metadata;
        if (!image.ids) {
          metadata = image;
          metadata.data_window = {file_x, int(y), file_x, int(y)};
        }
        std::vector<std::vector<IntervalSample>> source(1);
        source[0] = pixel(file_x, int(y));
        std::vector<FloatPixel> converted;
        {
          ExportTimer timer{image.export_statistics, ExportStatistics::Quantize};
          const size_t offset = size_t(y - dw.min.y) * width + x;
          converted = prepare_volume(
              image.ids ? image : metadata, source, 1, image.ids ? offset : 0);
        }
        /* Capture reserves DOUBLE fitting scratch separately. The scanline
         * retains only the final FLOAT arrays, including their capacities. */
        const size_t retained = std::max({converted[0].z.capacity(),
                                          converted[0].back.capacity(),
                                          converted[0].a.capacity(),
                                          converted[0].id.capacity()});
        size_t previous = row_samples.load(std::memory_order_relaxed);
        do {
          const size_t limit = image.volume_row_sample_limit ? image.volume_row_sample_limit :
                                                               SIZE_MAX;
          if (retained > limit - previous) {
            throw std::runtime_error("Deep volume scanline exceeds memory budget at row " +
                                     std::to_string(y) + "; increase deep-memory-mb");
          }
        } while (!row_samples.compare_exchange_weak(
            previous, previous + retained, std::memory_order_relaxed));
        pixels[x] = std::move(converted[0]);
      };
      if (image.volume_export_workers == 1) {
        for (size_t x = 0; x < width; ++x) {
          prepare_pixel(x);
        }
      }
      else {
        arena.execute([&] { tbb::parallel_for(size_t(0), width, prepare_pixel, context); });
      }
      std::vector<unsigned int> counts(width);
      std::vector<float *> z(width), back(width), a(width);
      for (size_t x = 0; x < width; ++x) {
        counts[x] = unsigned(pixels[x].z.size());
        z[x] = pixels[x].z.data();
        back[x] = pixels[x].back.data();
        a[x] = pixels[x].a.data();
      }
      const Imath::Box2i bounds({dw.min.x, int(y)}, {dw.max.x, int(y)});
      Imf::DeepFrameBuffer fb;
      fb.insertSampleCountSlice(Imf::Slice::Make(Imf::UINT, counts.data(), bounds));
      std::unique_ptr<CompactChannels> compact;
      if (compact_header(header)) {
        compact = std::make_unique<CompactChannels>(header);
        compact->prepare(pixels);
        const auto s = Imf::Slice::Make(
            Imf::FLOAT, z.data(), bounds, sizeof(float *), width * sizeof(float *));
        fb.insert("Z", Imf::DeepSlice(Imf::FLOAT, s.base, s.xStride, s.yStride, sizeof(float)));
        compact->insert(fb, bounds, a, back, width);
      }
      else {
        for (const auto &channel :
             {std::make_pair("Z", &z), std::make_pair("ZBack", &back), std::make_pair("A", &a)})
        {
          const auto s = Imf::Slice::Make(Imf::FLOAT,
                                          channel.second->data(),
                                          bounds,
                                          sizeof(float *),
                                          width * sizeof(float *));
          fb.insert(channel.first,
                    Imf::DeepSlice(Imf::FLOAT, s.base, s.xStride, s.yStride, sizeof(float)));
        }
      }
      std::vector<uint32_t *> ids;
      if (image.ids) {
        insert_ids(fb, pixels, bounds, ids);
      }
      file.setFrameBuffer(fb);
      {
        ExportTimer timer{image.export_statistics, ExportStatistics::Serialize};
        file.writePixels(1);
      }
      if (end_row) {
        end_row(int(y));
      }
    }
  }
}

void write_volume_exr_pixels(const std::filesystem::path &path,
                             const SurfaceImage &image,
                             const VolumePixelProvider &pixel,
                             const std::function<void()> &before_publish,
                             const RowCallback &begin_row,
                             const RowCallback &end_row)
{
  AtomicOutput publication(path);
  std::ofstream output;
  output.exceptions(std::ios::badbit | std::ios::failbit);
  output.open(publication.temporary(), std::ios::binary | std::ios::trunc);
  {
    Imf::StdOFStream stream(output, path.string().c_str());
    write_volume_exr_pixels(stream, image, pixel, begin_row, end_row);
  }
  output.flush();
  output.close();
  if (before_publish) {
    before_publish();
  }
  publication.publish();
}

void CompactStatistics::update(std::atomic<uint64_t> &slot, const double value)
{
  if (!(value > 0)) {
    return;
  }
  uint64_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  uint64_t previous = slot.load(std::memory_order_relaxed);
  while (previous < bits && !slot.compare_exchange_weak(previous, bits, std::memory_order_relaxed))
  {
  }
}

double CompactStatistics::value(const std::atomic<uint64_t> &slot)
{
  const uint64_t bits = slot.load();
  double value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

CompactPlan compact_plan(const SurfaceImage &image, const bool volume)
{
  CompactPlan plan;
  if (!image.compact) {
    return plan;
  }
  plan.enabled = true;
  const auto budget = error_budget(image.error);
  if (volume) {
    /* Volumes: the existing publication allowance (R/4 + F) is the ledger.
     * Simplification takes 0.1 (E - F): 1e-4 at E = 1e-3, 1e-5 at 1e-4. */
    plan.ledger = budget.publication;
    plan.volume_allowance = image.error ? std::min(0.1 * (double(image.error) - export_error),
                                                   plan.ledger / 2) :
                                          0.0;
    /* HALF takes the rest. Its per-pixel rounding is measured; pixels that
     * do not fit escalate through feedback and exact splitting (level 4,
     * every alpha <= .03, bounds each object curve by 2^-17). */
    const double headroom = plan.ledger - plan.volume_allowance - export_error;
    plan.half = image.error && headroom >= half_volume_minimum;
    plan.half_reserve = plan.half ? headroom : 0.0;
    plan.zback = true;
  }
  else {
    /* Surfaces: the header bound is the ledger. Half of what FLOAT export
     * leaves is reserved for HALF rounding when it covers the feedback bound. */
    plan.ledger = image.error ? budget.effective :
                                (image.reduction_error ? image.reduction_error : export_error);
    const double reserve = (plan.ledger - export_error) / 2;
    plan.half = reserve >= half_feedback_bound;
    plan.half_reserve = plan.half ? reserve : 0.0;
    /* Every compact surface sample is a point and keeps ZBack = Z: omitting it saves
     * about 1% after compression and some readers mishandle a missing ZBack. */
    plan.zback = true;
  }
  return plan;
}

std::string compact_summary(const CompactPlan &plan, const CompactStatistics &s)
{
  std::ostringstream out;
  out << std::setprecision(4) << "Deep compact: alpha=" << (plan.half ? "half" : "float")
      << " zback=" << (plan.zback ? "kept" : "omitted") << " ledger=" << plan.ledger
      << " half_allowance=" << plan.half_reserve << " volume_allowance=" << plan.volume_allowance
      << " pixels=" << s.pixels.load() << " samples=" << s.samples_in.load() << "->"
      << s.samples_out.load() << " merge_groups=" << s.merge_groups.load()
      << " merge_rejected=" << s.merge_rejected.load()
      << " merge_removed=" << s.merge_removed.load() << " volume_intervals=" << s.volume_in.load()
      << "->" << s.volume_out.load() << " volume_skipped=" << s.volume_skipped.load()
      << " half_levels=";
  for (int i = 0; i < 5; ++i) {
    out << (i ? "/" : "") << s.half_level[i].load();
  }
  out << " max_quantization=" << CompactStatistics::value(s.max_quantization)
      << " max_merge=" << CompactStatistics::value(s.max_merge)
      << " max_half=" << CompactStatistics::value(s.max_half)
      << " max_total=" << CompactStatistics::value(s.max_total);
  return out.str();
}

std::vector<IntervalSample> round_half_alpha(const std::vector<IntervalSample> &curve,
                                             const int level)
{
  static const double split_alpha[] = {1, 1, .45, .12, .03};
  if (level < 0 || level > 4) {
    throw std::invalid_argument("Invalid HALF rounding level");
  }
  std::vector<IntervalSample> pieces;
  pieces.reserve(curve.size());
  const double split = split_alpha[level];
  for (const auto &s : curve) {
    if (s.alpha <= split || s.alpha >= 1) {
      pieces.push_back(s);
      continue;
    }
    const double tau = -std::log1p(-s.alpha);
    const int count = int(std::ceil(tau / -std::log1p(-split)));
    if (s.front < s.back) {
      /* Constant extinction: any split reproduces the curve exactly. */
      double front = s.front;
      for (int k = 1; k <= count; ++k) {
        const double back = k == count ? s.back :
                                         double(float(s.front + (s.back - s.front) * k / count));
        if (back <= front) {
          continue;
        }
        pieces.push_back({front,
                          back,
                          -std::expm1(-tau * (back - front) / (s.back - s.front)),
                          s.object,
                          s.facing});
        front = back;
      }
    }
    else {
      for (int k = 0; k < count; ++k) {
        pieces.push_back({s.front, s.back, -std::expm1(-tau / count), s.object, s.facing});
      }
    }
  }
  /* Largest HALF below one keeps a volume interval finite. */
  const double below_one = double(float(Imath::half(0.99951171875f)));
  std::vector<IntervalSample> result;
  result.reserve(pieces.size());
  double exact = 1, published = 1;
  for (const auto &s : pieces) {
    exact *= 1 - s.alpha;
    double target = s.alpha;
    if (level > 0 && published > 0) {
      target = 1 - exact / published;
    }
    target = std::clamp(target, 0.0, 1.0);
    double alpha = double(float(Imath::half(float(target))));
    if (s.front < s.back) {
      alpha = std::min(alpha, below_one);
    }
    if (!(alpha > 0)) {
      continue;
    }
    published *= 1 - alpha;
    result.push_back({s.front, s.back, alpha, s.object, s.facing});
  }
  return result;
}

std::vector<SurfaceSample> reduce_surface(const std::vector<SurfaceSample> &source,
                                          const double tolerance)
{
  if (!std::isfinite(tolerance) || tolerance < 0 || tolerance > 1e-2) {
    throw std::invalid_argument("Deep reduction tolerance must be 0..0.01");
  }
  if (tolerance == 0) {
    return source;
  }
  std::vector<SurfaceSample> result;
  result.reserve(source.size());
  double reference = 1, emitted = 1;
  int object = -1, facing = 0;
  bool pending = false;
  for (size_t i = 0; i < source.size(); ++i) {
    if (!pending) {
      object = source[i].object;
      facing = source[i].facing;
      pending = true;
    }
    else if (object != source[i].object || facing != source[i].facing) {
      object = -1;
      facing = 0;
    }
    reference *= 1 - source[i].alpha;
    /* Delay small steps, retaining original depths and exact final opacity.
     * This bound is global, not a per-merge allowance that can accumulate. */
    if (emitted - reference > tolerance || i + 1 == source.size()) {
      if (emitted > reference) {
        result.push_back({source[i].depth, 1 - reference / emitted, object, facing});
      }
      emitted = reference;
      pending = false;
    }
  }
  return result;
}

void write_deep_exr_rows(Imf::OStream &stream,
                         const SurfaceImage &image,
                         const RowProvider &row,
                         const RowCallback &begin_row,
                         const RowCallback &end_row)
{
  if (!std::isfinite(image.reduction_error) || image.reduction_error < 0 ||
      image.reduction_error > 1e-2 ||
      (image.reduction_error > 0 && image.reduction_error <= export_error))
  {
    throw std::invalid_argument(
        "Deep reduction error must be zero or greater than 1e-6, up to 0.01");
  }
  const auto header = make_header(image);
  const auto plan = compact_plan(image, false);
  const auto dw = header.dataWindow();
  const size_t width = size_t(int64_t(dw.max.x) - dw.min.x + 1);
  {
    Imf::DeepScanLineOutputFile file(stream, header, 1);
    for (int64_t y = dw.min.y; y <= dw.max.y; ++y) {
      if (begin_row) {
        begin_row(int(y));
      }
      SurfaceImage scanline;
      scanline.display_window = image.display_window;
      scanline.pixel_aspect = image.pixel_aspect;
      scanline.view = image.view;
      scanline.compression = image.compression;
      scanline.ids = image.ids;
      scanline.object_manifest = image.object_manifest;
      scanline.holdout_manifest = image.holdout_manifest;
      scanline.data_window = {dw.min.x, int(y), dw.max.x, int(y)};
      scanline.pixels = row(int(y));
      auto pixels = prepare(scanline);
      const size_t row_offset = size_t(y - dw.min.y) * width;
      if (image.reduction_error > 0 && !image.ids) {
        for (size_t x = 0; x < width; ++x) {
          /* Compact HALF leaves reduction a quarter of what FLOAT export leaves. */
          const double tolerance = plan.half ? (image.reduction_error - export_error) / 4 :
                                               image.reduction_error - export_error;
          const auto reduced = reduce_surface(scanline.pixels[x], tolerance);
          pixels[x].z.clear();
          pixels[x].a.clear();
          for (const auto &sample : reduced) {
            pixels[x].z.push_back(float(sample.depth));
            pixels[x].a.push_back(float(sample.alpha));
          }
          const double error = check_quantization(
              scanline.pixels[x], pixels[x], image.reduction_error);
          if (plan.enabled) {
            compact_surface_pixel(image, plan, pixels[x], reduced, error, row_offset + x);
          }
          else {
            merge_pixel(image, pixels[x], reduced, image.reduction_error - error);
          }
        }
      }
      if (!image.reduction_error || image.ids) {
        for (size_t x = 0; x < width; ++x) {
          const double error = check_quantization(scanline.pixels[x], pixels[x]);
          if (plan.enabled) {
            compact_surface_pixel(
                image, plan, pixels[x], scanline.pixels[x], error, row_offset + x);
          }
          else {
            merge_pixel(image, pixels[x], scanline.pixels[x], export_error - error);
          }
        }
      }
      std::vector<unsigned int> counts(width);
      std::vector<float *> z(width), a(width), back(width);
      for (size_t x = 0; x < width; ++x) {
        counts[x] = unsigned(pixels[x].z.size());
        z[x] = pixels[x].z.data();
        a[x] = pixels[x].a.data();
        back[x] = pixels[x].back.empty() ? z[x] : pixels[x].back.data();
      }
      const Imath::Box2i bounds({dw.min.x, int(y)}, {dw.max.x, int(y)});
      Imf::DeepFrameBuffer fb;
      fb.insertSampleCountSlice(Imf::Slice::Make(Imf::UINT, counts.data(), bounds));
      const auto zs = Imf::Slice::Make(
          Imf::FLOAT, z.data(), bounds, sizeof(float *), width * sizeof(float *));
      std::unique_ptr<CompactChannels> compact;
      if (plan.enabled) {
        compact = std::make_unique<CompactChannels>(header);
        compact->prepare(pixels);
        fb.insert("Z", Imf::DeepSlice(Imf::FLOAT, zs.base, zs.xStride, zs.yStride, sizeof(float)));
        compact->insert(fb, bounds, a, back, width);
      }
      else {
        const auto as = Imf::Slice::Make(
            Imf::FLOAT, a.data(), bounds, sizeof(float *), width * sizeof(float *));
        fb.insert("Z", Imf::DeepSlice(Imf::FLOAT, zs.base, zs.xStride, zs.yStride, sizeof(float)));
        const auto bs = Imf::Slice::Make(
            Imf::FLOAT, back.data(), bounds, sizeof(float *), width * sizeof(float *));
        fb.insert("ZBack",
                  Imf::DeepSlice(Imf::FLOAT, bs.base, bs.xStride, bs.yStride, sizeof(float)));
        fb.insert("A", Imf::DeepSlice(Imf::FLOAT, as.base, as.xStride, as.yStride, sizeof(float)));
      }
      std::vector<uint32_t *> ids;
      if (image.ids) {
        insert_ids(fb, pixels, bounds, ids);
      }
      file.setFrameBuffer(fb);
      {
        ExportTimer timer{image.export_statistics, ExportStatistics::Serialize};
        file.writePixels(1);
      }
      if (end_row) {
        end_row(int(y));
      }
    }
  }
}

void write_deep_exr_rows(const std::filesystem::path &path,
                         const SurfaceImage &image,
                         const RowProvider &row,
                         const std::function<void()> &before_publish,
                         const RowCallback &begin_row,
                         const RowCallback &end_row)
{
  AtomicOutput publication(path);
  std::ofstream output;
  output.exceptions(std::ios::badbit | std::ios::failbit);
  output.open(publication.temporary(), std::ios::binary | std::ios::trunc);
  {
    Imf::StdOFStream stream(output, path.string().c_str());
    write_deep_exr_rows(stream, image, row, begin_row, end_row);
  }
  output.flush();
  output.close();
  if (before_publish) {
    before_publish();
  }
  publication.publish();
}

}  // namespace deep

CCL_NAMESPACE_END
