"""Veyra VGA1/VGA2/VGA3 auxiliary frames. Python 3.10+, optional native VGA2 codec."""
import argparse
import binascii
import ctypes
import math
import mmap
import os
from pathlib import Path
import socket
import struct
import subprocess
import tempfile
import time
import zlib
from dataclasses import dataclass, field, replace

META = struct.Struct("!4sBBHIIIQ6HffI")
PART = struct.Struct("!IHH")
HEADER = META.size + PART.size
CHUNK = 1140                 # a multiple of six; UDP payload is 1200 bytes
CELL = struct.Struct("<hhH")  # +X right, +Y down; B -> A in render pixels x16
ENTRY = struct.Struct("<4sIIIQ6HffQIII")
MAILBOX_MAGIC = b"VGM2"
SLOTS = 16
ASSEMBLY_SLOTS = 4  # bound incomplete UDP frames independently of mailbox history
MAX_W, MAX_H = 320, 180
SLOT_BYTES = ENTRY.size + MAX_W * MAX_H * CELL.size
ASSEMBLY_S = 0.050
CHANNEL = r"Local\VeyraAuxV1"
FLAG_CUT = 0x01
FLAG_MV_INVALID = 0x02  # Motion only. Forward the depth and original flags.
KNOWN_FLAGS = FLAG_CUT | FLAG_MV_INVALID
FLAG_HAS_LUMA_FP = 0x04
FLAG_HAS_SPARSE_BG = 0x08
VGA3_FLAGS = KNOWN_FLAGS | FLAG_HAS_LUMA_FP | FLAG_HAS_SPARSE_BG
WIRE_MAGIC = {1: b"VGA1", 2: b"VGA2", 3: b"VGA3"}
STRIP = struct.Struct("!II")
STRIP_ROWS = 32
VGA3 = struct.Struct("!HHI")
FP_BYTES, MAX_SPARSE, SPARSE_CELL_BYTES = 16 * 9, 4096, 9
MVEX = struct.Struct("<4sIQ8I4f")
assert HEADER == 60 and ENTRY.size == 64


def max_vga2_payload(gw, gh):
    return gw * gh * CELL.size + STRIP.size * ((gh + STRIP_ROWS - 1) // STRIP_ROWS)


def _lz4_bound(size):
    return size + size // 255 + 16


def max_vga3_payload(gw, gh, flags):
    size = VGA3.size + max_vga2_payload(gw, gh)
    if flags & FLAG_HAS_LUMA_FP:
        size += FP_BYTES
    if flags & FLAG_HAS_SPARSE_BG:
        size += STRIP.size + _lz4_bound(min(gw * gh, MAX_SPARSE) * SPARSE_CELL_BYTES)
    return size


def _load_vga2():
    if os.name != "nt":
        return None
    override = os.environ.get("VEYRA_VGA2_DLL")
    path = Path(override) if override else Path(__file__).with_name("vga2_decode.dll")
    try:
        dll = ctypes.CDLL(str(path.resolve()))
        dll.vga2_decode_strips.argtypes = [
            ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_uint32,
            ctypes.c_void_p, ctypes.c_size_t,
        ]
        dll.vga2_encode_strips.argtypes = [
            ctypes.c_char_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
            ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t),
        ]
        dll.vga2_decode_strips.restype = dll.vga2_encode_strips.restype = ctypes.c_int
        return dll
    except (OSError, AttributeError):
        return None


_VGA2 = _load_vga2()
DECODER = "native-dll" if _VGA2 is not None else "python"


def _vga2_grid_size(gw, gh):
    if not (0 < gw <= MAX_W and 0 < gh <= MAX_H):
        raise ValueError("Invalid VGA2 grid")
    return gw * gh * CELL.size


