"""Overlay the current Cycles tree and its native Blender deep adapter.

Run only after the clean baseline build/render completes. The pinned Blender
checkout must be clean; this script refuses to overwrite local modifications.
Generated source stays in builds/, while this reproducible adapter is tracked.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
BASE = '749518deb2f0735a22361a07488b35f7ea5c2fdf'
parser = argparse.ArgumentParser()
parser.add_argument('--source', type=Path, default=ROOT/'builds/blender/source')
parser.add_argument('--check', action='store_true', help='Validate the overlay without writing files')
args = parser.parse_args()
source = args.source.resolve()

def git(*args):
    return subprocess.check_output(['git', '-C', str(source), *args], text=True).strip()

if git('rev-parse', 'HEAD') != BASE:
    raise RuntimeError('Blender source must be at the qualified baseline revision')
if git('status', '--porcelain', '--untracked-files=normal'):
    raise RuntimeError('Blender source has local changes; preserve/reconcile them before overlay')
target = source/'intern/cycles'
prepared = {}

def read_text(relative):
    return (prepared[relative].decode() if relative in prepared
            else (target/relative).read_text())

def stage_text(relative, text):
    prepared[relative] = text.encode()

def edit(relative, old, new, count=1):
    contents = read_text(relative)
    if contents.count(old) != count:
        raise RuntimeError(f'Unexpected adapter anchor count: {relative}: {old!r}')
    stage_text(relative, contents.replace(old, new, count))

files = subprocess.check_output(['git', '-C', str(ROOT), 'ls-files', '--cached',
    '--others', '--exclude-standard', '--', 'src'], text=True).splitlines()
manifest = {'blender_revision': BASE, 'files': {}}
for name in files:
    path = ROOT/name
    # git ls-files includes tracked files deleted in the current worktree.
    # Skip them rather than trying to read a file that is no longer present.
    if not path.is_file():
        continue
    relative = path.relative_to(ROOT/'src')
    if relative.parts[0] == 'blender':
        raise RuntimeError('Unexpected Blender host code in standalone overlay')
    # Blender owns dependency discovery; the standalone version searches system libraries.
    if relative.as_posix() == 'cmake/external_libs.cmake':
        continue
    # Stage all edits before touching the checkout, including adapter anchors.
    prepared[relative.as_posix()] = path.read_bytes().replace(b'\r\n', b'\n')

# Match the Blender host option name (standalone prefixes it with CYCLES).
edit('CMakeLists.txt', 'if(WITH_CYCLES_PUGIXML OR OPENIMAGEIO_PUGIXML_FOUND)',
     'if(WITH_PUGIXML OR OPENIMAGEIO_PUGIXML_FOUND)')
edit('CMakeLists.txt', '# Subdirectories\n', '''# Experimental deep capture is shared with the standalone renderer.
option(WITH_CYCLES_DEEP "Enable deep image output" ON)
option(WITH_CYCLES_DEEP_VALIDATION "Build internal deep validation hooks" OFF)
if(WITH_CYCLES_DEEP)
  add_compile_definitions(WITH_CYCLES_DEEP)
  if(WITH_CYCLES_DEEP_VALIDATION)
    add_compile_definitions(WITH_CYCLES_DEEP_VALIDATION)
  endif()
  add_subdirectory(deep)
endif()

# Subdirectories
''')
edit('blender/CMakeLists.txt', 'set(ADDON_FILES\n', '''if(WITH_CYCLES_DEEP)
  list(APPEND LIB PRIVATE cycles_deep_exr)
endif()

set(ADDON_FILES
''')
edit('blender/addon/properties.py', 'class CyclesRenderSettings(bpy.types.PropertyGroup):\n', '''class CyclesRenderSettings(bpy.types.PropertyGroup):
    use_deep_output: BoolProperty(
        name="Experimental Deep Visibility", default=False,
        description="Write scalar camera visibility Z/ZBack/A alongside beauty",
    )
    deep_output_path: StringProperty(
        name="Path Override", subtype='FILE_PATH', default="",
        options={'ANIMATABLE', 'OUTPUT_PATH', 'PATH_SUPPORTS_BLEND_RELATIVE'},
        description="Blank uses the beauty output path; use {view_layer} in this override for separate deep layers; Blender frame numbering applies",
    )
    deep_spill_path: StringProperty(
        name="Spill Directory", subtype='DIR_PATH', default="",
        options={'PATH_SUPPORTS_BLEND_RELATIVE'},
        description="Folder for temporary deep capture files, deleted when closed; blank uses the system temporary folder. Large volume renders need a drive with room",
    )
    deep_spill_max_mb: IntProperty(
        name="Spill Quota MiB", default=0, min=0,
        description="Limit live temporary deep spill storage; 0 imposes no quota",
    )
    deep_spill_compression: IntProperty(
        name="Spill Compression Level", default=1, min=0, max=22,
        description="zstd level for temporary deep spill files; 0 stores raw records",
    )
    deep_ingest_threads: IntProperty(
        name="GPU Ingest Threads", default=-1, min=-1, max=256,
        description="Host workers for GPU deep ingest; -1 is automatic, 0 is synchronous, and the worker count is capped at 64",
    )
    deep_ingest_chunk_bytes: IntProperty(
        name="GPU Ingest Chunk Bytes", default=0, min=0, max=67108864,
        description="Chunk size for GPU deep ingest; 0 uses an automatic size",
    )
    deep_size: EnumProperty(name="Deep Size", default='EXACT',
        items=(('EXACT', "Exact", "Write every reconstructed sample with FLOAT channels"),
               ('COMPACT', "Compact", "Smaller files within the same transmittance error: same-object surface "
                "groups become point samples (layers that follow the scene use a surface depth tolerance of at "
                "least 0.001), volume curves are simplified and alpha is HALF when the error budget allows")),
        description="Exact keeps every sample; Compact makes much smaller deep files within the same error bound")
    deep_write_diagnostics: BoolProperty(
        name="Write Samples CSV", default=False,
        description="Write accepted camera samples for validation; can produce very large files",
    )
    deep_max_events: IntProperty(name="Deep Events Per Sample", default=16, min=1, max=8192,
        description="Surface/homogeneous limit: 64; native grids use at least 4096, up to 8192")
    use_deep_volume: BoolProperty(
        name="Deep Volume Visibility", default=False,
        description="Capture scalar absorption through supported volume density grids",
    )
    use_deep_volume_shader_eval: BoolProperty(name="Deep Volume Shader Evaluation", default=False,
        description="Opt in to adaptive extinction evaluation; OSL volumes use it automatically")
    deep_volume_step: FloatProperty(name="Deep Volume Step", default=0, min=0,
        description="World-unit step cap; 0 derives from grid voxels, nongrid volumes require an explicit step")
    deep_z_tolerance: FloatProperty(name="Deep Surface Depth Tolerance", default=1e-4, min=0, precision=5,
        description="Relative same-object surface depth span; 0 disables; strict forces 0")
    deep_error: FloatProperty(name="Deep Transmittance Error", default=1e-3, min=0, max=1e-2, precision=4,
        description="0 selects strict; nonzero must exceed the 1e-6 FLOAT precision floor")
    deep_memory_mb: IntProperty(name="Deep Working Memory MiB", default=512, min=1, max=2147483647)
    use_deep_ids: BoolProperty(name="Deep Object IDs", default=False,
        description="Write a per-sample UINT object ID and name manifest")
    deep_samples: IntProperty(name="Deep Samples", default=0, min=0, max=4096,
        description="First N accepted camera samples; 0 uses all beauty samples")
''')
edit('blender/addon/properties.py', 'class CyclesRenderLayerSettings(bpy.types.PropertyGroup):\n', '''class CyclesRenderLayerSettings(bpy.types.PropertyGroup):
    deep_volume_mode: EnumProperty(name="Volume", default='SCENE',
        items=(('SCENE', "Scene", "Use scene Deep Volume"),
               ('ON', "On", "Enable Deep Volume for this layer"),
               ('OFF', "Off", "Disable Deep Volume for this layer")))
    deep_z_tolerance_mode: EnumProperty(name="Surface Depth Tolerance", default='SCENE',
        items=(('SCENE', "Scene", "Use scene surface depth tolerance"),
               ('CUSTOM', "Custom", "Use this layer's surface depth tolerance")))
    deep_z_tolerance: FloatProperty(name="Layer Surface Depth Tolerance", default=1e-4,
        min=0, precision=5, description="Relative same-object surface depth span; 0 disables; strict forces 0")
    deep_max_events_mode: EnumProperty(name="Events Per Sample", default='SCENE',
        items=(('SCENE', "Scene", "Use scene event limit"),
               ('CUSTOM', "Custom", "Use this layer's event limit")))
    deep_max_events: IntProperty(name="Layer Events Per Sample", default=16, min=1, max=8192)
    use_pass_deep_color: BoolProperty(
        name="Deep Color", default=False,
        description="Not implemented yet",
    )
    use_pass_deep: BoolProperty(
        name="Deep Alpha", default=False,
        description="Write deep alpha (Z/ZBack/A). Background renders are the qualified path; interactive F12 is experimental.",
    )
''')
edit('blender/addon/version_update.py', '@persistent\ndef do_versions(self):', '''@persistent
def migrate_deep(_):
    for scene in bpy.data.scenes:
        cscene = scene.cycles
        if not cscene.use_deep_output:
            continue
        layers = [layer for layer in scene.view_layers if layer.use]
        if len(layers) == 1 and not layers[0].cycles.is_property_set("use_pass_deep"):
            layers[0].cycles.use_pass_deep = True
        # Consume the legacy switch once; an explicit new checkbox always wins.
        cscene.use_deep_output = False


@persistent
def do_versions(self):''')
edit('blender/addon/__init__.py',
     '    bpy.app.handlers.version_update.append(version_update.do_versions)',
     '    bpy.app.handlers.version_update.append(version_update.do_versions)\n'
     '    bpy.app.handlers.load_post.append(version_update.migrate_deep)')
edit('blender/addon/__init__.py',
     '    bpy.app.handlers.version_update.remove(version_update.do_versions)',
     '    bpy.app.handlers.load_post.remove(version_update.migrate_deep)\n'
     '    bpy.app.handlers.version_update.remove(version_update.do_versions)')
edit('blender/addon/ui.py', 'class CYCLES_RENDER_PT_passes_aov', """class CYCLES_RENDER_PT_passes_deep(CyclesButtonsPanel, Panel):
    bl_label = "Deep"
    bl_context = "view_layer"
    bl_parent_id = "CYCLES_RENDER_PT_passes"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        cscene = context.scene.cycles
        clayer = context.view_layer.cycles
        row = layout.row()
        row.enabled = False
        row.prop(clayer, "use_pass_deep_color")
        layout.prop(clayer, "use_pass_deep")
        row = layout.row()
        row.active = clayer.use_pass_deep and cscene.deep_error != 0
        row.prop(cscene, "use_deep_ids", text="Deep ID")
        if cscene.deep_error == 0:
            row.label(text="IDs need a non-zero transmittance error")
        layout.separator()
        col = layout.column()
        col.active = clayer.use_pass_deep
        col.prop(clayer, "deep_volume_mode")
        if clayer.deep_volume_mode != 'SCENE':
            col.label(text="Effective Volume: " + ("On" if clayer.deep_volume_mode == 'ON' else "Off"))
        col.prop(clayer, "deep_z_tolerance_mode")
        if clayer.deep_z_tolerance_mode == 'CUSTOM':
            col.prop(clayer, "deep_z_tolerance")
            if cscene.deep_error == 0:
                col.label(text="Effective Surface Depth Tolerance: 0 (Strict)")
        col.prop(clayer, "deep_max_events_mode")
        if clayer.deep_max_events_mode == 'CUSTOM':
            col.prop(clayer, "deep_max_events")
        volume = cscene.use_deep_volume if clayer.deep_volume_mode == 'SCENE' else clayer.deep_volume_mode == 'ON'
        for prop in ("use_deep_volume", "use_deep_volume_shader_eval",
                     "deep_volume_step",
                     "deep_error", "deep_z_tolerance", "deep_samples", "deep_max_events", "deep_memory_mb"):
            row = col.row()
            row.active = volume or prop not in {'use_deep_volume_shader_eval', 'deep_volume_step'}
            row.prop(cscene, prop)


