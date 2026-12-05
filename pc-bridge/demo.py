"""Replay an owned two-layer scene across real loopback UDP and D3D12 WARP."""
import argparse
import csv
import concurrent.futures
from dataclasses import replace
import os
from pathlib import Path
import socket
import subprocess
import time
import zlib

from bridge import Assembler, ENTRY, Frame, MAILBOX_MAGIC, Mailbox, SLOT_BYTES, SLOTS, packets, receive_one, stream_owned


def test_live_source(directory,binary):
    received={}
    class ObservedMailbox(Mailbox):
        def publish(self,frame,data):
            if not super().publish(frame,data):return False
            received[frame.frame]=(frame,zlib.crc32(data))
            return True
    box=ObservedMailbox(rf"Local\VeyraAuxV1.LiveTest.{os.getpid()}")
    try:
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as rx, concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            rx.bind(("127.0.0.1",0));rx.settimeout(.2)
            assembly=Assembler()
            source=pool.submit(stream_owned,binary/"owned_capture.exe",directory,rx.getsockname())
            deadline=time.monotonic()+15
            while len(received)<12 and time.monotonic()<deadline:
                try: receive_one(rx,"127.0.0.1",assembly,box)
                except socket.timeout:
                    if source.done():break
            sent,folder=source.result(timeout=5)
        with (folder/"frames.csv").open() as file:
            manifest=list(csv.DictReader(file))
        if len(manifest)!=12 or sorted(received)!=list(range(1,13)) or sent!=12:
            raise RuntimeError(f"live chain incomplete: sent={sent} published={len(received)}")
        for row in manifest:
            n=int(row["frame"]);f,crc=received[n]
            if (f.stream!=int(row["stream"]) or f.source_us!=int(row["source_us"])
                    or crc!=zlib.crc32((folder/f"{n}.cells").read_bytes())):
                raise RuntimeError("live network data disagrees with its source readback")
        print(f"PASS live D3D11 readback -> UDP -> mailbox: {sent}/12; source identity, time and grid verified")
    finally:box.close()


