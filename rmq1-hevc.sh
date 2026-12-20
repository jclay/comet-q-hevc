#!/bin/sh
# GL-RMQ1 (Comet Q) V1.8.7 release1: H.265 hardware encoding at 1080p60 without dropped frames.
# Usage: KVM_HOST=root@<kvm> sh rmq1-hevc.sh apply h265 | verify h265 | status | restore
set -eu
: "${KVM_HOST:?Set KVM_HOST to the Comet Q SSH target, e.g. root@192.168.1.50}"
case "$KVM_HOST" in [!A-Za-z0-9]*|*[!A-Za-z0-9_.@-]*) echo "Invalid SSH target" >&2; exit 2;; esac
usage() { echo 'usage: rmq1-hevc.sh apply|verify [h264|h265] or rmq1-hevc.sh status|restore' >&2; exit 2; }
case "$#:${1:-}:${2:-}" in
    1:apply:|1:verify:|1:status:|1:restore:|2:apply:h26[45]|2:verify:h26[45]) ;;
    *) usage ;;
esac
ssh -T -o BatchMode=yes -o ConnectTimeout=6 -o ClearAllForwardings=yes "$KVM_HOST" "python3 -B - $1 ${2:-auto}" <<'PY'
from pathlib import Path
import fcntl, hashlib, http.client, sys, subprocess, time, os, re, socket
import yaml
action, requested = sys.argv[1:]
formats = {"h264": 0, "h265": 1}
config = Path('/etc/kvmd/override.d/90-rmq1-hevc.yaml')
rate = Path('/tmp/bitrate')
marker = '# rmq1-hevc profile v1\n'
if config.is_symlink():sys.exit("unexpected override path")
managed = config.is_file() and config.read_text().startswith(marker)
current = None
if managed:
    fmt = yaml.safe_load(config.read_bytes())["kvmd"]["streamer"]["video_format"]
    current = next((name for name, value in formats.items() if value == fmt), None)
    if current is None:sys.exit("unknown managed codec")
codec = (current or "h264") if requested == "auto" else requested

# This RMQ1 build passes --venc-format to the HTTP layer but sets Axera's
# channel to PT_H264 regardless. Use the existing PT_H265 path in a separate
# local copy. Never modify or redistribute the vendor executable.
stock = Path('/usr/bin/ustreamer')
alternate = config.parent.parent / 'ustreamer-hevc-60fps'
stock_hash = '7b9ca373ee4b8f0498f9f74926950fc6b6175edc966cfc9eef446d57046733b6'
hevc_hash = '0037b21938e652b57b3c45bdaed81c5a0998e5b4b5f9f71fbd3c41710f9e2b03'
def digest(data):
    return hashlib.sha256(data).hexdigest()

def known_copy():
    return (not alternate.is_symlink() and alternate.is_file()
            and alternate.stat().st_uid == 0 and alternate.stat().st_mode & 0o7777 == 0o700
            and digest(alternate.read_bytes()) == hevc_hash)

def encoder():
    rows = (l.split() for l in Path('/proc/ax_proc/venc').read_text().splitlines())
    return {r[1]:r[2:] for r in rows if len(r)>2 and r[0]=='0'}

def vin_depth():
    attr = Path('/proc/ax_proc/vin/attr')
    if not attr.is_file():return None
    for line in attr.read_text().splitlines():
        r = line.split()
        if len(r) > 6 and r[:6] == ['0','1','1920','1080','1920','NV12']:
            return r[6]

def running_copy(rows):
    # Check the live process as well as the file on disk. Only this build
    # includes both the zero-depth VIN and the larger per-client ring.
    pid = int(rows['STARTED'][15])
    return known_copy() and os.readlink('/proc/%d/exe' % pid) == str(alternate)

def matches(rows):
    try:
        # Nonzero QP bounds distinguish a fully configured CVBR channel
        # from one running after a rejected AX_VENC_SetRcParam.
        return (rows[codec][:2] == ['1920', '1080'] and rows['NormalP'][0] == '50'
                and (codec != 'h265' or vin_depth() == '0')
                and rows['N/A'][6] == '8000' and int(rows['CVBR'][4]) > 0
                and int(rows['CVBR'][6]) > 0
                and int(rows['STARTED'][5]) == 0 and int(rows['STARTED'][6]) == 0)
    except (KeyError, IndexError, ValueError):
        return False

