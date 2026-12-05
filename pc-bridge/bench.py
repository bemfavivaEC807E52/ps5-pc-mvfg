"""Measure one-way host-loopback UDP reassembly/publication at 40 source fps."""
import argparse
import multiprocessing as mp
import os
import secrets
import socket
import statistics
import time

from bridge import Assembler, CELL, Frame, Mailbox, packets


def listener(pipe, channel, count):
    assembler=Assembler()
    box=Mailbox(channel)
    stamps={}
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as rx:
        rx.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,2*1024*1024)
        rx.bind(("127.0.0.1",0));rx.settimeout(.1)
        pipe.send(rx.getsockname())
        finish=time.monotonic()+count/40+1
        while len(stamps)<count and time.monotonic()<finish:
            try: packet=rx.recvfrom(65535)[0]
            except socket.timeout: continue
            item=assembler.ingest(packet)
            if item and box.publish(*item):
                # perf_counter_ns uses a common monotonic clock on Windows.
                stamps[item[0].frame]=time.perf_counter_ns()
    pipe.send((stamps,assembler.rejected,assembler.expired,box.busy))
    box.close();pipe.close()


def run(width,height,count):
    session=secrets.randbits(32) or 1
    raw=CELL.pack(-16,8,3277)*(width*height)
    # The absolute source clock is informational. Timing below uses one PC only.
    parent,child=mp.Pipe()
    worker=mp.Process(target=listener,args=(child,rf"Local\VeyraAuxV1.Bench.{os.getpid()}",count))
    worker.start();child.close()
    try:
        if not parent.poll(8): raise RuntimeError("receiver did not initialize")
        address=parent.recv();sent={}
        start=time.perf_counter()
        with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as tx:
            for n in range(1,count+1):
                delay=start+(n-1)/40-time.perf_counter()
                if delay>0: time.sleep(delay)
                sent[n]=time.perf_counter_ns()
                frame=Frame(session,n,n-1,sent[n]//1000,2560,1440,2560,1440,width,height,.05,1.05)
                for packet in packets(frame,raw): tx.sendto(packet,address)
        if not parent.poll(3):raise RuntimeError("receiver did not finish")
        received,rejected,expired,busy=parent.recv()
        worker.join(3)
        if not received or worker.exitcode!=0:raise RuntimeError("no usable result")
        latencies=sorted((value-sent[n])/1e6 for n,value in received.items())
        p95=latencies[(95*len(latencies)+99)//100-1]
        print(f"{width}x{height} @ 40 fps: sent={count} published={len(received)} "
              f"p50_ms={statistics.median(latencies):.3f} p95_ms={p95:.3f} "
              f"rejected={rejected} expired={expired} mailbox_busy={busy}")
        return len(received)==count
    finally:
        if worker.is_alive():worker.terminate();worker.join()
        parent.close()


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--grid",choices=["160x90","320x180"],default="160x90")
    p.add_argument("--frames",type=int,choices=range(2,2401),metavar="2..2400",default=120)
    a=p.parse_args();w,h=map(int,a.grid.split("x"))
    raise SystemExit(0 if run(w,h,a.frames) else 1)