def run(args):
    directory=args.work.resolve()
    directory.mkdir(parents=True,exist_ok=True)
    binary=args.bin_dir.resolve()
    if args.live_source:
        test_live_source(directory,binary)
        return
    # Make a unique run directory; a dropped readback can never pick up an older file.
    import tempfile
    directory=Path(tempfile.mkdtemp(prefix="aux-run-",dir=directory))
    print(f"Fixture: {directory}",flush=True)
    subprocess.run([binary/"owned_capture.exe",directory],check=True,timeout=20)
    with (directory/"frames.csv").open() as file:
        data={int(row["frame"]):row for row in csv.DictReader(file)}
    if sorted(data)!=list(range(1,13)):
        raise RuntimeError("Renderer dropped a fixture; this truth test requires twelve source frames")
    channel=rf"Local\VeyraAuxV1.Test.{os.getpid()}"
    box=Mailbox(channel)
    mailbox=Assembler()
    env=os.environ.copy()
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as rx, socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as tx:
        rx.bind(("127.0.0.1",0)); rx.settimeout(2)
        reader=args.fsr_exe.resolve() if args.fsr_exe else binary/"pc_check.exe"
        p=subprocess.Popen([reader,directory,channel],stdin=subprocess.PIPE,
                           stdout=subprocess.PIPE,text=True,env=env)
        try:
            ready=p.stdout.readline().strip()
            if ready!=("READY FSR3" if args.fsr_exe else "READY D3D12 WARP"):
                raise RuntimeError(f"Receiver GPU failed to initialize: {ready}")
            print(ready)
            def deliver(n, mode="all", reverse=False, **overrides):
                row=data[n]
                f=Frame(int(row["stream"]),n,n-1,int(row["source_us"]),
                        192,108,384,216,64,36,.05,1.05)
                f=replace(f,**overrides)
                payload=(directory/f"{n}.cells").read_bytes()
                (directory/f"{n}.vga").write_bytes(f.metadata()+payload)
                parts=list(packets(f,payload))
                if reverse: parts.reverse()
                if mode=="missing": parts.pop()
                if mode=="corrupt":
                    altered=bytearray(parts[-1]); altered[-1]^=1; parts[-1]=bytes(altered)
                published=0
                started_us=box.qpc_us()
                for part in parts:
                    tx.sendto(part,rx.getsockname())
                    published+=receive_one(rx,"127.0.0.1",mailbox,box)
                if published!=(mode=="all"):
                    raise RuntimeError(f"Unexpected reassembly for frame {n}: {published}")
                if published:
                    header=ENTRY.unpack_from(box.mem,n%SLOTS*SLOT_BYTES)
                    if header[0]!=MAILBOX_MAGIC or not started_us<=header[13]<=box.qpc_us():
                        raise RuntimeError(f"Invalid VGM2 receipt timestamp for frame {n}")
            count=0
            def check(n, action, want, reason):
                nonlocal count
                p.stdin.write(f"{n} {action}\n");p.stdin.flush()
                result=p.stdout.readline().strip()
                prefix="EXTERNAL GPU-values=pass" if want else "FALLBACK"
                if not result.startswith(prefix):
                    raise RuntimeError(f"{reason}: wanted {prefix}, received {result}")
                print(f"  {n:2d}  {result:<35} {reason}")
                count+=1
            deliver(1); check(1,"reset",False,"first picture seeds history")
            if args.fsr_exe:
                for n in range(2,13):
                    deliver(n)
                    check(n,"normal",True,"real FSR 3.1 Prepare/Generate")
                p.stdin.write("quit\n"); p.stdin.flush()
                if p.wait(timeout=5)!=0:
                    raise RuntimeError("FSR probe failed")
                print("PASS 11 FSR dispatches; 9 midpoint comparisons in RGB10/PQ")
                return
            deliver(2,reverse=True); check(2,"normal",True,"reordered UDP; exact adjacent markers")
            check(2,"normal",False,"second HDMI copy of frame 2")
            check(2,"normal",False,"third HDMI copy of frame 2")
            deliver(3,mode="missing"); check(3,"normal",False,"one UDP fragment missing")
            deliver(4); check(4,"nv12",True,"valid next pair; NV12 marker and P010 identity agree")
            deliver(5); check(5,"busy",False,"upload slot still owned by GPU")
            check(5,"damage",False,"ambiguous optical marker")
            deliver(6); check(6,"normal",False,"previous picture identity is unknown")
            deliver(7,flags=1); check(7,"normal",False,"scene cut")
            deliver(8,mode="corrupt"); check(8,"normal",False,"body CRC mismatch")
            deliver(9); time.sleep(.46); check(9,"normal",False,"arrival expired on the PC clock")
            deliver(10,display_w=768,display_h=432); check(10,"normal",False,"capture extent disagrees")
            deliver(11,stream=(int(data[11]["stream"])^2)); check(11,"normal",False,"other session")
            deliver(12); check(12,"normal",True,"recovery and both depth surfaces")
            p.stdin.write("quit\n"); p.stdin.flush()
            if p.wait(timeout=5)!=0:
                raise RuntimeError("GPU probe failed")
            print(f"PASS {count} capture decisions; 3 external pairs, each checked at 4 texels for motion and depth")
        finally:
            if p.poll() is None:
                p.kill();p.wait()
            p.stdin.close();p.stdout.close()
            box.close()


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir",type=Path,default=Path(__file__).resolve().parent,
                        help="directory with owned_capture.exe and pc_check.exe")
    parser.add_argument("--work",required=True,type=Path,help="parent for a new run folder")
    mode=parser.add_mutually_exclusive_group()
    mode.add_argument("--fsr-exe",type=Path,help="optional vendor-runtime test executable")
    mode.add_argument("--live-source",action="store_true",help="publish completed GPU grids during rendering")
    run(parser.parse_args())