def stream_matches():
    # An advancing hardware channel is insufficient if the HTTP headers
    # are malformed or the wire payload doesn't start with AVC SPS / HEVC VPS.
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect('/run/kvmd/ustreamer.sock')
        sock.sendall(b'GET /stream HTTP/1.0\r\nHost: localhost\r\n\r\n')
        with http.client.HTTPResponse(sock) as response:
            response.begin()
            if response.status != 200:return False
            mime = response.headers.get_content_type()
            head = response.read(6)
            if codec == 'h265':
                return mime in ('video/h265', 'video/hevc') and head == b'\0\0\0\1\x40\x01'
            return mime == 'video/h264' and head[:4] == b'\0\0\0\1' and head[4] & 31 == 7

def report(check=False):
    installed = config.is_file() and config.read_text().startswith(marker)
    selected = codec if action == "apply" else current
    value = rate.read_text().strip() if rate.is_file() else ''
    mode = Path('/sys/bus/i2c/devices/0-0058/resolution').read_text().strip()
    rows = encoder()
    print("profile:", selected if installed else "absent", "bitrate override:",value or "auto",
          "receiver:",mode, "VIN queue depth:",vin_depth() or "unknown")
    for key in ('h264','h265','CVBR','VBR','CBR','N/A','NormalP','STARTED'):
        if key in rows:
            print(key, ' '.join(rows[key][:11]))
    if check:
        try:
            ok = (installed and selected == codec and value=='8000000' and mode.startswith('1920x1080@')
                  and matches(rows) and (codec != 'h265' or running_copy(rows)) and stream_matches())
            if ok:
                # The driver's counters can refresh as slowly as once per second.
                for _ in range(8):
                    time.sleep(0.3)
                    ok = int(encoder()['STARTED'][2]) > int(rows['STARTED'][2])
                    if ok:break
        except (KeyError, IndexError, ValueError, OSError, http.client.HTTPException):
            ok = False
        if not ok:
            sys.exit("profile not verified, check signal and encoder")
        print("verified:", codec, "1080p, CVBR 8000 kbps maximum, GOP 50, frames advancing, stream matches")
if action in ('status','verify'):
    report(action=='verify')
    sys.exit()
ver = Path('/etc/version').read_text().splitlines()
if 'RK_MODEL=RMQ1' not in ver or 'RK_VERSION=V1.8.7 release1' not in ver:
    sys.exit("unsupported firmware")
if config.is_symlink() or rate.is_symlink() or not rate.is_file():sys.exit("unexpected configuration paths")
if config.exists() and not config.read_text().startswith(marker):sys.exit("unmanaged override, refusing to replace")
if action=='restore' and not config.exists():sys.exit("no managed override")
old = config.read_bytes() if config.exists() else None
prior = rate.read_bytes()
if not re.fullmatch(rb'[0-9]{0,9}\n?',prior):sys.exit('unrecognized bitrate')
original = old.splitlines()[1][len(b'# original='):] if old else prior.hex().encode()
if not re.fullmatch(rb'(?:[0-9a-f]{2}){0,10}',original):sys.exit("unexpected backup")
values = dict(video_format=formats[codec], h264_bitrate=8000, h264_gop=50, zero_delay=True, venc_mode="smart")
flags = ['--venc-format','--h264-bitrate','--h264-gop','--zero-delay','--venc-mode']
drop = [k+'={'+v+'}' for k,v in zip(flags,values)]
fixed = [k+'='+str(v) for k,v in zip(flags,values.values())]
settings = dict(values, forever=True, h264_bitrate={'default':8000}, h264_gop={"default":50},cmd_remove=drop,cmd_append=fixed)
def merged():
    raw = subprocess.check_output(['kvmd', '-m'], timeout=40, stderr=subprocess.DEVNULL)
    return yaml.safe_load(raw)['kvmd']['streamer']

