"""Record executable/source identity for accumulated CUDA deep-off controls.

Run: python tools/deep/support/record_beauty_build.py REGISTRY EXE SOURCE_COMMIT
The executable must have been built from that commit using the pinned Blender
overlay. This records provenance; it does not infer a build from an executable.
"""
import hashlib
import json
import re
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
DEEP_HOST = {'src/app/deep_output.cpp', 'src/app/deep_output.h',
             'src/integrator/path_trace_deep_tile.h', 'src/session/output_driver.h',
             'src/session/deep.h', 'src/session/deep.cpp', 'src/app/deep_output_driver_test.cpp'}
DEEP_DEVICE = {'src/kernel/device/optix/kernel_deep.cu',
               'src/kernel/device/optix/kernel_deep_osl.cu',
               'src/kernel/device/optix/kernel_deep_osl_services.cu'}


def git(*args):
    return subprocess.check_output(['git', '-C', str(ROOT), *args])


# The former guard remains in source snapshots read from the archive tag.
DEEP_GUARDS = (b'WITH_CYCLES_DEEP', b'WITH_CYCLES_DEEP_OPAQUE')


def without_deep_blocks(source):
    """Exclude only explicitly guarded deep host/scheduling code, keep all else."""
    output, depth = [], 0
    for line in source.splitlines(keepends=True):
        directive = re.match(rb'\s*#\s*(ifdef|ifndef|if|endif)\b(.*)', line)
        if depth:
            if directive:
                depth += -1 if directive[1] == b'endif' else 1
            continue
        if directive and directive[1] == b'ifdef' and directive[2].strip() in DEEP_GUARDS:
            depth = 1
        else:
            output.append(line)
    if depth:
        raise ValueError('Unclosed deep conditional')
    return b''.join(output)


def session_beauty_source(source):
    """Preserve archived Session fingerprints across the deep guard rename."""
    active, archived = DEEP_GUARDS
    hook = (b"\n  if (params.deep.enabled && scene->params.shadingsystem == SHADINGSYSTEM_OSL) {\n"
            b"    validate_deep_osl(scene.get());\n  }\n#endif\n")
    for guard in DEEP_GUARDS:
        source = source.replace(b"#ifdef " + guard + hook, b"")
    # These retained Session blocks include native fallback code. Normalize
    # only their opening guards, keeping their complete contents in the hash.
    for anchor in (
        b"\n    try {\n      run_main_render_loop();\n      path_trace_->write_deep_output();",
        b"\n  if (params.deep.enabled) {\n    validate_deep_scene(scene.get(), params);",
    ):
        source = source.replace(b"#ifdef " + active + anchor, b"#ifdef " + archived + anchor)
    return source


