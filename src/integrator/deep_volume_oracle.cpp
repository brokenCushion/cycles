/* SPDX-FileCopyrightText: 2026 Cycles Deep contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "integrator/deep_volume_oracle.h"

#include "device/cpu/kernel.h"
#include "kernel/deep/camera_depth.h"
#include "kernel/device/cpu/globals.h"
#include "kernel/integrator/state.h"
#include "kernel/types.h"
#include "util/transform.h"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <string>
#include <vector>

CCL_NAMESPACE_BEGIN

/* Select actual accepted CPU camera rays. One file per ray avoids a global lock. */
void write_deep_volume_oracle(const CPUKernels &kernels,
                              const ThreadKernelGlobalsCPU *kernel_globals,
                              const IntegratorStateCPU *state,
                              const KernelWorkTile &work_tile,
                              const KernelDeepEvent *events,
                              const KernelDeepDensity *density,
                              const unsigned int event_count)
{
  const char *oracle_dir = std::getenv("CYCLES_DEEP_VOLUME_ORACLE_DIR");
  const char *oracle_pixels = std::getenv("CYCLES_DEEP_VOLUME_ORACLE_PIXELS");
  if (!oracle_dir || !oracle_pixels) {
    return;
  }
  const std::string pixel = ";" + std::to_string(work_tile.x) + "," + std::to_string(work_tile.y) +
                            ";";
  if (std::string(oracle_pixels).find(pixel) == std::string::npos) {
    return;
  }
  const int object = int(deep_event_object(events[0]));
  double front = density[0].front, back = density[0].back;
  for (unsigned i = 0; i < event_count; ++i) {
    if (int(deep_event_object(events[i])) != object) {
      throw std::runtime_error("CPU shader oracle requires a single volume object");
    }
    front = std::min(front, density[i].front);
    back = std::max(back, density[i].back);
  }
  const char *step_text = std::getenv("CYCLES_DEEP_VOLUME_ORACLE_STEP");
  const double step = step_text ? std::stod(step_text) : 0;
  /* Camera depth row at this ray's shutter time, as the kernel oracle uses. */
  const float4 z = deep_camera_depth_row(kernel_globals->data.cam,
                                         kernel_globals->camera_motion.data,
                                         state->ray.time,
                                         state->ray.P,
                                         state->ray.D);
  const auto direction = state->ray.D;
  const double dz = double(z.x) * direction.x + double(z.y) * direction.y +
                    double(z.z) * direction.z;
  const double requested = std::ceil((back - front) * double(len(direction)) / (step * dz));
  if (!(step > 0 && requested > 0 && requested <= INT_MAX)) {
    throw std::runtime_error("Invalid independent CPU shader oracle step");
  }
  const int steps = int(requested);
  std::vector<double> sigma(steps);
  if (!kernels.deep_volume_oracle(kernel_globals, state, object, front, back, steps, sigma.data()))
  {
    throw std::runtime_error("Independent CPU shader oracle evaluation failed");
  }
  const std::string filename = std::string(oracle_dir) + "/" + std::to_string(work_tile.x) + "-" +
                               std::to_string(work_tile.y) + "-" +
                               std::to_string(state->path.sample) + ".csv";
  std::ofstream out(filename);
  out.exceptions(std::ios::badbit | std::ios::failbit);
  out << std::setprecision(17) << "front,back,sigma_per_z\n";
  for (int i = 0; i < steps; ++i) {
    out << front + (back - front) * i / steps << ',' << front + (back - front) * (i + 1) / steps
        << ',' << sigma[i] << '\n';
  }
  /* Accepted ray identity for independent time-aware geometry oracles:
   * shutter time in [0,1], world origin/direction and the depth row used. */
  std::ofstream ray(std::string(oracle_dir) + "/" + std::to_string(work_tile.x) + "-" +
                    std::to_string(work_tile.y) + "-" + std::to_string(state->path.sample) +
                    ".ray");
  ray.exceptions(std::ios::badbit | std::ios::failbit);
  ray << std::setprecision(17) << "{\"time\": " << state->ray.time << ", \"P\": ["
      << state->ray.P.x << ", " << state->ray.P.y << ", " << state->ray.P.z << "], \"D\": ["
      << direction.x << ", " << direction.y << ", " << direction.z << "], \"depth_row\": [" << z.x
      << ", " << z.y << ", " << z.z << ", " << z.w << "], \"front\": " << front
      << ", \"back\": " << back << "}\n";
}
CCL_NAMESPACE_END