use_hevc = action == 'apply' and codec == 'h265'
previous = yaml.safe_load(old)['kvmd']['streamer'].get('cmd', [None])[0] if old else None
create = False
if use_hevc:
    if not Path('/sys/bus/i2c/devices/0-0058/resolution').read_text().strip().startswith('1920x1080@'):
        sys.exit("need an active 1080p source to validate the HEVC channel")
    data = bytearray(stock.read_bytes())
    if digest(data) != stock_hash:
        sys.exit("unknown RMQ1 streamer build, refusing HEVC override")
    # ARM A32: mov r2, #96 -> movw r2, #265 at the channel type assignment.
    data[0x23f44:0x23f48] = bytes.fromhex('092100e3')
    if any(Path('/tmp', name).exists() for name in ('cbr', 'vbr', 'avbr')):
        sys.exit("unexpected rate-control override")
    # This build lacks a case for its default CVBR (r9=5) in the HEVC
    # switch. Reuse the initialized CVBR attributes shared by both codecs.
    data[0x20f24:0x20f2c] = bytes.fromhex('050059e3 4601000a')  # cmp r9,#5; beq 0x21448
    data[0x21488:0x2148c] = bytes.fromhex('0f30a0e3')  # H.265 CVBR mode 15
    data[0x21498:0x2149c] = bytes.fromhex('b89084e5')  # keep 5 at attr+0xb8 via r9
    # At SetRcParam use the CVBR QP fields for both sizes. Otherwise
    # the HEVC path puts VBR quantizers in unrelated CVBR delta fields.
    data[0x21ef0:0x21ef8] = bytes.fromhex('2b00009a 000000ea')  # bls 0x21fa4; b 0x21efc
    # Serve the existing video/hevc headers when the FOURCC is HEVC.
    # The stock HTTP switch compares against dvsd and emits only a status line.
    data[0x2d6dc:0x2d6e4] = bytes.fromhex('482504e3 562344e3')  # r2 = 0x43564548
    # VIN feeds IVPS directly. Keeping three more NV12 frames for a
    # nonexistent user-space reader starves the common hardware pool.
    data[0x71220] = 0  # AX_VIN_CHN_ATTR_T.nDepth
    # The separate HTTP client ring holds compressed frames. A large IDR
    # can take ~200 ms to drain. At capacity the producer discards the
    # entire queue, losing references until the next IDR. No prebuffering.
    data[0x2e36c] = 24  # mov r0,#2 -> mov r0,#24 before us_ring_init
    if digest(data) != hevc_hash:
        sys.exit("unexpected HEVC build")
    if alternate.is_symlink() or (alternate.exists() and not known_copy()):
        sys.exit("unmanaged HEVC file, refusing to replace")
    create = not alternate.exists()
    cmd = merged()['cmd']
    if cmd[0] not in (str(stock), str(alternate)):
        sys.exit("unexpected streamer command")
    settings['cmd'] = [str(alternate), *cmd[1:]]
desired = (marker+'# original='+original.decode()+'\n'+yaml.safe_dump({'kvmd':{'streamer':settings}})).encode()
target = desired if action=='apply' else None
def write(data):
    if data is None:
        config.unlink(missing_ok=True)
    else:
        tmp=config.parent.parent/'.rmq1-stage'
        with tmp.open('xb') as f:f.write(data)
        os.replace(tmp,config)
def restart():
    subprocess.run(['/etc/init.d/S98kvmd','restart'],check=True,timeout=24)
needs_video = target and Path('/sys/bus/i2c/devices/0-0058/resolution').read_text().strip().startswith("1920x1080@")
def ready():
    first = None
    deadline = time.monotonic()+50
    while time.monotonic()<deadline:
        time.sleep(1)
        try:
            with socket.socket(socket.AF_UNIX) as sock:
                sock.settimeout(1)
                sock.connect('/run/kvmd/ustreamer.sock' if target else '/run/kvmd/kvmd.sock')
                if not needs_video:
                    return
                rows = encoder()
                if matches(rows) and (not use_hevc or running_copy(rows)):
                    count = int(rows["STARTED"][2])
                    if first is not None and count > first and count >= 30 and stream_matches():
                        return
                    first = count
        except (OSError, IndexError, ValueError, http.client.HTTPException):pass
    raise RuntimeError("no usable " + codec + " stream, reverting profile")
restarted=False
try:
    if create:
        with alternate.open('xb') as out:
            out.write(data)
            os.fchmod(out.fileno(), 0o700)
        if not known_copy():
            raise RuntimeError("HEVC copy verification failed")
    if old!=target:write(target)
    s = merged()
    if target and (s['cmd'][0] != str(alternate if use_hevc else stock)
                   or s.get('video_format') != formats[codec] or s['cmd_remove']!=drop or s['cmd_append']!=fixed or not all(arg in s['cmd'] for arg in drop)
                   or '-r 1920x1080' not in s['cmd'] or not s['forever']):
        raise RuntimeError('KVMD did not accept profile')
    rate.write_bytes(b'8000000' if target else bytes.fromhex(original.decode()))
    if old!=target or create:
        restarted=True
        restart()
        ready()
except BaseException:
    if old!=target:write(old)
    rate.write_bytes(prior)
    if restarted:restart()
    if create and previous != str(alternate) and known_copy():alternate.unlink()
    raise
if not use_hevc and known_copy():alternate.unlink()
report()
PY
