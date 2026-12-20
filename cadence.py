"""Read-only Comet Q pipeline audit. Run on the device with python3 -B -."""

import collections
import http.client
import itertools
import json
import re
import socket
import sys
import threading
import time
from pathlib import Path

PROC = Path("/proc/ax_proc")
SOCKET = "/run/kvmd/ustreamer.sock"
SIGNAL = Path("/sys/bus/i2c/devices/0-0058/resolution")


def lines(path):
    return (PROC / path).read_text().splitlines()


def row(table, columns, prefix):
    """Select one Axera statistics row by its header and channel identifiers."""
    for header, values in itertools.pairwise(table):
        names = header.split()
        data = values.split()
        if names[: len(columns)] == columns and data[: len(prefix)] == prefix:
            return dict(zip(names, data))
    raise RuntimeError(
        f"missing {columns} for {prefix}, check the signal and driver version"
    )


def counters():
    vin = lines("vin/statistics")
    dev = row(vin, ["Dev", "OutFrmCnt"], ["0"])
    ife = row(vin, ["Pipe", "ChnId", "InFrmCnt"], ["0", "0"])
    tdp = row(lines("ivps"), ["[GrpId", "ChnId", "Engine"], ["0", "-", "TDP"])
    venc = lines("venc")
    running = row(venc, ["ID", "ChnStat"], ["0", "STARTED"])
    video = row(venc, ["ID", "Type", "wSrc"], ["0"])
    fmt = [video[key] for key in ("Type", "wSrc", "hSrc")]
    return (fmt, running["PID"]), {
        "vin": int(dev["OutFrmCnt"]),
        "vin_drop": int(dev["OutFrmDrop"]),
        "vin_sequence": int(dev["OutSeqNum"]),
        "ife": int(ife["OutFrmCnt"]),
        "ife_sequence": int(ife["OutSeqNum"]),
        "ivps_in": int(tdp["InFrmCnt"]),
        "ivps_out": int(tdp["OutFrmCnt"]),
        "ivps_block_miss": int(tdp["BlkMiss"]),
        "venc_in": int(running["FrmRecv"]),
        "encoded": int(running["FrmEnc"]),
        "venc_drop": int(running["FrmDrop"]),
        "duplicate": int(running["FrmDup"]),
        "enc_fail": int(running["EncFail"]),
        "mismatch": int(running["MissMatch"]),
        "stream_get": int(running["StrmGet"]),
        "stream_release": int(running["StrmRls"]),
        "reencode": int(running["ReEncCnt"]),
        "drop_count": int(running["DropCnt"]),
        "block_fail": int(running["BlkFail"]),
    }


def buffers():
    rows = [
        l.split() for l in lines("pool") if "anonymous" in l and l.split()[1] == "1"
    ]
    if not rows:
        raise RuntimeError("No common pool")
    return sum(int(q[7]) for q in rows), sum(int(q[8]) for q in rows)


class Stream:
    # One count per first slice of an HEVC layer-zero picture. Keep only
    # the suffix needed to find a start code split across two socket reads.
    pattern = re.compile(rb"\x00\x00\x01[\x00-\x3f]\x01[\x80-\xff]")

    def __init__(self):
        self.count = 0
        self.last_idr = None
        self.intervals = collections.Counter()
        self.error = None
        self.tail = b""
        self.done = threading.Event()

    def feed(self, chunk):
        data = self.tail + chunk
        for picture in self.pattern.finditer(data):
            if picture[0][3] >> 1 in (19, 20):
                if self.last_idr is not None:
                    self.intervals[self.count - self.last_idr] += 1
                self.last_idr = self.count
            self.count += 1
        self.tail = data[-5:]

    def read(self):
        try:
            with socket.socket(socket.AF_UNIX) as s:
                s.settimeout(5)
                s.connect(SOCKET)
                s.sendall(b"GET /stream HTTP/1.0\r\nHost: localhost\r\n\r\n")
                with http.client.HTTPResponse(s) as r:
                    r.begin()
                    if r.status != 200 or r.headers.get_content_type() not in (
                        "video/hevc",
                        "video/h265",
                    ):
                        raise RuntimeError("unexpected HEVC response")
                    while not self.done.is_set():
                        chunk = r.read1(65536)
                        if not chunk:
                            raise EOFError("stream closed")
                        self.feed(chunk)
        except (OSError, EOFError, http.client.HTTPException, RuntimeError) as e:
            self.error = repr(e)


def sample(seconds, active):
    if "RK_MODEL=RMQ1" not in Path("/etc/version").read_text().splitlines():
        sys.exit("unsupported device")
    mode = SIGNAL.read_text().strip()
    if not re.match(r"\d+x\d+@", mode):
        sys.exit("No active signal")
    (video, _), _first = counters()
    if active and video[0] != "h265":
        sys.exit("Socket picture counting requires HEVC. Use counters mode for AVC.")
    stream = Stream()
    if active:
        threading.Thread(target=stream.read, daemon=True).start()
        # Exclude the replayed IDR on connect and let the local reader warm up.
        time.sleep(4)
        if stream.error or not stream.count:
            sys.exit(stream.error or "no live pictures")
    ident, first = counters()
    channel = row(lines("vin/attr"), ["Chn", "Enable", "Width"], ["0", "1"])
    total, _ = buffers()
    start = time.monotonic()
    initial = stream.count
    initial_intervals = stream.intervals.copy()
    samples = collections.Counter()
    check_at = start
    while time.monotonic() - start < seconds:
        if time.monotonic() >= check_at:
            if SIGNAL.read_text().strip() != mode or stream.error:
                sys.exit("Signal or stream interrupted, discard sample")
            check_at = time.monotonic() + 0.5
        size, free = buffers()
        if size != total:
            sys.exit("pool changed during sampling")
        samples[free] += 1
        time.sleep(0.05)
    end = time.monotonic()
    pictures = stream.count - initial
    intervals = stream.intervals - initial_intervals
    final, last = counters()
    stream.done.set()
    if stream.error:
        sys.exit(stream.error)
    delta = {k: last[k] - v for k, v in first.items()}
    if ident != final or min(delta.values()) < 0 or not delta["vin"]:
        sys.exit("inactive or restarted pipeline, discard sample")
    duration = end - start
    rates = {
        k: round(delta[k] / duration, 2)
        for k in (
            "vin",
            "ife",
            "ivps_in",
            "ivps_out",
            "venc_in",
            "encoded",
            "stream_get",
        )
    }
    if active:
        rates["socket"] = round(pictures / duration, 2)
    return {
        "format": ident[0],
        "seconds": round(duration, 3),
        "fps": rates,
        "counts": delta,
        "vin_queue_depth": int(channel["Depth"]),
        "ife_sequence_gaps": delta["ife_sequence"] - delta["ife"],
        "socket_pictures": pictures if active else None,
        "socket_gop_histogram": dict(sorted(intervals.items())) if active else None,
        "common_buffers": total,
        "free_samples": dict(sorted(samples.items())),
    }


if __name__ == "__main__":
    mode = sys.argv[1] if len(sys.argv) > 1 else "counters"
    seconds = int(sys.argv[2]) if len(sys.argv) > 2 else 20
    if mode not in ("counters", "stream") or not 5 <= seconds <= 300:
        sys.exit("usage: python3 -B - [counters|stream] [5..300] < cadence.py")
    try:
        print(json.dumps(sample(seconds, mode == "stream")))
    except (OSError, RuntimeError, ValueError, KeyError) as error:
        sys.exit(f"Discard sample. {error}")
