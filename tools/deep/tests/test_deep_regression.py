# SPDX-License-Identifier: Apache-2.0
"""Small storage/reader checks; run with the regression Python environment."""
import sys
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TOOLS), str(TOOLS / "support")]

import json
import tempfile
import zipfile
from types import SimpleNamespace
from run_deep_regression import cleanup
from sample_csv import open_samples
from deep_exr import image_tile,image_tile_size,image_channels,check_deep


def main():
    with tempfile.TemporaryDirectory(prefix='deep-regression-test-') as directory:
        scratch = Path(directory).resolve()
        root = scratch / 'owned'
        root.mkdir()
        source = root / 'camera.samples.csv'
        data = b'file_x,file_y,sample\r\n0,0,0\r\n' * 4096
        with zipfile.ZipFile(str(source) + '.zip', 'w') as zipped:
            zipped.writestr(source.name, data)
        with open_samples(source) as stream:
            assert stream.read() == data.decode()
        child = root / 'foreign'
        child.mkdir()
        for path in (scratch.parent, child):
            try:
                cleanup(path, scratch)
            except ValueError:
                pass
            else:
                raise AssertionError('Cleanup accepted a foreign folder')
        assert root.exists() and child.exists()
        cleanup(root, scratch)
        assert not root.exists()
    # SDK Y-up tiles must match the established Gaffer raw-policy coordinates.
    import numpy as np
    tile=image_tile({'channels':{'R':np.arange(6,dtype=np.float32).reshape(2,3)}},'R',(0,0))
    size=image_tile_size()
    assert len(tile)==size*size and list(tile[:3])==[0,1,2] and list(tile[size:size+3])==[3,4,5]
    assert image_channels({'channels':dict.fromkeys(('Layer.B','Layer.A','Layer.R','Layer.G'))})==['Layer.R','Layer.G','Layer.B','Layer.A']
    import OpenEXR
    from compare_deep_identity import toolchain_difference, depth_window_error, cross_comparison_passed
    assert cross_comparison_passed(0) and cross_comparison_passed(1e-4)
    assert not cross_comparison_passed(1.00001e-4)
    assert not cross_comparison_passed(float('nan')) and not cross_comparison_passed(float('inf'))
    z=np.float32(1436);one=float(np.spacing(z))
    for amount in (1,4):
        assert depth_window_error([(float(z),float(z),.5)],[(float(z)+amount*one,float(z)+amount*one,.5)],4)<1e-14
    assert depth_window_error([(float(z),float(z),.5)],[(float(z)+5*one,float(z)+5*one,.5)],4)>.49
    assert depth_window_error([(float(z),float(z),.5)],[(float(z)+one,float(z)+one,.6)],4)>.09
    # Continuous curves are included; changed extinction must fail too.
    assert depth_window_error([(1,3,.5)],[(1,3,.6)],4)>.09
    # FLOAT spacing changes at powers of two, including the lower-side spacing.
    two=float(np.float32(2));down=float(two-np.nextafter(np.float32(2),np.float32(0)))
    assert depth_window_error([(two,two,.5)],[(two-4*down,two-4*down,.5)],4)<1e-14
    assert depth_window_error([(two,two,.5)],[(two-5*down,two-5*down,.5)],4)>.49
    with tempfile.TemporaryDirectory(prefix='deep-exr-test-') as directory:
        def write(name, samples):
            channels={}
            for index, channel in enumerate(('Z','ZBack','A')):
                values=np.empty((1,1),dtype=object)
                values[0,0]=np.array([s[index] for s in samples],dtype=np.float32)
                channels[channel]=values
            path=Path(directory)/name
            OpenEXR.File({'type':OpenEXR.deepscanline,'compression':OpenEXR.ZIPS_COMPRESSION,
                          'cycles:maxTransmittanceError':1e-6},channels).write(str(path))
            return path
        a=write('a.exr',[(1,3,.75)])
        b=write('b.exr',[(1,2,.5),(2,3,.5)])
        v=toolchain_difference(a,b)
        assert not v['passed'] and v['audit_passed'] and v['count_changed_pixels']==1
        assert v['max_transmittance_difference']<1e-14
        c=write('c.exr',[(1,1,1)])
        d=write('d.exr',[(2,2,1)])
        v=toolchain_difference(c,d)
        json.dumps(v)
        assert v['audit_passed'] and v['max_transmittance_difference']==1
        # Numeric differences are informational; a separate oracle remains mandatory.
        v=toolchain_difference(c,d,'1e-4')
        json.dumps(v)
        assert v['audit_passed'] and v['difference_limit'] is None and v['max_transmittance_difference']==1
        e=write('e.exr',[(2,2,.99)])
        assert not toolchain_difference(c,e)['audit_passed']
    channels={}
    for name,value,dtype in [('Z',1,np.float32),('ZBack',1,np.float32),('A',1,np.float32),('id',7,np.uint32)]:
        values=np.empty((1,1),dtype=object);values[0,0]=np.array([value],dtype=dtype)
        channels[name]=SimpleNamespace(pixels=values)
    image=SimpleNamespace(channels=lambda:channels,header=lambda:{'type':OpenEXR.deepscanline,
        'cycles:maxTransmittanceError':1e-3,'cycles:deepIDManifest':'{"00000007":"plane"}'})
    assert check_deep(image)['passed']
    channels['id'].pixels[0,0][0]=8
    try:check_deep(image)
    except ValueError:pass
    else:raise AssertionError('An ID missing from the manifest was accepted')
    print('PASS: archived sample reader, owned cleanup and padded tiles')


if __name__=='__main__':main()