class CYCLES_RENDER_PT_output_deep(CyclesButtonsPanel, Panel):
    bl_label = "Deep"
    bl_context = "output"
    bl_parent_id = "RENDER_PT_output"

    @classmethod
    def poll(cls, context):
        return CyclesButtonsPanel.poll(context) and context.view_layer.cycles.use_pass_deep

    def draw(self, context):
        self.layout.use_property_split = True
        self.layout.use_property_decorate = False
        self.layout.prop(context.scene.cycles, "deep_output_path")
        settings = context.scene.cycles
        for prop in ("deep_spill_path", "deep_spill_max_mb", "deep_spill_compression",
                     "deep_ingest_threads", "deep_ingest_chunk_bytes"):
            self.layout.prop(settings, prop)
        self.layout.prop(context.scene.cycles, "deep_size")
        if (sum(layer.cycles.use_pass_deep for layer in context.scene.view_layers) > 1 and
                "{view_layer}" not in context.scene.cycles.deep_output_path):
            self.layout.label(text="Add {view_layer} to avoid deep path collisions", icon='ERROR')


class CYCLES_RENDER_PT_passes_aov""")
edit('blender/addon/ui.py', '    CYCLES_RENDER_PT_passes_crypto,',
     '    CYCLES_RENDER_PT_passes_crypto,\n    CYCLES_RENDER_PT_passes_deep,\n'
     '    CYCLES_RENDER_PT_output_deep,')
edit('blender/sync.cpp', '#include "BKE_appdir.hh"\n',
     '#include "BKE_appdir.hh"\n#include "BKE_global.hh"\n')
# Only render() supplies a layer. Creation, viewport and bake callers keep deep off.
edit('blender/sync.h', '                                          float pixelsize);',
     '                                          float pixelsize,\n'
     '                                          blender::ViewLayer *b_view_layer = nullptr);')
edit('blender/sync.cpp', '                                              float pixelsize)\n',
     '                                              float pixelsize,\n'
     '                                              blender::ViewLayer *b_view_layer)\n')
edit('blender/sync.cpp', '  return params;\n}\n\nDenoiseParams BlenderSync::get_denoise_params', '''#ifdef WITH_CYCLES_DEEP
  if (b_view_layer && background &&
      !(b_engine.flag & blender::RE_ENGINE_PREVIEW)) {
    blender::PointerRNA layer_ptr = RNA_pointer_create_id_subdata(
        b_scene.id, blender::RNA_ViewLayer, b_view_layer);
    blender::PointerRNA clayer = RNA_pointer_get(&layer_ptr, "cycles");
    params.deep.enabled = get_boolean(clayer, "use_pass_deep");
  }
  if (params.deep.enabled) {
    params.deep.transparent = true;
    params.deep.volume = get_boolean(cscene, "use_deep_volume");
    params.deep.request_volume_shader_evaluation(get_boolean(cscene, "use_deep_volume_shader_eval"));
    params.deep.volume_step = get_float(cscene, "deep_volume_step");
    params.deep.error = get_float(cscene, "deep_error");
    params.deep.z_tolerance = get_float(cscene, "deep_z_tolerance");
    blender::PointerRNA layer_ptr = RNA_pointer_create_id_subdata(
        b_scene.id, blender::RNA_ViewLayer, b_view_layer);
    blender::PointerRNA clayer = RNA_pointer_get(&layer_ptr, "cycles");
    const int volume_mode = get_enum(clayer, "deep_volume_mode");
    if (volume_mode != 0)
      params.deep.volume = volume_mode == 1;
    if (!params.deep.volume) {
      params.deep.request_volume_shader_evaluation(false);
      params.deep.volume_step = 0;
    }
    params.deep.compact = get_enum(cscene, "deep_size") == 1;
    if (get_enum(clayer, "deep_z_tolerance_mode") == 1)
      params.deep.z_tolerance = get_float(clayer, "deep_z_tolerance");
    else if (params.deep.compact)
      /* Compact: layers following the scene merge at 1e-3 or more; Custom wins. */
      params.deep.z_tolerance = std::max(params.deep.z_tolerance, 1e-3f);
    params.deep.samples = get_int(cscene, "deep_samples");
    params.deep.ids = get_boolean(cscene, "use_deep_ids");
    params.deep.max_events = get_int(cscene, "deep_max_events");
    if (get_enum(clayer, "deep_max_events_mode") == 1)
      params.deep.max_events = get_int(clayer, "deep_max_events");
    params.deep.memory_bytes = size_t(get_int(cscene, "deep_memory_mb")) * 1024 * 1024;
    params.deep.spill_dir = blender_absolute_path(
        *blender::G.main, &b_scene.id, get_string(cscene, "deep_spill_path"));
    params.deep.spill_limit_bytes = uint64_t(get_int(cscene, "deep_spill_max_mb")) * 1024 * 1024;
    params.deep.spill_compression_level = get_int(cscene, "deep_spill_compression");
    params.deep.ingest_threads = get_int(cscene, "deep_ingest_threads");
    params.deep.ingest_chunk_bytes = size_t(get_int(cscene, "deep_ingest_chunk_bytes"));
    /* Deep publication covers a complete frame. Native automatic tiling is not
     * part of that contract yet; capture storage itself can spill to disk. */
    params.use_auto_tile = false;
  }
#endif
  return params;
}

DenoiseParams BlenderSync::get_denoise_params''')
edit('blender/output_driver.h', '  bool read_render_tile(const Tile &tile) override;\n', '''  bool read_render_tile(const Tile &tile) override;
#ifdef WITH_CYCLES_DEEP
  void set_deep_output(const string &path, const int frame, const bool diagnostics)
  {
    deep_path_ = path;
    deep_frame_ = frame;
    deep_diagnostics_ = diagnostics;
  }
  bool supports_deep_output() const override { return !deep_path_.empty(); }
  string deep_diagnostics_path() const override
  { return deep_diagnostics_ ? deep_path_ + ".hits.csv" : string(); }
  void write_deep_render_tile(const DeepTile &tile) override;
 private:
  string deep_path_;
  int deep_frame_ = 1;
  bool deep_diagnostics_ = false;
#endif
''')
edit('blender/output_driver.cpp', '#include "blender/output_driver.h"\n', '''#include "blender/output_driver.h"
#ifdef WITH_CYCLES_DEEP
#  include "deep/exr_writer.h"
#  include "deep/atomic_file_publish.h"
#  include <algorithm>
#  include <fstream>
#  include <iomanip>
#  include <limits>
#endif
''')
edit('blender/output_driver.cpp', 'CCL_NAMESPACE_END', '''#ifdef WITH_CYCLES_DEEP
CCL_NAMESPACE_END
#  include "util/log.h" /* Compact summary; kept inside the deep output block. */
CCL_NAMESPACE_BEGIN
void BlenderOutputDriver::write_deep_render_tile(const DeepTile &tile)
{
  if (deep_path_.empty()) {
    throw std::runtime_error("Blender deep adapter requires an output path");
  }
  deep::SurfaceImage image;
  image.display_window = {0, 0, tile.width - 1, tile.height - 1};
  image.data_window = image.display_window;
  image.frame = deep_frame_;
  image.view = tile.view.empty() ? "default" : tile.view;
  image.compression = deep::DeepCompression::Zips;
  image.volume_row_sample_limit = tile.volume_row_sample_limit();
  image.volume_export_workers = tile.volume_export_workers();
  image.export_statistics = tile.export_statistics();
  image.error = tile.error();
  image.volume_shader_error = tile.volume_shader_error();
  image.volume_shader_adaptive = tile.volume_shader_adaptive();
  image.volume_step_min = tile.volume_step_min();
  image.volume_step_max = tile.volume_step_max();
  image.z_tolerance = tile.z_tolerance();
  image.deep_samples = tile.sample_limit();
  image.object_manifest = tile.object_manifest();
  image.holdout_manifest = tile.holdout_manifest();
  image.ids = tile.ids();
  image.compact = tile.compact();
  deep::CompactStatistics compact_statistics;
  if (image.compact)
    image.compact_statistics = &compact_statistics;
  const auto check_cancel = [&] {
    if (tile.cancelled())
      throw std::runtime_error("Blender deep export cancelled; final file preserved");
  };
  const auto publish = [&](const string &path) {
  if (tile.volume) {
    /* Accepted per-camera intervals on a small grid, before pixel mixture
     * reconstruction/reduction. This is diagnostic evidence, not a completed
     * frame marker; the EXR is published independently below. */
    std::unique_ptr<deep::AtomicOutput> diagnostic;
    std::ofstream records;
    if (deep_diagnostics_) {
      diagnostic = make_unique<deep::AtomicOutput>(path + ".samples.csv");
      records.exceptions(std::ios::badbit | std::ios::failbit);
      records.open(diagnostic->temporary());
      records << "file_x,file_y,sample,front,back,value,kind,event\\n"
              << std::setprecision(std::numeric_limits<double>::max_digits10);
    }
    const auto begin_row = [&](const int y) {
      check_cancel();
      tile.begin_row(tile.height - 1 - y);
      if (!deep_diagnostics_) return;
      for (int gy = 0; gy < 9; ++gy) {
        if (gy * (tile.height - 1) / 8 != y) continue;
      for (int gx = 0; gx < 9; ++gx) {
        const int x = gx * (tile.width - 1) / 8;
        for (int sample = 0; sample < tile.population(x, tile.height - 1 - y); ++sample) {
          const auto camera = tile.get_camera_sample(x, tile.height - 1 - y, sample);
          size_t event = 0;
          for (const auto &v : camera.intervals)
            records << x << ',' << y << ',' << sample << ',' << v.front << ',' << v.back
                    << ',' << v.optical_depth << ",volume," << event++ << '\\n';
          for (const auto &s : camera.camera.events)
            records << x << ',' << y << ',' << sample << ',' << s.depth << ',' << s.depth
                    << ',' << s.alpha << ",surface," << event++ << '\\n';
          if (!event)
            records << x << ',' << y << ',' << sample << ",0,0,0,miss,-1\\n";
        }
      }
    }
    };
    const auto end_row = [&](const int y) {
      tile.end_row(tile.height - 1 - y);
      if (deep_diagnostics_ && y == tile.height - 1) {
        records.close();
        check_cancel();
        diagnostic->publish();
      }
    };
    deep::write_volume_exr_pixels(path, image, [&](const int x, const int y) {
      check_cancel();
      auto pixel = tile.get_pixel(x, tile.height - 1 - y);
      check_cancel();
      return pixel;
    }, check_cancel, begin_row, end_row);
    return;
  }
  /* Small, reproducible diagnostic grid for independent reader validation.
   * This is raw accepted camera data, before pixel reconstruction/FLOAT export. */
  std::unique_ptr<deep::AtomicOutput> records_publication;
  std::ofstream records;
  if (deep_diagnostics_) {
    records_publication = make_unique<deep::AtomicOutput>(path + ".samples.csv");
    records.exceptions(std::ios::badbit | std::ios::failbit);
    records.open(records_publication->temporary());
    records << "file_x,file_y,sample,depth,alpha,event\\n"
            << std::setprecision(std::numeric_limits<float>::max_digits10);
  }
  const auto begin_row = [&](const int y) {
    check_cancel();
    tile.begin_row(tile.height - 1 - y);
    if (!deep_diagnostics_) return;
    if (y % std::max(1, tile.height / 8) && y != tile.height - 1)
      return;
    for (int x = 0; x < tile.width; ++x) {
      if (x % std::max(1, tile.width / 8) && x != tile.width - 1)
        continue;
      for (int s = 0; s < tile.population(x, tile.height - 1 - y); ++s) {
        const auto camera = tile.get_camera_sample(x, tile.height - 1 - y, s);
        if (camera.camera.events.empty())
          records << x << ',' << y << ',' << s << ",0,0,-1\\n";
        for (size_t i = 0; i < camera.camera.events.size(); ++i) {
          const auto &event = camera.camera.events[i];
          records << x << ',' << y << ',' << s << ',' << event.depth << ','
                  << event.alpha << ',' << i << '\\n';
        }
      }
    }
  };
  const auto end_row = [&](const int y) {
    tile.end_row(tile.height - 1 - y);
    if (deep_diagnostics_ && y == tile.height - 1) {
      records.close();
      check_cancel();
      records_publication->publish();
    }
  };
  deep::write_deep_exr_rows(path, image, [&](const int y) {
    check_cancel();
    std::vector<std::vector<deep::SurfaceSample>> row(tile.width);
    for (int x = 0; x < tile.width; ++x) {
      for (const auto &sample : tile.get_pixel(x, tile.height - 1 - y))
        row[x].push_back({sample.front, sample.alpha, sample.object, sample.facing});
    }
    check_cancel();
    return row;
  }, check_cancel, begin_row, end_row);
  };
#ifdef WITH_CYCLES_DEEP_VALIDATION
  /* Validation-only companion: both publications read the same immutable
   * accepted-camera capture. This avoids adaptive GPU variation in the
   * depth-domain check and avoids rendering or capturing the scene twice. */
  const char *baseline = std::getenv("CYCLES_DEEP_Z_BASELINE");
  if (baseline && baseline[0] && ((image.error && image.z_tolerance) || image.compact)) {
    /* Compact validation compares against the exact same-capture file. */
    const float tolerance = image.z_tolerance;
    const bool compact = image.compact;
    image.z_tolerance = 0;
    image.compact = false;
    image.compact_statistics = nullptr;
    const auto start = std::chrono::steady_clock::now();
    publish(baseline);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::ofstream timing(string(baseline) + ".timing.json");
    timing.exceptions(std::ios::badbit | std::ios::failbit);
    timing << std::setprecision(17) << '{' << char(34) << "export_seconds" << char(34) << ':' << seconds;
    if (image.export_statistics) {
      using Stage = deep::ExportStatistics;
      timing << ',' << char(34) << "density_fit" << char(34) << ':' << image.export_statistics->seconds(Stage::DensityFit)
             << ',' << char(34) << "mixture_fit" << char(34) << ':' << image.export_statistics->seconds(Stage::MixtureFit)
             << ',' << char(34) << "quantize_coalesce" << char(34) << ':' << image.export_statistics->seconds(Stage::Quantize);
      for (auto &value : image.export_statistics->nanoseconds) value.store(0);
    }
    timing << "}";
    timing.close();
    image.z_tolerance = tolerance;
    image.compact = compact;
    if (compact)
      image.compact_statistics = &compact_statistics;
  }
#endif
  publish(deep_path_);
  if (image.compact)
    LOG_INFO_IMPORTANT << deep::compact_summary(deep::compact_plan(image, tile.volume),
                                                compact_statistics)
                       << " layer=" << tile.layer;
}
#endif

CCL_NAMESPACE_END''')
# Only the offline render driver gets a deep destination. Baking is unchanged.
text = read_text('blender/session.cpp')
text = text.replace('#include "DNA_screen_types.h"', '''#include "DNA_screen_types.h"
#include "DNA_layer_types.h"
#include "BKE_blender_project.hh"
#include "BKE_image_format.hh"
#include "BKE_main.hh"
#include "BKE_scene.hh"
#include "BLI_fileops.hh"
#include "BLI_path_utils.hh"''', 1)
anchor = '  session->set_output_driver(make_unique<BlenderOutputDriver>(b_engine));'
if text.count(anchor) != 2:
    raise RuntimeError('Unexpected offline/bake driver setup')
text = text.replace(anchor, '''  auto output_driver = make_unique<BlenderOutputDriver>(b_engine);
#ifdef WITH_CYCLES_DEEP
  /* Multi-view: each view writes its own deep file (set in the view loop). */
  BlenderOutputDriver *deep_driver = output_driver.get();
  string deep_base_path;
  int deep_frame = 1;
  bool deep_diagnostics = false;
  blender::PointerRNA deep_scene_ptr = RNA_id_pointer_create(&b_scene->id);
  blender::PointerRNA deep_cycles = RNA_pointer_get(&deep_scene_ptr, "cycles");
  blender::ViewLayer *deep_layer = DEG_get_evaluated_view_layer(b_depsgraph);
  const auto layer_has_deep = [&](blender::ViewLayer *layer) {
    blender::PointerRNA ptr = RNA_pointer_create_id_subdata(
        b_scene->id, blender::RNA_ViewLayer, layer);
    blender::PointerRNA cycles = RNA_pointer_get(&ptr, "cycles");
    return get_boolean(cycles, "use_pass_deep");
  };
  const auto resolve_deep_path = [&](blender::ViewLayer *layer, char *path) -> bool {
    const string override_path = get_string(deep_cycles, "deep_output_path");
    blender::bke::path_templates::VariableMap variables;
    blender::BKE_blender_project_read_callback(b_data, [&](const blender::bke::BlenderProject *project) {
      blender::BKE_add_template_variables_general(variables, &b_scene->id, project);
    });
    blender::BKE_add_template_variables_for_render_path(variables, *b_scene);
    variables.add_string("view_layer", layer->name);
    /* Use the same path builder as RenderSettings.frame_path(), including templates,
     * relative paths, frame padding and the file-extension setting. */
    const auto errors = blender::BKE_image_path_from_imformat(
        path, override_path.empty() ? b_render->pic : override_path.c_str(),
        blender::BKE_main_blendfile_path(b_data), &variables, b_scene->r.cfra,
        &b_render->im_format, (b_render->scemode & blender::R_EXTENSION) != 0, true, "");
    if (!errors.is_empty() ||
        (!string_endswith(path, ".deep.exr") &&
         !blender::BLI_path_extension_replace(path, FILE_MAX, ".deep.exr"))) {
      session->progress.set_error("Could not resolve Deep output path using Blender frame path rules");
      update_status_progress();
      return false;
    }
    return true;
  };
  if (!(b_engine.flag & blender::RE_ENGINE_PREVIEW)) {
    vector<std::pair<string, string>> destinations;
    int deep_layers = 0;
    for (blender::ViewLayer &layer : b_scene->view_layers) {
      if (layer_has_deep(&layer)) {
        deep_layers++;
        char path[FILE_MAX];
        if (!resolve_deep_path(&layer, path)) {
          return;
        }
        destinations.emplace_back(path, layer.name);
      }
    }
    for (size_t i = 0; i < destinations.size(); i++) {
      string names = destinations[i].second;
      bool collision = false;
      for (size_t j = i + 1; j < destinations.size(); j++) {
        if (blender::BLI_path_cmp_normalized(destinations[i].first.c_str(),
                                           destinations[j].first.c_str()) == 0) {
          names += ", " + destinations[j].second;
          collision = true;
        }
      }
      if (collision) {
        session->progress.set_error("Deep layers " + names + " would all write " +
                                    destinations[i].first +
                                    "; add {view_layer} to Output > Deep > Path Override");
        update_status_progress();
        return;
      }
    }
  }
  if (!(b_engine.flag & blender::RE_ENGINE_PREVIEW) && layer_has_deep(deep_layer)) {
    char path[FILE_MAX];
    if (!resolve_deep_path(deep_layer, path)) {
      return;
    }
    if (!blender::BLI_file_ensure_parent_dir_exists(path)) {
      session->progress.set_error("Could not create Deep output directory");
      update_status_progress();
      return;
    }
    output_driver->set_deep_output(
        path, b_scene->r.cfra, get_boolean(deep_cycles, "deep_write_diagnostics"));
    deep_base_path = path;
    deep_frame = b_scene->r.cfra;
    deep_diagnostics = get_boolean(deep_cycles, "deep_write_diagnostics");
  }
#endif
  session->set_output_driver(std::move(output_driver));''', 1)
stage_text('blender/session.cpp', text)
edit('blender/session.cpp', '''    /* Update session itself. */
    session->reset(effective_session_params, buffer_params);
''', '''#ifdef WITH_CYCLES_DEEP
    if (!deep_base_path.empty() && (b_scene->r.scemode & blender::R_MULTIVIEW)) {
      /* Each view is its own deep image, named like Blender's individual view
       * images: the view suffix goes before .deep.exr (scene_L.deep.exr). */
      const string stem = deep_base_path.substr(0, deep_base_path.size() - strlen(".deep.exr"));
      deep_driver->set_deep_output(
          stem + blender::BKE_scene_multiview_view_suffix_get(
              &blender::DEG_get_input_scene(b_depsgraph)->r, b_rview_name.c_str()) +
              ".deep.exr",
          deep_frame, deep_diagnostics);
    }
#endif
    /* Update session itself. */
    session->reset(effective_session_params, buffer_params);
''')
edit('blender/session.cpp', '''  /* get buffer parameters */
  const SessionParams session_params = BlenderSync::get_session_params(
      b_engine, b_userpref, *b_scene, background, pixelsize);''', '''  /* get buffer parameters */
  const SessionParams session_params = BlenderSync::get_session_params(
      b_engine, b_userpref, *b_scene, background, pixelsize, &b_view_layer);''')
edit('blender/python.cpp', '  if (ccl::guiding_supported()) {\n', '''#ifdef WITH_CYCLES_DEEP_VALIDATION
  PyModule_AddObjectRef(mod, "with_deep_validation", Py_True);
#else
  PyModule_AddObjectRef(mod, "with_deep_validation", Py_False);
#endif

  if (ccl::guiding_supported()) {
''')
for relative, data in prepared.items():
    manifest['files'][relative] = hashlib.sha256(data).hexdigest()
if args.check:
    print('Validated overlay anchors and', len(prepared), 'files; no source changes written')
else:
    for relative, data in prepared.items():
        destination = target/relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(data)
    (source.parent/'deep-overlay.json').write_text(json.dumps(manifest, indent=2))
    print('Prepared Blender deep overlay:', source)
