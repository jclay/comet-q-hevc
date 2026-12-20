"""Run ON the Comet Q as root: python3 -B snap_install.py install|remove
Adds the on-demand snapshot layer on top of the rmq1-hevc.sh profile.
Expects gate.so and still next to this file."""
import hashlib, os, subprocess, sys
from pathlib import Path
import yaml

ROOT = Path('/etc/kvmd/snap')
BASE = Path('/etc/kvmd/override.d/90-rmq1-hevc.yaml')
OVER = Path('/etc/kvmd/override.d/95-snap.yaml')
MARK = '# rmq1 snapshot layer v1\n'
EXE = '/etc/kvmd/ustreamer-hevc-60fps'
here = Path(__file__).resolve().parent

def restart():
    subprocess.run(['/etc/init.d/S98kvmd', 'restart'], check=True, timeout=30)

if sys.argv[1:] == ['install']:
    ver = Path('/etc/version').read_text().splitlines()
    assert 'RK_MODEL=RMQ1' in ver and 'RK_VERSION=V1.8.7 release1' in ver, 'unsupported firmware'
    assert BASE.read_text().startswith('# rmq1-hevc profile v1\n'), 'apply rmq1-hevc.sh first'
    assert not OVER.exists() and not ROOT.exists(), 'already installed'
    cfg = yaml.safe_load(BASE.read_text())['kvmd']['streamer']
    assert cfg['cmd'][0] == EXE, 'unexpected streamer command'
    ROOT.mkdir(mode=0o700)
    for name in ('gate.so', 'still'):
        (ROOT / name).write_bytes((here / name).read_bytes())
        (ROOT / name).chmod(0o700)
    wrapper = ROOT / 'stream.sh'
    wrapper.write_text('#!/bin/sh\nexec env LD_PRELOAD=%s/gate.so "$@"\n' % ROOT)
    wrapper.chmod(0o700)
    OVER.write_text(MARK + yaml.safe_dump({'kvmd': {'streamer': {'cmd': [str(wrapper), *cfg['cmd']]}}}))
    try:
        restart()
    except BaseException:
        OVER.unlink(missing_ok=True)
        restart()
        raise
    print('installed; test with: printf J | %s/still | tail -c +25 > shot.jpg' % ROOT)
elif sys.argv[1:] == ['remove']:
    assert OVER.read_text().startswith(MARK), 'not our override'
    OVER.unlink()
    for p in ROOT.iterdir():
        p.unlink()
    ROOT.rmdir()
    restart()
    print('removed')
else:
    sys.exit(__doc__)
