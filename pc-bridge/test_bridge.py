import argparse
import ctypes
import io
import math
import mmap
import os
import random
import socket
import statistics
from dataclasses import replace
import struct
import time
import unittest
from unittest.mock import patch
from pathlib import Path
import tempfile
import zlib

import bridge
from bridge import Assembler, CELL, CHUNK, ENTRY, Frame, HEADER, Mailbox, META, PART, SLOTS, SLOT_BYTES, convert_dump, packets, read_record

F=Frame(7,12,11,300000,2560,1440,2560,1440,33,11,.05,1.05)
DATA=CELL.pack(-37,28,5570)*(F.grid_w*F.grid_h)


class ProtocolTests(unittest.TestCase):
    @unittest.skipUnless(os.name == "nt", "Windows VGM2 shared memory")
    def test_mailbox_16_slot_wraparound(self):
        box = Mailbox(rf"Local\VeyraAuxV1.Test.Wrap.{os.getpid()}")
        try:
            self.assertEqual(SLOTS, 16)
            base = F.frame
            for n in range(base, base + SLOTS + 1):
                frame = replace(F, frame=n, previous=n-1, source_us=n*25000)
                data = CELL.pack(n, -n, 5570)*(F.grid_w*F.grid_h)
                self.assertTrue(box.publish(frame, data))
            for n in range(base + 1, base + SLOTS + 1):
                offset = n % SLOTS * SLOT_BYTES
                header = ENTRY.unpack_from(box.mem, offset)
                self.assertEqual(header[:4], (b"VGM2", F.stream, n, n-1))
                self.assertEqual(CELL.unpack_from(box.mem, offset + ENTRY.size), (n, -n, 5570))
            self.assertEqual((box.published, box.busy), (17, 0))
        finally:
            box.close()

    @unittest.skipUnless(os.name == "nt", "Windows VGM2 shared memory")
    def test_mailbox_400_ms_window(self):
        box = Mailbox(rf"Local\VeyraAuxV1.Test.Retention.{os.getpid()}")
        try:
            # A deterministic 40 Hz clock exercises the inclusive 400 ms cut-off.
            clock = 10_000_000
            box.qpc_us = lambda: clock
            for n in range(F.frame, F.frame + SLOTS):
                frame = replace(F, frame=n, previous=n-1, source_us=n*25000)
                self.assertTrue(box.publish(frame, DATA))
                clock += 25_000
            received = [ENTRY.unpack_from(box.mem, n*SLOT_BYTES)[13] for n in range(SLOTS)]
            self.assertEqual(sorted(clock - stamp for stamp in received), list(range(25_000, 400_001, 25_000)))
            self.assertEqual(sum(0 <= clock - stamp <= 400_000 for stamp in received), 16)
            self.assertEqual(sum(0 <= clock + 1 - stamp <= 400_000 for stamp in received), 15)
        finally:
            box.close()

    @unittest.skipUnless(os.name == "nt", "Windows VGM2 shared memory")
    def test_qpc_microseconds_and_vgm2_layout(self):
        box = Mailbox(rf"Local\VeyraAuxV1.Test.Qpc.{os.getpid()}")
        try:
            start = time.perf_counter_ns() // 1000
            self.assertTrue(box.publish(F, DATA))
            end = time.perf_counter_ns() // 1000
            slot = F.frame % SLOTS * SLOT_BYTES
            self.assertEqual(ENTRY.size, 64)
            self.assertEqual(box.mem[slot:slot+4], b"VGM2")
            received_us, = struct.unpack_from("<Q", box.mem, slot+44)
            self.assertLessEqual(start, received_us)
            self.assertLessEqual(received_us, end)

            # Fractional milliseconds survive the same conversion used by publish().
            base = box._qpc_frequency * 10
            ticks = base + box._qpc_frequency * 413 // 1_000_000

            def counter(out):
                ctypes.cast(out, ctypes.POINTER(ctypes.c_int64))[0] = ticks
                return True

            with patch.object(box.win, "QueryPerformanceCounter", side_effect=counter):
                self.assertEqual(box.qpc_us(), (ticks * 1_000_000) // box._qpc_frequency)
                self.assertIn(box.qpc_us() - 10_000_000, (412, 413))
        finally:
            box.close()

    def test_wire_sizes_and_known_values(self):
        p=list(packets(F,DATA))
        self.assertEqual((HEADER,len(p[0]),len(p)),(60,1200,2))
        self.assertEqual(struct.unpack_from("!I",p[0],8)[0],7)
        self.assertEqual(struct.unpack_from("<hhH",p[0],HEADER),(-37,28,5570))
        self.assertEqual(SLOT_BYTES,345664)

    def test_reorder_duplicate_and_crc(self):
        a=Assembler()
        first,last=packets(F,DATA)
        self.assertIsNone(a.ingest(last,1.001))
        self.assertIsNone(a.ingest(last,1.002))
        header,result=a.ingest(first,1.003)
        self.assertEqual(result,DATA)
        self.assertEqual(header.metadata(),F.metadata())
        self.assertIsNone(a.ingest(first,1.004))

    def test_bad_crc_and_conflicting_fragment(self):
        first,last=packets(F,DATA)
        damaged=bytearray(last); damaged[-1]^=1
        a=Assembler(); a.ingest(first);self.assertIsNone(a.ingest(damaged))
        self.assertEqual(a.rejected,1)
        b=Assembler();b.ingest(first);modified=bytearray(first);modified[-1]^=1
        self.assertIsNone(b.ingest(modified));self.assertIsNone(b.ingest(last))
        self.assertEqual(b.rejected,1)

    def test_invalid_metadata(self):
        for value in (replace(F,fov_y=math.nan),replace(F,near_m=math.inf),replace(F,grid_w=321),
                      replace(F,flags=4),replace(F,display_h=600),replace(F,previous=1),replace(F,stream=0)):
            with self.subTest(frame=value), self.assertRaises(ValueError):
                value.metadata()
        first,last=packets(F,DATA)
        for offset in (0,4,6,51):
            damaged=bytearray(first); damaged[offset]^=1
            a=Assembler();self.assertIsNone(a.ingest(damaged));self.assertEqual(a.rejected,1)

    def test_chunk_bounds_and_header_integrity(self):
        first,last=packets(F,DATA)
        for data in (first[:HEADER],first+b"X",last[:-1],b"",first[:META.size]+PART.pack(0,9,2)+first[HEADER:]):
            a=Assembler();self.assertIsNone(a.ingest(data)); self.assertEqual(a.rejected,1)
        # Change the timestamp consistently in every fragment without recomputing the CRC.
        a=Assembler()
        for data in (first,last):
            corrupt=bytearray(data);corrupt[27]^=1;self.assertIsNone(a.ingest(corrupt))
        self.assertEqual(a.rejected,1)

    def test_timeout_and_fixed_reassembly_budget(self):
        first,last=packets(F,DATA);a=Assembler()
        a.ingest(first,0);self.assertIsNone(a.ingest(last,.051));self.assertEqual(a.expired,1)
        for n in range(30,42):
            f=replace(F,frame=n,previous=n-1);a.ingest(next(packets(f,DATA)),.052)
        self.assertLessEqual(len(a.pending),4)

    def test_full_grid_fits_and_odd_last_cell(self):
        for x,y in ((1,1),(31,17),(320,180)):
            f=replace(F,grid_w=x,grid_h=y)
            raw=CELL.pack(-20,0,65535)*(x*y); pieces=list(packets(f,raw))
            a=Assembler();result=None
            for p in reversed(pieces): result=a.ingest(p,2)
            self.assertEqual(result[1],raw)

    def test_real_dump_layout_conversion(self):
        with self.subTest(layout="mvview v0.8"):
            parent=Path(os.environ.get("AUX_TEST_WORK","aux-test-work"))
            parent.mkdir(parents=True,exist_ok=True)
            root=Path(tempfile.mkdtemp(prefix="dump-format-",dir=parent));source=root/"mvview.bin"
            raw=bytearray(1280*720*16)
            # Center tap of a one-cell grid.
            struct.pack_into("<4f",raw,(360*1280+640)*16,-2.25,1.5,.25,.8)
            source.write_bytes(raw)
            a=argparse.Namespace(dump=source,out=root/"frame.vga",stream=8,frame=3,previous=2,source_us=60000,
                                 fov_y=1.1,flags=0,grid_width=1,grid_height=1)
            convert_dump(a); frame,payload=read_record(a.out)
            self.assertEqual(frame.render_w,2560)
            self.assertEqual(CELL.unpack(payload),(-36,24,16384))
            struct.pack_into("<f",raw,(360*1280+640)*16,float("nan"));source.write_bytes(raw)
            with self.assertRaises(ValueError): convert_dump(a)
            source.write_bytes(b"short")
            with self.assertRaises(ValueError): convert_dump(a)


SNAPSHOT = Path(__file__).resolve().parents[3] / "mvexport" / "snapshots" / "ps5-mvexport-02-670.bin"


class VGA2Tests(unittest.TestCase):
    def snapshot(self):
        if not SNAPSHOT.is_file():
            self.skipTest(f"PS5 snapshot missing: {SNAPSHOT}")
        return bridge.read_mvex(SNAPSHOT)

    def snapshot_bytes(self):
        # Read the console cells independently of read_mvex's byte-plane extraction.
        cells = SNAPSHOT.read_bytes()[64:]
        return b"".join(CELL.pack(mx, my, depth) for mx, my, depth, _ in struct.iter_unpack("<hhHH", cells))

    def require_native(self):
        self.assertIsNotNone(bridge._VGA2, "build vga2_decode.dll before running VGA2 native tests")

    def wire_packets(self, frame, wire):
        meta = frame.metadata(len(wire))
        crc = zlib.crc32(wire, zlib.crc32(meta))
        count = (len(wire) + CHUNK - 1) // CHUNK
        return [meta + PART.pack(crc, i, count) + wire[i*CHUNK:(i+1)*CHUNK] for i in range(count)]

    def test_native_python_parity_and_raw_strip(self):
        self.require_native()
        self.assertEqual(bridge.DECODER, "native-dll")
        for gw, gh in ((1, 1), (31, 17), (320, 180)):
            with self.subTest(grid=(gw, gh)):
                raw = b"".join(CELL.pack(i % 13 - 6, -(i % 17), i % 41) for i in range(gw * gh))
                wire = bridge.encode_vga2(raw, gw, gh)
                self.assertEqual(bridge.decode_vga2_native(wire, gw, gh), raw)
                self.assertEqual(bridge.decode_vga2_python(wire, gw, gh), raw)
                if gw > 1:
                    self.assertGreater(bridge.STRIP.unpack_from(wire)[1], 0)
        raw = random.Random(732).randbytes(31 * 17 * CELL.size)
        wire = bridge.encode_vga2(raw, 31, 17)
        self.assertEqual(bridge.STRIP.unpack_from(wire), (len(raw), 0))
        self.assertEqual(bridge.decode_vga2_native(wire, 31, 17), raw)
        self.assertEqual(bridge.decode_vga2_python(wire, 31, 17), raw)

    def test_snapshot_native_python_parity(self):
        f, raw = self.snapshot()
        self.require_native()
        self.assertEqual((f.frame, f.render_w, f.render_h, f.grid_w, f.grid_h), (670, 1984, 1116, 320, 180))
        self.assertEqual(raw, self.snapshot_bytes())
        wire = bridge.encode_vga2(raw, f.grid_w, f.grid_h)
        self.assertGreater(bridge.STRIP.unpack_from(wire)[1], 0)
        self.assertEqual(bridge.decode_vga2_native(wire, f.grid_w, f.grid_h), raw)
        self.assertEqual(bridge.decode_vga2_python(wire, f.grid_w, f.grid_h), raw)

    def test_reorder_duplicate_and_corrupt_crc(self):
        f = replace(F, version=2)
        raw = random.Random(1).randbytes(f.size)
        first, last = packets(f, raw)
        a = Assembler()
        self.assertIsNone(a.ingest(last, 1))
        self.assertIsNone(a.ingest(last, 1.001))
        decoded, cells = a.ingest(first, 1.002)
        self.assertEqual(decoded.version, 2)
        self.assertEqual(decoded.metadata(), first[:META.size])
        self.assertEqual(cells, raw)
        self.assertIsNone(a.ingest(first, 1.003))
        self.assertEqual((a.vga1, a.vga2, a.wire_bytes, a.rejected), (0, 1, len(first) + len(last), 0))

        a = Assembler()
        self.assertIsNone(a.ingest(first))
        corrupt = last[:-1] + bytes([last[-1] ^ 1])
        self.assertIsNone(a.ingest(corrupt))
        self.assertEqual((a.vga2, a.rejected), (0, 1))

    def test_bad_strip_payloads_with_valid_crc(self):
        self.require_native()
        f = replace(F, grid_w=2, grid_h=2, version=2)
        raw_len = f.size
        cases = {
            "truncated header": b"\0" * 7,
            "truncated raw strip": bridge.STRIP.pack(raw_len, 0) + bytes(raw_len - 1),
            "wrong raw length": bridge.STRIP.pack(raw_len - 1, 0) + bytes(raw_len - 1),
            "truncated compressed strip": bridge.STRIP.pack(raw_len, 7) + b"\0" * 6,
            "oversized compressed strip": bridge.STRIP.pack(raw_len, raw_len + 1) + bytes(raw_len - 1),
            "invalid LZ4 match": bridge.STRIP.pack(raw_len, 9) + b"\x0f\x01\x00\x00\x40abcd",
            "zero LZ4 match distance": bridge.STRIP.pack(raw_len, 10) + b"\x1e\x00\x00\x00\x50ABCDE",
            "wrong LZ4 output length": bridge.STRIP.pack(raw_len, 3) + b"\x20ab",
        }
        padded_frame = replace(f, grid_h=33)
        wire = bridge.encode_vga2(bytes(padded_frame.size), padded_frame.grid_w, padded_frame.grid_h)
        for decoder in (bridge.decode_vga2_native, bridge.decode_vga2_python):
            with patch.object(bridge, "decode_vga2", decoder):
                for label, payload in cases.items():
                    with self.subTest(case=label, decoder=decoder.__name__):
                        a = Assembler()
                        for packet in self.wire_packets(f, payload):
                            self.assertIsNone(a.ingest(packet))
                        self.assertEqual((a.vga2, a.rejected), (0, 1))
                a = Assembler()
                for packet in self.wire_packets(padded_frame, wire + b"X"):
                    self.assertIsNone(a.ingest(packet))
                self.assertEqual((a.vga2, a.rejected), (0, 1))

    def test_wire_size_bounds_and_python_fallback(self):
        f = replace(F, version=2)
        raw = CELL.pack(234, -125, 1548) * (f.grid_w * f.grid_h)
        with patch.object(bridge, "_VGA2", None):
            datagrams = list(packets(f, raw))
            self.assertEqual(Frame.parse(datagrams[0]).wire_size, bridge.max_vga2_payload(f.grid_w, f.grid_h))
            a = Assembler()
            for pkt in datagrams:
                result = a.ingest(pkt)
            self.assertEqual(result[1], raw)
        for size in (0, bridge.max_vga2_payload(f.grid_w, f.grid_h) + 1):
            bad = bytearray(datagrams[0])
            struct.pack_into("!I", bad, META.size - 4, size)
            a = Assembler()
            self.assertIsNone(a.ingest(bad))
            self.assertEqual(a.rejected, 1)

    def test_vga2_offline_record(self):
        f = replace(F, version=2)
        wire = bridge.encode_vga2(DATA, f.grid_w, f.grid_h)
        exact = f.metadata(len(wire)) + wire
        with patch.object(Path, "open", return_value=io.BytesIO(exact)):
            decoded, raw = read_record("sample.vga")
        self.assertEqual(decoded.metadata(), exact[:META.size])
        self.assertEqual(raw, DATA)

    def test_loopback_snapshot_to_windows_mailbox(self):
        f, raw = self.snapshot()
        self.require_native()
        channel = rf"Local\VeyraAuxV1.Test.{os.getpid()}.{time.monotonic_ns()}"
        box = bridge.Mailbox(channel)
        assembly = Assembler()
        try:
            with (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as rx,
                  socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as tx):
                rx.bind(("127.0.0.1", 0))
                rx.settimeout(1)
                tx.sendto(next(packets(f, raw)), rx.getsockname())
                self.assertFalse(bridge.receive_one(rx, "127.0.0.2", assembly, box))
                self.assertFalse(assembly.pending)
                for datagram in reversed(list(packets(f, raw))):
                    tx.sendto(datagram, rx.getsockname())
                    bridge.receive_one(rx, "127.0.0.1", assembly, box)
                self.assertEqual((box.published, assembly.vga2, assembly.rejected, assembly.expired), (1, 1, 0, 0))

            start = f.frame % bridge.SLOTS * SLOT_BYTES
            with mmap.mmap(-1, bridge.SLOTS * SLOT_BYTES, tagname=channel + ".Frames",
                           access=mmap.ACCESS_READ) as reader:
                header = bridge.ENTRY.unpack_from(reader, start)
                self.assertEqual(header[:11], (b"VGM2", f.stream, 670, 669, f.source_us, 1984, 1116, 2560, 1440, 320, 180))
                self.assertAlmostEqual(header[11], f.near_m)
                self.assertAlmostEqual(header[12], f.fov_y)
                self.assertGreater(header[13], 0)
                self.assertEqual(header[14:], (0, 345600, 0))
                payload_at = start + bridge.ENTRY.size
                self.assertEqual(reader[payload_at:payload_at + f.size], self.snapshot_bytes())
        finally:
            box.close()

    def test_flagged_vga2_burst_preserves_mailbox_depth_and_flags(self):
        self.require_native()
        f = replace(F, grid_w=320, grid_h=180, version=2)
        cells = f.grid_w * f.grid_h
        # 60% clamped motion, independent 16-bit depth on every cell.
        raw = b"".join(CELL.pack(32767 if i % 5 < 3 else 16,
                                 -32767 if i % 5 < 3 else -24, i % 1024)
                       for i in range(cells))
        clean = CELL.pack(16, -24, 256) * cells
        channel = rf"Local\VeyraAuxV1.Test.Burst.{os.getpid()}.{time.monotonic_ns()}"
        box = bridge.Mailbox(channel)
        assembly = Assembler()
        try:
            with (socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as rx,
                  socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as tx,
                  mmap.mmap(-1, bridge.SLOTS * SLOT_BYTES, tagname=channel + ".Frames",
                            access=mmap.ACCESS_READ) as reader):
                rx.bind(("127.0.0.1", 0))
                rx.settimeout(2)
                # More than three seconds of source-time motion corruption
                # bracketed by clean frames. Use 25 ms source timestamps.
                flags = [0] + [bridge.FLAG_MV_INVALID] * 124 + [0, bridge.KNOWN_FLAGS]
                for i, flag in enumerate(flags):
                    frame = replace(f, frame=f.frame+i, previous=f.previous+i,
                                    source_us=f.source_us+i*25000, flags=flag)
                    payload = raw if flag & bridge.FLAG_MV_INVALID else clean
                    count = 0
                    for datagram in packets(frame, payload):
                        self.assertEqual(tx.sendto(datagram, rx.getsockname()), len(datagram))
                        count += bridge.receive_one(rx, "127.0.0.1", assembly, box)
                    self.assertEqual(count, 1, f"VGA2 publish at frame {frame.frame}")
                    start = frame.frame % bridge.SLOTS * SLOT_BYTES
                    header = bridge.ENTRY.unpack_from(reader, start)
                    self.assertEqual((header[0], header[2], header[14], header[15]),
                                     (b"VGM2", frame.frame, flag, len(payload)))
                    start += bridge.ENTRY.size
                    self.assertEqual(reader[start:start+len(payload)], payload)
                self.assertEqual((box.published, assembly.vga2, box.busy, assembly.expired, assembly.rejected),
                                 (len(flags), len(flags), 0, 0, 0))
        finally:
            box.close()

    def test_snapshot_40_frame_decode_timing(self):
        f, raw = self.snapshot()
        self.require_native()
        wire = bridge.encode_vga2(raw, f.grid_w, f.grid_h)
        for name, decoder in (("native-dll", bridge.decode_vga2_native), ("python", bridge.decode_vga2_python)):
            samples = []
            for _ in range(40):
                start = time.perf_counter_ns()
                result = decoder(wire, f.grid_w, f.grid_h)
                samples.append((time.perf_counter_ns() - start) / 1e6)
                self.assertEqual(result, raw)
            p95 = sorted(samples)[math.ceil(.95 * len(samples)) - 1]
            print(f"VGA2 {name} 40 x 320x180 (MVEX 02-670): median={statistics.median(samples):.3f} ms "
                  f"p95={p95:.3f} ms wire={len(wire)} B", flush=True)


class VGA3Tests(unittest.TestCase):
    def test_vga3_assembly_and_sidecars(self):
        fingerprint = bytes((i * 13) & 255 for i in range(bridge.FP_BYTES))
        sparse = ((0, -32768, 32767, 0, 1), (100, 8, -11, 9000, 5))
        flags = bridge.FLAG_HAS_LUMA_FP | bridge.FLAG_HAS_SPARSE_BG | bridge.FLAG_MV_INVALID
        frame = replace(F, version=3, flags=flags, luma_fp=fingerprint, sparse=sparse)
        data = b"".join(CELL.pack(32766 if i & 1 else -32767, i - 64, i * 173)
                        for i in range(F.grid_w * F.grid_h))
        fragments = list(packets(frame, data))
        assembler = Assembler()
        result = None
        for packet in reversed(fragments):
            result = assembler.ingest(packet, 1) or result
        received, decoded = result
        self.assertEqual(received.metadata(), frame.metadata(received.wire_size))
        self.assertEqual(decoded, data)
        self.assertEqual((received.luma_fp, received.sparse), (fingerprint, sparse))
        self.assertEqual((assembler.vga1, assembler.vga2, assembler.vga3), (0, 0, 1))

    def test_vga3_rejects_invalid_sections_and_keeps_legacy_flag_validation(self):
        wire = bridge.encode_vga3(DATA, F.grid_w, F.grid_h, sparse=((1, 0, 0, 2, 4),))
        for bad in (wire[:-1], wire + b"\0", bytes(wire[:-1]) + b"\x80"):
            with self.assertRaises(ValueError):
                bridge.decode_vga3(bad, F.grid_w, F.grid_h, bridge.FLAG_HAS_SPARSE_BG)
        with self.assertRaises(ValueError):
            bridge.decode_vga3(wire, F.grid_w, F.grid_h, 0)
        self.assertFalse(replace(F, flags=bridge.FLAG_HAS_SPARSE_BG).valid())
        self.assertFalse(replace(F, flags=bridge.FLAG_HAS_LUMA_FP, version=2).valid())


if __name__=="__main__":
    unittest.main()
