# SPDX-License-Identifier: Apache-2.0
"""Check that a deep EXR is valid and that its flattened alpha matches the beauty alpha.

usage: python check_deep_alpha.py DEEP.exr BEAUTY.exr [--tolerance T] [--json OUT]

Flattened alpha per pixel is 1 - prod(1 - A) over the pixel's deep samples, which
does not depend on sample order. Every sample must have finite Z <= ZBack and
0 <= A <= 1. The default tolerance is twice the file's recorded transmittance
error bound plus 1e-4 for FLOAT rounding. Reads with the OpenImageIO Python
module (bundled with Blender, or `pip install OpenImageIO`).
"""
import argparse
import json
import math
import sys

import numpy as np
import OpenImageIO as oiio


def read_deep(path):
    image = oiio.ImageInput.open(str(path))
    if image is None:
        raise ValueError(f'cannot open {path}: {oiio.geterror()}')
    spec = image.spec()
    if not spec.deep:
        raise ValueError(f'{path} is not a deep image')
    deep = image.read_native_deep_image(0, 0)
    image.close()
    return spec, deep


def flatten(spec, deep):
    names = [spec.channelnames[c] for c in range(spec.nchannels)]
    missing = {'Z', 'ZBack', 'A'} - set(names)
    if missing:
        raise ValueError(f'deep channels missing: {sorted(missing)}')
    z, back, a = (names.index(n) for n in ('Z', 'ZBack', 'A'))
    flat = np.zeros((spec.height, spec.width))
    total = 0
    for pixel in range(spec.width * spec.height):
        count = deep.samples(pixel)
        total += count
        transmittance = 1.0
        for s in range(count):
            front, rear, alpha = (deep.deep_value(pixel, c, s) for c in (z, back, a))
            if not (math.isfinite(front) and math.isfinite(rear) and front <= rear and 0 <= alpha <= 1):
                raise ValueError(f'invalid deep sample at pixel {pixel}: Z={front} ZBack={rear} A={alpha}')
            transmittance *= 1.0 - alpha
        flat[pixel // spec.width, pixel % spec.width] = 1.0 - transmittance
    return flat, total


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('deep')
    parser.add_argument('beauty')
    parser.add_argument('--tolerance', type=float)
    parser.add_argument('--json')
    args = parser.parse_args()
    spec, deep = read_deep(args.deep)
    flat, total = flatten(spec, deep)
    beauty = oiio.ImageBuf(args.beauty)
    bspec = beauty.spec()
    if (bspec.width, bspec.height) != (spec.width, spec.height):
        raise ValueError('deep and beauty resolutions differ')
    alpha = beauty.get_pixels(oiio.FLOAT)[:, :, bspec.channelindex('A')].astype(np.float64)
    bound = spec.getattribute('cycles:maxTransmittanceError')
    tolerance = args.tolerance if args.tolerance is not None else 2 * float(bound or 0) + 1e-4
    difference = np.abs(flat - alpha)
    result = dict(deep=args.deep, beauty=args.beauty, width=spec.width, height=spec.height,
                  samples=total, compression=spec.getattribute('compression'),
                  max_transmittance_error=bound, tolerance=tolerance,
                  max_abs_alpha_difference=float(difference.max()),
                  mean_abs_alpha_difference=float(difference.mean()),
                  beauty_alpha_mean=float(alpha.mean()), flattened_alpha_mean=float(flat.mean()))
    result['pass'] = bool(total > 0 and result['max_abs_alpha_difference'] <= tolerance)
    text = json.dumps(result, indent=2)
    print(text)
    if args.json:
        with open(args.json, 'w') as stream:
            stream.write(text + '\n')
    return 0 if result['pass'] else 1


if __name__ == '__main__':
    sys.exit(main())
