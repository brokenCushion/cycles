"""Build and package a Windows x64 release of Blender with Cycles deep output.

Steps (run in order, or use "all"):
  source     shared-clone the pinned Blender checkout and apply the deep overlay
  configure  configure a Release build with tools/deep/support/blender_deep_build.cmake
  build      build the install target into <out>/install-release
  package    zip the install (no .pdb or Python caches) with README and SHA256SUMS
  smoke      render a small deep fixture on CPU and on GPU and compare alpha

Everything is written under --out. The Blender checkout given by --blender-git
is only read. See docs/development/RELEASE.md for the exact commands used.
"""
import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import zipfile
from datetime import date
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BLENDER_PIN = '749518deb2f0735a22361a07488b35f7ea5c2fdf'
DOCS = 'https://github.com/brokenCushion/cycles/blob/deep-output/docs'
ENV_DIRS = ('TEMP', 'TMP', 'TMPDIR', 'PYTHONPYCACHEPREFIX', 'CUDA_CACHE_PATH',
            'OPTIX_CACHE_PATH', 'BLENDER_USER_RESOURCES')

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('steps', nargs='+', choices=['source', 'configure', 'build', 'package', 'smoke', 'all'])
p.add_argument('--out', type=Path, required=True, help='output root (source, build, install, dist)')
p.add_argument('--blender-git', type=Path, help='existing Blender git checkout containing the pin')
p.add_argument('--libdir', type=Path, default=REPO / 'lib/windows_x64', help='Blender Windows libraries')
p.add_argument('--vsdevcmd', default=r'C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat')
p.add_argument('--cmake', default='cmake')
p.add_argument('--ninja', default='ninja')
p.add_argument('--clang-cl', default='clang-cl')
p.add_argument('--cuda', help='CUDA toolkit root (12.8)')
p.add_argument('--cuda-host', help='MSVC cl.exe used by NVCC')
p.add_argument('--optix', help='OptiX SDK root (8.0)')
p.add_argument('--cuda-arch', default='sm_86')
p.add_argument('--jobs', type=int, default=os.cpu_count())
p.add_argument('--validation-hooks', action='store_true',
               help='Enable deep validation-only switches in the Blender build')
p.add_argument('--smoke-devices', default='CPU,OPTIX', help='comma list, run one after another')
p.add_argument('--name', default=f'cycles-deep-blender-5.3-alpha-windows-x64-{date.today():%Y%m%d}')
args = p.parse_args()
steps = ['source', 'configure', 'build', 'package', 'smoke'] if 'all' in args.steps else args.steps
out = args.out.resolve()
src, build, install, dist = out / 'blender-src', out / 'build-release', out / 'install-release', out / 'dist'


def environment():
    env = os.environ.copy()
    if args.vsdevcmd and Path(args.vsdevcmd).is_file():
        data = subprocess.check_output(f'cmd.exe /d /s /c ""{args.vsdevcmd}" -arch=x64 -host_arch=x64 >nul && set"',
                                       text=True)
        env.update(line.split('=', 1) for line in data.splitlines() if '=' in line[1:])
    for key in ENV_DIRS:
        env[key] = str(out / 'env' / key.lower())
        Path(env[key]).mkdir(parents=True, exist_ok=True)
    env.pop('OCIO', None)
    return env


def run(cmd, log, **kw):
    cmd = [str(c).replace('\\', '/') for c in cmd]
    (out / 'logs').mkdir(parents=True, exist_ok=True)
    with open(out / 'logs' / log, 'w', encoding='utf-8') as stream:
        stream.write(' '.join(cmd) + '\n')
        stream.flush()
        code = subprocess.run(cmd, stdout=stream, stderr=subprocess.STDOUT, **kw).returncode
    print(f'{log}: exit {code}', flush=True)
    if code:
        sys.exit(code)


def git(path, *a):
    return subprocess.check_output(['git', '-C', str(path), *a], text=True).strip()