def _lz4_block(src, expected):
    """Decode one LZ4 block with no dictionary and an exact output length."""
    out = bytearray()
    pos = 0
    matched = False

    def length(base):
        nonlocal pos
        if base == 15:
            while True:
                if pos >= len(src):
                    raise ValueError("Truncated LZ4 length")
                extra = src[pos]
                pos += 1
                base += extra
                if extra != 255:
                    break
        return base

    while pos < len(src):
        token = src[pos]
        pos += 1
        literals = length(token >> 4)
        if literals > len(src) - pos or literals > expected - len(out):
            raise ValueError("LZ4 literal run exceeds strip")
        out.extend(src[pos:pos + literals])
        pos += literals
        if pos == len(src):
            if len(out) == expected and (not matched or literals >= 5):
                return out
            break
        if len(src) - pos < 2 or expected - len(out) < 12:
            raise ValueError("Invalid LZ4 match position")
        offset = src[pos] | (src[pos + 1] << 8)
        pos += 2
        match = length(token & 15) + 4
        if not 0 < offset <= len(out) or match > expected - len(out) - 5:
            raise ValueError("Invalid LZ4 match")
        start = len(out) - offset
        if match <= offset:
            out.extend(out[start:start + match])
        else:
            out.extend((out[start:] * ((match + offset - 1) // offset))[:match])
        matched = True
    raise ValueError("LZ4 output length mismatch")


def decode_vga2_python(src, gw, gh, *, zigzag=False):
    out = bytearray(_vga2_grid_size(gw, gh))
    src = memoryview(src)
    pos = 0
    for y in range(0, gh, STRIP_ROWS):
        rows = min(STRIP_ROWS, gh - y)
        cells = rows * gw
        if len(src) - pos < STRIP.size:
            raise ValueError("Truncated VGA2 strip header")
        raw, comp = STRIP.unpack_from(src, pos)
        pos += STRIP.size
        if raw != cells * CELL.size or comp >= raw or (comp or raw) > len(src) - pos:
            raise ValueError("Invalid VGA2 strip length")
        block = src[pos:pos + (comp or raw)]
        planes = _lz4_block(block, raw) if comp else block
        pos += comp or raw
        if zigzag:
            for b in range(0, CELL.size, 2):
                lo = planes[b*cells:(b+1)*cells]
                hi = planes[(b+1)*cells:(b+2)*cells]
                for row in range(rows):
                    dst = ((y + row) * gw) * CELL.size + b
                    value = 0
                    for i in range(row * gw, (row + 1) * gw):
                        code = lo[i] | hi[i] << 8
                        value = (value + ((code >> 1) ^ -(code & 1))) & 0xffff
                        out[dst:dst+2] = value.to_bytes(2, "little")
                        dst += CELL.size
        else:
            for b in range(CELL.size):
                plane = planes[b*cells:(b+1)*cells]
                for row in range(rows):
                    start = row * gw
                    dst = ((y + row) * gw) * CELL.size + b
                    value = 0
                    for delta in plane[start:start + gw]:
                        value ^= delta
                        out[dst] = value
                        dst += CELL.size
    if pos != len(src):
        raise ValueError("Trailing bytes after VGA2 strips")
    return out


def decode_vga2_native(src, gw, gh):
    out = bytearray(_vga2_grid_size(gw, gh))
    dst = (ctypes.c_uint8 * len(out)).from_buffer(out)
    rc = _VGA2.vga2_decode_strips(bytes(src), len(src), gw, gh, dst, len(out))
    if rc:
        raise ValueError(f"Invalid VGA2 payload (native error {rc})")
    return out


def decode_vga2(src, gw, gh):
    if _VGA2 is not None:
        return decode_vga2_native(src, gw, gh)
    return decode_vga2_python(src, gw, gh)


def encode_vga2(src, gw, gh):
    if len(src) != _vga2_grid_size(gw, gh):
        raise ValueError("Grid length mismatch")
    if _VGA2 is not None:
        dst = ctypes.create_string_buffer(max_vga2_payload(gw, gh))
        written = ctypes.c_size_t()
        rc = _VGA2.vga2_encode_strips(bytes(src), gw, gh, dst, len(dst), ctypes.byref(written))
        if rc:
            raise ValueError(f"VGA2 encode failed (native error {rc})")
        return dst[:written.value]

    # Raw planes are a valid VGA2 strip representation without the native encoder.
    wire = bytearray()
    for y in range(0, gh, STRIP_ROWS):
        rows = min(STRIP_ROWS, gh - y)
        cells = rows * gw
        planes = bytearray(cells * CELL.size)
        for b in range(CELL.size):
            for row in range(rows):
                start = ((y + row) * gw) * CELL.size + b
                dst = b * cells + row * gw
                previous = 0
                for value in src[start:start + gw*CELL.size:CELL.size]:
                    planes[dst] = value ^ previous
                    dst += 1
                    previous = value
        wire.extend(STRIP.pack(len(planes), 0))
        wire.extend(planes)
    return wire


def decode_vga3(src, gw, gh, flags):
    _vga2_grid_size(gw, gh)
    src = memoryview(src)
    if len(src) < VGA3.size or flags & ~VGA3_FLAGS:
        raise ValueError("Invalid VGA3 header")
    sub, count, primary_bytes = VGA3.unpack_from(src)
    fp_bytes = FP_BYTES if flags & FLAG_HAS_LUMA_FP else 0
    has_sparse = bool(flags & FLAG_HAS_SPARSE_BG)
    if (sub != (1 | (2 if fp_bytes else 0) | (4 if has_sparse else 0))
            or count > min(MAX_SPARSE, gw * gh) or bool(count) != has_sparse):
        raise ValueError("Inconsistent VGA3 sections")
    start = VGA3.size + fp_bytes
    end = start + primary_bytes
    if end > len(src) or primary_bytes > max_vga2_payload(gw, gh):
        raise ValueError("Truncated VGA3 primary grid")
    fp = bytes(src[VGA3.size:start]) if fp_bytes else None
    primary = decode_vga2_python(src[start:end], gw, gh, zigzag=True)
    if not count:
        if end != len(src):
            raise ValueError("Trailing VGA3 data")
        return primary, fp, ()
    if len(src) - end < STRIP.size:
        raise ValueError("Truncated VGA3 sparse header")
    raw, comp = STRIP.unpack_from(src, end)
    block = src[end + STRIP.size:]
    if raw != count * SPARSE_CELL_BYTES or comp > _lz4_bound(raw) or len(block) != (comp or raw):
        raise ValueError("Invalid VGA3 sparse length")
    planes = _lz4_block(block, raw) if comp else block
    index, sparse = 0, []
    for i in range(count):
        fields = tuple(planes[p*count + i] | planes[(p+1)*count + i] << 8 for p in range(0, 8, 2))
        delta, x, y, depth = fields
        index += delta
        mask = planes[8*count + i]
        if (i and not delta) or index >= gw * gh or mask & 0xf0:
            raise ValueError("Invalid VGA3 sparse index or mask")
        sparse.append((index, x if x < 32768 else x - 65536, y if y < 32768 else y - 65536, depth, mask))
    return primary, fp, tuple(sparse)


def encode_vga3(src, gw, gh, fp=None, sparse=()):
    if len(src) != _vga2_grid_size(gw, gh) or (fp is not None and len(fp) != FP_BYTES):
        raise ValueError("Invalid VGA3 primary or fingerprint length")
    if len(sparse) > min(MAX_SPARSE, gw * gh):
        raise ValueError("Too many VGA3 sparse entries")
    primary = bytearray()
    words = struct.Struct("<3H")
    for y in range(0, gh, STRIP_ROWS):
        rows = min(STRIP_ROWS, gh - y)
        cells = rows * gw
        planes = bytearray(cells * CELL.size)
        for row in range(rows):
            previous = [0, 0, 0]
            for x in range(gw):
                current = words.unpack_from(src, ((y+row)*gw+x)*CELL.size)
                i = row*gw+x
                for ch in range(3):
                    delta = (current[ch]-previous[ch]+32768) % 65536 - 32768
                    code = ((delta << 1) ^ (delta >> 15)) & 0xffff
                    planes[2*ch*cells+i] = code & 255
                    planes[(2*ch+1)*cells+i] = code >> 8
                previous = current
        primary.extend(STRIP.pack(len(planes), 0))
        primary.extend(planes)

    sub = 1 | (2 if fp is not None else 0) | (4 if sparse else 0)
    wire = bytearray(VGA3.pack(sub, len(sparse), len(primary)))
    wire.extend(fp or b"")
    wire.extend(primary)
    if sparse:
        n = len(sparse)
        planes = bytearray(n * SPARSE_CELL_BYTES)
        previous = 0
        for i, (index, x, y, depth, mask) in enumerate(sparse):
            if not ((previous + bool(i)) <= index < gw * gh and -32768 <= x <= 32767
                    and -32768 <= y <= 32767 and 0 <= depth <= 65535 and 0 <= mask <= 15):
                raise ValueError("Invalid VGA3 sparse entry")
            for ch, code in enumerate((index - previous, x & 0xffff, y & 0xffff, depth)):
                planes[2*ch*n+i] = code & 255
                planes[(2*ch+1)*n+i] = code >> 8
            planes[8*n+i] = mask
            previous = index
        wire.extend(STRIP.pack(len(planes), 0))
        wire.extend(planes)
    return wire


@dataclass(frozen=True)
class Frame:
    stream: int
    frame: int
    previous: int
    source_us: int
    render_w: int
    render_h: int
    display_w: int
    display_h: int
    grid_w: int
    grid_h: int
    near_m: float
    fov_y: float
    flags: int = 0
    version: int = 1
    wire_size: int | None = field(default=None, compare=False)
    luma_fp: bytes | None = field(default=None, compare=False)
    sparse: tuple = field(default=(), compare=False)

    @property
    def size(self):
        return self.grid_w*self.grid_h*CELL.size

    def valid(self):
        return (0 < self.stream <= 0xffffffff and 0 < self.frame <= 0xffffffff
                and self.previous == self.frame-1 and 0 < self.source_us < 2**64
                and self.flags in range((VGA3_FLAGS if self.version == 3 else KNOWN_FLAGS) + 1)
                and self.version in WIRE_MAGIC
                and 0 < self.grid_w <= min(self.render_w, MAX_W)
                and 0 < self.grid_h <= min(self.render_h, MAX_H)
                and max(self.render_w, self.render_h, self.display_w, self.display_h) <= 8192
                and self.display_w >= 192 and self.display_h >= 8
                and self.render_w * self.display_h == self.render_h * self.display_w
                and .001 <= self.near_m <= 10 and .1 <= self.fov_y <= 3.1)

    def valid_wire_size(self, size):
        if self.version == 1:
            return size == self.size
        if self.version == 3:
            return size is not None and VGA3.size <= size <= max_vga3_payload(self.grid_w, self.grid_h, self.flags)
        return size is not None and 0 < size <= max_vga2_payload(self.grid_w, self.grid_h)

    def metadata(self, wire_size=None):
        if not self.valid():
            raise ValueError("Unsupported frame geometry, identity, projection or flags")
        if wire_size is None:
            wire_size = self.size if self.version == 1 else self.wire_size
        if not self.valid_wire_size(wire_size):
            raise ValueError("Invalid wire payload length")
        return META.pack(WIRE_MAGIC[self.version], self.version, self.flags, HEADER, self.stream, self.frame,
                         self.previous, self.source_us, self.render_w, self.render_h,
                         self.display_w, self.display_h, self.grid_w, self.grid_h,
                         self.near_m, self.fov_y, wire_size)

    @classmethod
    def parse(cls, data):
        magic, version, flags, header, *values, size = META.unpack_from(data)
        if header != HEADER or WIRE_MAGIC.get(version) != magic:
            raise ValueError("Unknown wire layout")
        frame = cls(*values, flags, version, size if version != 1 else None)
        if not frame.valid() or not frame.valid_wire_size(size):
            raise ValueError("Inconsistent metadata")
        return frame


def packets(frame, payload):
    if len(payload) != frame.size:
        raise ValueError("Grid length mismatch")
    if frame.version == 2:
        payload = encode_vga2(payload, frame.grid_w, frame.grid_h)
    elif frame.version == 3:
        if (bool(frame.flags & FLAG_HAS_LUMA_FP) != (frame.luma_fp is not None)
                or bool(frame.flags & FLAG_HAS_SPARSE_BG) != bool(frame.sparse)):
            raise ValueError("VGA3 flags do not match side data")
        payload = encode_vga3(payload, frame.grid_w, frame.grid_h, frame.luma_fp, frame.sparse)
    meta = frame.metadata(len(payload))
    crc = zlib.crc32(payload, zlib.crc32(meta))
    count = (len(payload) + CHUNK-1)//CHUNK
    for i in range(count):
        yield meta + PART.pack(crc, i, count) + payload[i*CHUNK:(i+1)*CHUNK]


class Assembler:
    def __init__(self):
        self.pending = {}
        self.finished = {}
        self.rejected = 0
        self.expired = 0
        self.vga1 = self.vga2 = self.vga3 = self.wire_bytes = self.decode_ns = 0

    def retire(self, key, now):
        self.finished[key] = now
        if len(self.finished) > 64:
            del self.finished[next(iter(self.finished))]

    def expire(self, now):
        for key, item in list(self.pending.items()):
            if now-item[0] > ASSEMBLY_S:
                del self.pending[key]
                self.retire(key, now)
                self.expired += 1
        for key, when in list(self.finished.items()):
            if now-when > .25:
                del self.finished[key]

    def ingest(self, packet, now=None):
        now = time.monotonic() if now is None else now
        self.expire(now)
        if len(packet) <= HEADER or len(packet) > HEADER+CHUNK:
            self.rejected += 1
            return None
        try:
            frame = Frame.parse(packet)
        except (ValueError, struct.error):
            self.rejected += 1
            return None
        crc, index, count = PART.unpack_from(packet, META.size)
        key = (frame.stream, frame.frame)
        if key in self.finished:
            return None
        wire_size = frame.size if frame.version == 1 else frame.wire_size
        expected = (wire_size + CHUNK-1)//CHUNK
        body = memoryview(packet)[HEADER:]
        if count != expected or index >= count or len(body) != min(CHUNK, wire_size-index*CHUNK):
            self.rejected += 1
            return None
        meta = packet[:META.size]
        if key not in self.pending:
            if len(self.pending) == ASSEMBLY_SLOTS:
                oldest = next(iter(self.pending))
                del self.pending[oldest]
                self.retire(oldest, now)
                self.expired += 1
            self.pending[key] = (now, meta, crc, bytearray(wire_size), set())
        _, stored_meta, check, buf, seen = self.pending[key]
        offset = index*CHUNK
        if check != crc or stored_meta != meta or (index in seen and body != buf[offset:offset+len(body)]):
            del self.pending[key]
            self.retire(key, now)
            self.rejected += 1
            return None
        buf[offset:offset+len(body)] = body
        seen.add(index)
        if len(seen) != count:
            return None
        del self.pending[key]
        self.retire(key, now)
        if zlib.crc32(buf,zlib.crc32(meta)) != crc:
            self.rejected += 1
            return None
        if frame.version != 1:
            started = time.perf_counter_ns()
            try:
                if frame.version == 2:
                    buf = decode_vga2(buf, frame.grid_w, frame.grid_h)
                else:
                    buf, fp, sparse = decode_vga3(buf, frame.grid_w, frame.grid_h, frame.flags)
                    frame = replace(frame, luma_fp=fp, sparse=sparse)
            except ValueError:
                self.rejected += 1
                return None
            self.decode_ns += time.perf_counter_ns() - started
            if frame.version == 2:
                self.vga2 += 1
            else:
                self.vga3 += 1
        else:
            self.vga1 += 1
        self.wire_bytes += wire_size + count * HEADER
        return frame, buf


class Mailbox:
    def __init__(self, channel=CHANNEL):
        if os.name != "nt":
            raise OSError("Veyra shared memory requires Windows")
        from ctypes import wintypes as w
        self.win = ctypes.WinDLL("kernel32", use_last_error=True)
        qpc_arg = [ctypes.POINTER(ctypes.c_int64)]
        for name, args, ret in [
            ("CreateMutexW",[w.LPVOID,w.BOOL,w.LPCWSTR],w.HANDLE),
            ("ReleaseMutex",[w.HANDLE],w.BOOL),("WaitForSingleObject",[w.HANDLE,w.DWORD],w.DWORD),
            ("CloseHandle",[w.HANDLE],w.BOOL),
            ("QueryPerformanceCounter",qpc_arg,w.BOOL),("QueryPerformanceFrequency",qpc_arg,w.BOOL)]:
            api = getattr(self.win,name)
            api.argtypes, api.restype = args, ret
        frequency = ctypes.c_int64()
        if not self.win.QueryPerformanceFrequency(ctypes.byref(frequency)):
            raise ctypes.WinError(ctypes.get_last_error())
        self._qpc_frequency = frequency.value
        self.lock = self.win.CreateMutexW(None,False,channel+".Lock")
        if not self.lock:
            raise ctypes.WinError(ctypes.get_last_error())
        self.mem = mmap.mmap(-1, SLOTS*SLOT_BYTES, tagname=channel+".Frames")
        self.published = self.busy = 0
        self.latest = [None]*SLOTS

    def qpc_us(self):
        counter = ctypes.c_int64()
        if not self.win.QueryPerformanceCounter(ctypes.byref(counter)):
            raise ctypes.WinError(ctypes.get_last_error())
        return (counter.value * 1_000_000) // self._qpc_frequency

    def publish(self, f, data):
        slot = f.frame % SLOTS
        last = self.latest[slot]
        if last and last[0]==f.stream and f.frame<=last[1]:
            return False
        if len(data) != f.size or not f.valid():
            return False
        now = self.qpc_us()
        entry = ENTRY.pack(MAILBOX_MAGIC, f.stream, f.frame, f.previous, f.source_us,
                           f.render_w,f.render_h,f.display_w,f.display_h,f.grid_w,f.grid_h,
                           f.near_m,f.fov_y,now,f.flags & KNOWN_FLAGS,len(data),0)
        lockstate = self.win.WaitForSingleObject(self.lock, 5)
        if lockstate not in (0,0x80):
            self.busy += 1
            return False
        try:
            start = slot*SLOT_BYTES
            self.mem[start+ENTRY.size:start+ENTRY.size+len(data)] = data
            self.mem[start:start+ENTRY.size] = entry
            self.latest[slot] = f.stream, f.frame
            self.published += 1
        finally:
            self.win.ReleaseMutex(self.lock)
        return True

    def close(self):
        self.mem.close()
        self.win.CloseHandle(self.lock)


def marker_bytes(stream, frame):
    data = struct.pack("!2sII", b"VG", stream, frame)
    return data + struct.pack("!H",binascii.crc_hqx(data,0xffff))


def paint_marker(luma, stride, stream, frame, p010):
    bits = marker_bytes(stream,frame)
    for bit in range(96):
        high = bits[bit//8] & (1 << (7-bit%8))
        pixel = struct.pack("<H",(900 if high else 100)<<6) if p010 else bytes([225 if high else 25])
        x = (bit%48)*4*len(pixel)
        for y in range((bit//48)*4,(bit//48+1)*4):
            luma[y*stride+x:y*stride+x+4*len(pixel)] = pixel*4


def read_record(path):
    with Path(path).open("rb") as source:
        frame = Frame.parse(source.read(META.size))
        size = frame.size if frame.version == 1 else frame.wire_size
        data = source.read(size + 1)
        if len(data) != size:
            raise ValueError("Offline record length mismatch")
        if frame.version == 2:
            data = decode_vga2(data, frame.grid_w, frame.grid_h)
        elif frame.version == 3:
            data, fp, sparse = decode_vga3(data, frame.grid_w, frame.grid_h, frame.flags)
            frame = replace(frame, luma_fp=fp, sparse=sparse)
        return frame,data


def read_mvex(path, fps=40.0):
    if not math.isfinite(fps) or fps <= 0:
        raise ValueError("MVEX replay FPS must be positive and finite")
    with Path(path).open("rb") as source:
        header = source.read(MVEX.size)
        if len(header) != MVEX.size:
            raise ValueError("Truncated MVEX header")
        magic, version, seq, rw, rh, gw, gh, bad, _, _, cut, fov, *_ = MVEX.unpack(header)
        if (magic, version) != (b"MVEX", 1) or not 0 < seq <= 0xffffffff or cut not in (0, 1):
            raise ValueError("Invalid MVEX identity or flags")
        # Snapshots have no timestamp. Use the sequence at the replay source rate.
        source_us = max(1, round(seq * 1_000_000 / fps))
        flags = (FLAG_CUT if cut else 0) | (FLAG_MV_INVALID if bad >= 16 else 0)
        fov = fov if .1 <= fov <= 3.1 else 1.05
        frame = Frame(0x50353031, seq, seq-1, source_us, rw, rh, 2560, 1440,
                      gw, gh, .05, fov, flags, version=2)
        if not frame.valid():
            raise ValueError("Invalid MVEX geometry or timing")
        cells = gw * gh
        data = source.read(cells * 8 + 1)
        if len(data) != cells * 8:
            raise ValueError("MVEX grid length mismatch")
    # The final two bytes of each console cell contain luma and scan flags.
    raw = bytearray(frame.size)
    for b in range(CELL.size):
        raw[b::CELL.size] = data[b::8]
    return frame, raw


def transmit(sock, address, frame, data):
    for datagram in packets(frame,data):
        sock.sendto(datagram,address)


def replay(args, load_record=read_record):
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as sock:
        start = time.monotonic()
        origin = None
        for path in args.records:
            frame,data=load_record(path)
            if origin is None:
                origin=frame.source_us
            delay = start+(frame.source_us-origin)/1e6-time.monotonic()
            if delay>0:
                time.sleep(delay)
            transmit(sock,(args.to,args.port),frame,data)
    print(f"Sent {len(args.records)} sideband frames")


def replay_mvex(args):
    replay(args, lambda path: read_mvex(path, args.fps))


def stream_owned(producer, parent, address):
    parent.mkdir(parents=True,exist_ok=True)
    folder=Path(tempfile.mkdtemp(prefix="owned-live-",dir=parent)).resolve()
    preamble=struct.Struct("<4sIIQ")
    sent=0
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as tx, subprocess.Popen(
            [producer.resolve(),folder,"--pipe"],stdout=subprocess.PIPE) as child:
        try:
            while True:
                stamp=child.stdout.read(preamble.size)
                if not stamp: break
                magic,stream,frame,source_us=preamble.unpack(stamp)
                if magic!=b"OGF1": raise ValueError("Unknown owned-renderer record")
                meta=Frame(stream,frame,frame-1,source_us,192,108,384,216,64,36,.05,1.05)
                payload=child.stdout.read(meta.size)
                transmit(tx,address,meta,payload)
                sent+=1
            if child.wait(timeout=10)!=0: raise RuntimeError("owned renderer failed")
        finally:
            if child.poll() is None: child.kill()
    return sent,folder


def send_owned(args):
    count,folder=stream_owned(args.producer,args.work,(args.to,args.port))
    print(f"Sent {count} completed GPU grids live; matching source pictures: {folder}")


def receive_one(sock, allowed_peer, assembler, box):
    packet, peer = sock.recvfrom(65535)
    if allowed_peer not in ("any", "0.0.0.0") and peer[0] != allowed_peer:
        return False
    result = assembler.ingest(packet)
    return bool(result and box.publish(*result))


def receive(args):
    interval = getattr(args, "stats_interval", 2.0)
    assembler, box = Assembler(), Mailbox()
    try:
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as sock:
            sock.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,4*1024*1024)
            sock.bind((args.bind,args.port))
            sock.settimeout(min(interval, .25) if interval else .25)
            print(f"Receiving {sock.getsockname()} from {args.peer}; Ctrl+C stops",flush=True)
            last = time.monotonic()
            last_frames = last_vga2 = last_bytes = last_decode = 0
            while True:
                try:
                    receive_one(sock,args.peer,assembler,box)
                except socket.timeout:
                    assembler.expire(time.monotonic())
                now = time.monotonic()
                if interval and now-last >= interval:
                    compressed = assembler.vga2 + assembler.vga3
                    frames = assembler.vga1 + compressed
                    n = frames - last_frames
                    n2 = compressed - last_vga2
                    avg_wire = (assembler.wire_bytes - last_bytes) / n if n else 0
                    decode_ms = (assembler.decode_ns - last_decode) / n2 / 1e6 if n2 else 0
                    print(f"rx_fps={n/(now-last):.2f} published={box.published} "
                          f"vga1={assembler.vga1} vga2={assembler.vga2} vga3={assembler.vga3} avg_wire={avg_wire:.0f}B "
                          f"decode_ms={decode_ms:.3f} busy={box.busy} expired={assembler.expired} "
                          f"rejected={assembler.rejected} decoder={DECODER}", flush=True)
                    last = now
                    last_frames, last_vga2 = frames, compressed
                    last_bytes, last_decode = assembler.wire_bytes, assembler.decode_ns
    except KeyboardInterrupt:
        pass
    finally:
        print(f"published={box.published} busy={box.busy} expired={assembler.expired} rejected={assembler.rejected}")
        box.close()


def stats_interval(value):
    seconds = float(value)
    if not math.isfinite(seconds) or seconds < 0:
        raise argparse.ArgumentTypeError("stats interval must be finite and nonnegative")
    return seconds


def convert_dump(a):
    # mvview.comp v0.8: 1280x720 float4, decimated from 2560x1440.
    # Identity, FOV and time cannot be recovered from this headerless array.
    if a.dump.stat().st_size != 1280*720*16:
        raise ValueError("mvview v0.8 requires exactly 14745600 bytes")
    f=Frame(a.stream,a.frame,a.previous,a.source_us,2560,1440,2560,1440,
            a.grid_width,a.grid_height,.05,a.fov_y,a.flags)
    header=f.metadata()
    raw=a.dump.read_bytes()
    out=bytearray(f.size)
    for gy in range(f.grid_h):
        y=(2*gy+1)*720//(2*f.grid_h)
        for gx in range(f.grid_w):
            x=(2*gx+1)*1280//(2*f.grid_w)
            dx,dy,z=struct.unpack_from("<fff",raw,(y*1280+x)*16)
            if not all(math.isfinite(v) for v in (dx,dy,z)) or not 0<=z<=1 or not all(-32768<=round(v*16)<=32767 for v in (dx,dy)):
                raise ValueError(f"Unrepresentable source vector/depth at ({x},{y})")
            CELL.pack_into(out,(gy*f.grid_w+gx)*6,round(dx*16),round(dy*16),round(z*65535))
    a.out.write_bytes(header+out)
    print(f"{a.out}: {f.grid_w}x{f.grid_h} cells for offline replay")


def main():
    p=argparse.ArgumentParser(description=__doc__)
    s=p.add_subparsers(required=True)
    r=s.add_parser("receive",help="Windows UDP receiver for the patched Veyra")
    r.add_argument("--bind",default="127.0.0.1")
    r.add_argument("--peer",default="127.0.0.1",help="exact sender IPv4 address, or any")
    r.add_argument("--port",type=int,default=45941)
    r.add_argument("--stats-interval",type=stats_interval,default=2.0,help="seconds between stats, or 0 to disable")
    r.set_defaults(run=receive)
    r=s.add_parser("replay",help="send offline records to a receiver in source-time order")
    r.add_argument("records",nargs="+")
    r.add_argument("--to",default="127.0.0.1")
    r.add_argument("--port",type=int,default=45941)
    r.set_defaults(run=replay)
    r=s.add_parser("replay-mvex",help="replay PS5 MVEX snapshots as VGA2")
    r.add_argument("records",nargs="+",type=Path)
    r.add_argument("--to",default="127.0.0.1")
    r.add_argument("--port",type=int,default=45941)
    r.add_argument("--fps",type=float,default=40.0,help="source FPS for snapshot sequence timing")
    r.set_defaults(run=replay_mvex)
    r=s.add_parser("send-owned",help="stream completed GPU readbacks live from the included renderer")
    r.add_argument("--producer",type=Path,default=Path(__file__).with_name("owned_capture.exe"))
    r.add_argument("--work",type=Path,required=True)
    r.add_argument("--to",default="127.0.0.1")
    r.add_argument("--port",type=int,default=45941)
    r.set_defaults(run=send_owned)
    r=s.add_parser("convert-mvview",help="convert a local v0.8 float4 dump with known provenance")
    r.add_argument("dump",type=Path); r.add_argument("out",type=Path)
    for key in ("stream","frame","previous","source-us"):
        r.add_argument("--"+key,type=int,required=True)
    r.add_argument("--fov-y",type=float,required=True,help="known vertical field of view in radians")
    r.add_argument("--flags",type=int,choices=range(KNOWN_FLAGS + 1),default=0)
    r.add_argument("--grid-width",type=int,default=160); r.add_argument("--grid-height",type=int,default=90)
    r.set_defaults(run=convert_dump)
    args=p.parse_args()
    args.run(args)


if __name__ == "__main__":
    main()