def beauty_identity(commit):
    files = {}
    for line in git('ls-tree', '-r', commit, '--', 'src').decode().splitlines():
        metadata, path = line.split('\t')
        if path.startswith(('src/deep/', 'src/kernel/deep/')) or path in DEEP_HOST | DEEP_DEVICE:
            continue
        if path == 'src/kernel/CMakeLists.txt':
            source = re.sub(rb'(?ms)^set\(SRC_KERNEL_DEEP_HEADERS\n.*?^\)\n', b'',
                            git('show', commit + ':' + path))
            files[path] = hashlib.sha256(source).hexdigest()
        elif path == 'src/integrator/render_scheduler.h':
            # Only the guarded deep clock hook is excluded; retain the native
            # Git blob identity and every byte of the scheduler declarations.
            source = without_deep_blocks(git('show', commit + ':' + path))
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        elif path in ('src/integrator/path_trace.cpp', 'src/app/cycles_standalone.cpp',
                    'src/device/cpu/kernel.cpp',
                    'src/integrator/path_trace_work_cpu.cpp', 'src/integrator/path_trace_work_gpu.cpp',
                    'src/integrator/path_trace_work_gpu.h',
                    'src/device/queue.h', 'src/device/queue.cpp',
                    'src/device/cuda/queue.h', 'src/device/cuda/queue.cpp',
                    'src/device/cpu/kernel.h', 'src/kernel/device/cpu/kernel_arch.h',
                    'src/kernel/device/cpu/kernel_arch_impl.h'):
            files[path] = hashlib.sha256(without_deep_blocks(git('show', commit + ':' + path))).hexdigest()
        elif path == 'src/session/session.cpp':
            source = session_beauty_source(git('show', commit + ':' + path))
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        elif path in ('src/scene/osl.cpp', 'src/scene/osl.h', 'src/scene/shader.h',
                      'src/kernel/osl/services.cpp', 'src/kernel/osl/closures.cpp',
                      'src/kernel/svm/svm.h'):
            source = without_deep_blocks(git('show', commit + ':' + path))
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        elif path in ('src/kernel/util/image_2d.h', 'src/kernel/device/gpu/image.h'):
            source = without_deep_blocks(git('show', commit + ':' + path))
            # Exact formatting joins caused solely by guarded template arguments.
            # Keep every original native expression; do not normalize general code.
            source = source.replace(b'ccl_private float2 &xy\n                      )',
                                    b'ccl_private float2 &xy)')
            source = source.replace(b'dual2 uv\n                                      )',
                                    b'dual2 uv)')
            source = source.replace(b'const int level =\n      clamp', b'const int level = clamp')
            source = source.replace(b'kernel_image_tile_map\n        (\n', b'kernel_image_tile_map(\n')
            source = source.replace(b'uv, xy\n        );', b'uv, xy);')
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        elif path.startswith('src/device/optix/'):
            source = without_deep_blocks(git('show', commit + ':' + path))
            # Preserve the original Git blob identity when a deep-only block is added.
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        elif path == 'src/kernel/device/optix/CMakeLists.txt':
            source = re.sub(rb'(?ms)^([ ]*)if\(WITH_CYCLES_DEEP(?:_OPAQUE)?\)\n.*?^\1endif\(\)\n',
                            b'', git('show', commit + ':' + path))
            files[path] = hashlib.sha1(b'blob '+str(len(source)).encode()+b'\0'+source).hexdigest()
        else:
            files[path] = metadata.split()[2]
    paths = git('ls-tree', '--name-only', commit, '--', 'tools/deep/prepare_blender_deep.py')
    if paths:
        adapter = git('show', commit + ':tools/deep/prepare_blender_deep.py')
        # The move changes only how the adapter finds the same repository root.
        adapter = adapter.replace(b'ROOT = Path(__file__).resolve().parents[2]',
                                  b'ROOT = Path(__file__).resolve().parents[1]', 1)
    else:
        adapter = git('show', commit + ':tools/prepare_blender_deep.py')
    # Deep properties/sync and output callback are excluded; all beauty compatibility edits
    # and the pinned Blender revision remain in the source identity.
    properties = adapter.index(b"edit('blender/addon/properties.py'")
    driver = adapter.index(b"edit('blender/output_driver.h'", properties)
    adapter = adapter[:properties] + adapter[driver:]
    begin = adapter.index(b"edit('blender/output_driver.cpp', 'CCL_NAMESPACE_END'")
    end = adapter.index(b'# Only the offline render driver', begin)
    files['tools/prepare_blender_deep.py:outside-deep-output'] = hashlib.sha256(
        adapter[:begin] + adapter[end:]).hexdigest()
    digest = hashlib.sha256(json.dumps(files, sort_keys=True).encode()).hexdigest()
    return digest, files


if __name__ == '__main__':
    if sys.argv[1] == '--compare-sources':
        before, after = (beauty_identity(v)[0] for v in sys.argv[2:4])
        print(json.dumps(dict(passed=before == after, before=before, after=after)))
        raise SystemExit(0 if before == after else 1)
    registry, executable, commit = sys.argv[1:]
    commit = git('rev-parse', commit).decode().strip()
    digest, files = beauty_identity(commit)
    path = Path(registry)
    data = json.loads(path.read_text()) if path.exists() else {'builds': {}}
    executable_hash = hashlib.sha256(Path(executable).read_bytes()).hexdigest()
    data['builds'][executable_hash] = dict(source_commit=commit,
        beauty_source_sha256=digest, source_files=files,
        deep_host_exclusions=sorted(DEEP_HOST), executable=str(Path(executable).resolve()))
    data['builds'][executable_hash]['deep_device_exclusions'] = sorted(DEEP_DEVICE)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=2) + '\n')
    print(executable_hash, digest)