def sha256(path):
    with open(path, 'rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


if 'source' in steps:
    if src.exists():
        sys.exit(f'{src} exists; remove it to recreate the overlaid source')
    if not args.blender_git:
        sys.exit('--blender-git is required for the source step')
    subprocess.check_call(['git', 'clone', '-q', '--shared', '--no-checkout', str(args.blender_git), str(src)])
    subprocess.check_call(['git', '-C', str(src), '-c', 'advice.detachedHead=false', 'checkout', '-q', BLENDER_PIN])
    subprocess.check_call([sys.executable, str(REPO / 'tools/deep/prepare_blender_deep.py'), '--source', str(src)])

if 'configure' in steps:
    gpu = []
    if args.cuda:
        gpu += [f'-DCUDA_TOOLKIT_ROOT_DIR={args.cuda}', f'-DCYCLES_CUDA_BINARIES_ARCH={args.cuda_arch}']
    if args.cuda_host:
        gpu += [f'-DCUDA_HOST_COMPILER={args.cuda_host}']
    if args.optix:
        gpu += [f'-DOPTIX_ROOT_DIR={args.optix}', f'-DCYCLES_RUNTIME_OPTIX_ROOT_DIR={args.optix}']
    run([args.cmake, '-S', src, '-B', build, '-G', 'Ninja', '-C', REPO / 'tools/deep/support/blender_deep_build.cmake',
         '-DCMAKE_BUILD_TYPE=Release', f'-DCMAKE_C_COMPILER={args.clang_cl}', f'-DCMAKE_CXX_COMPILER={args.clang_cl}',
         '-DCMAKE_C_FLAGS=-m64', '-DCMAKE_CXX_FLAGS=-m64', f'-DCMAKE_MAKE_PROGRAM={args.ninja}',
         f'-DLIBDIR={args.libdir}', f'-DCMAKE_INSTALL_PREFIX={install}', '-DWITH_CYCLES_DEEP=ON',
         f'-DWITH_CYCLES_DEEP_VALIDATION={"ON" if args.validation_hooks else "OFF"}', *gpu],
        'configure.log', env=environment())

if 'build' in steps:
    run([args.cmake, '--build', build, '--target', 'install', '--parallel', args.jobs], 'build.log', env=environment())

if 'package' in steps:
    kernels = sorted(q.name for q in install.rglob('lib/kernel_*') if q.suffix in ('.cubin', '.ptx', '.zst'))
    if not (install / 'blender.exe').is_file() or not kernels:
        sys.exit(f'install incomplete: blender.exe or GPU kernels missing in {install}')
    dist.mkdir(parents=True, exist_ok=True)
    readme = (REPO / 'docs/development/RELEASE_README.txt').read_text(encoding='utf-8').format(
        commit=git(REPO, 'rev-parse', 'HEAD'), blender=BLENDER_PIN, arch=args.cuda_arch, docs=DOCS,
        kernels=', '.join(kernels))
    target = dist / f'{args.name}.zip'
    target.unlink(missing_ok=True)
    skip = ('.pdb', '.pyc')
    with zipfile.ZipFile(target, 'x', zipfile.ZIP_DEFLATED, compresslevel=6) as z:
        z.writestr(f'{args.name}/README.txt', readme.replace('\n', '\r\n'))
        for f in sorted(install.rglob('*')):
            if f.is_file() and f.suffix not in skip and '__pycache__' not in f.parts:
                z.write(f, f'{args.name}/{f.relative_to(install).as_posix()}')
    with zipfile.ZipFile(target) as z:
        assert z.testzip() is None
    (dist / 'SHA256SUMS.txt').write_text(f'{sha256(target)}  {target.name}\n')
    print(f'package: {target} {target.stat().st_size / 2**20:.1f} MiB')

if 'smoke' in steps:
    # One short run per device, sequentially: a deep EXR must be written and its
    # flattened alpha must match the beauty alpha (tools/deep/support/validate_deep_render.py).
    blender = install / 'blender.exe'
    python = next(install.glob('*/python/bin/python.exe'))
    env = environment()
    fixture = out / 'smoke' / 'deep_alpha_fixture.blend'
    run([blender, '--factory-startup', '--background', '--python-exit-code', '1',
         '--python', REPO / 'tools/deep/support/make_deep_alpha_fixture.py', '--', fixture], 'smoke-fixture.log', env=env)
    summary = {}
    for device in args.smoke_devices.split(','):
        result = out / 'smoke' / device.lower()
        shutil.rmtree(result, ignore_errors=True)
        run([blender, '--factory-startup', '--background', '--disable-autoexec', fixture,
             '--python-exit-code', '1', '--python', REPO / 'tools/deep/render_blender_deep_scene.py', '--',
             '--output', result, '--samples', '16', '--percentage', '100', '--deep', '--device', device],
            f'smoke-{device.lower()}.log', env=env)
        run([python, '-I', REPO / 'tools/deep/check_deep_alpha.py', result / 'scene.deep.exr', result / 'beauty.exr',
             '--json', result / 'alpha_check.json'], f'smoke-{device.lower()}-check.log', env=env)
        summary[device] = json.loads((result / 'alpha_check.json').read_text())
    print(json.dumps({d: {k: r[k] for k in ('samples', 'max_abs_alpha_difference', 'tolerance', 'pass')}
                      for d, r in summary.items()}, indent=2))
