#!/usr/bin/env python3
"""TCP restart test: nc server+client restart while gateways stay up.
Usage: sudo python3 ftp_restart_test.py --bw 100 --rtt 100 --cycles 30"""
import os,sys,time,argparse,subprocess,threading,tempfile
from pathlib import Path
SD=Path(__file__).resolve().parent; IP=SD.parent/"ipacc-ng"/"ipacc-ng"; WS=SD/"fixtures"/"wan_sim.sh"

def R(c,**kw):
    kw['text']=True
    return subprocess.run(c,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,**kw)

I=lambda m:print(f"\033[0;32m[INFO]\033[0m {m}")
W=lambda m:print(f"\033[1;33m[WARN]\033[0m {m}")
E=lambda m:print(f"\033[0;31m[ERROR]\033[0m {m}")
H=lambda m:print(f"\n{'='*60}\n  {m}\n{'='*60}\n")

def cleanup():
    for s in ["TERM","KILL"]: R(["pkill",f"-{s}","ipacc-ng"])
    time.sleep(0.5)
    for n in ["fn_c","fn_s"]: R(["ip","netns","del",n])
    for d in ["fn-v0","fn-v1","fn-v0p","fn-v1p","fn-w0","fn-w1"]: R(["ip","link","del",d])

def setup(bw,rtt):
    for ns in ["fn_c","fn_s"]:
        R(["ip","netns","add",ns]); R(["ip","netns","exec",ns,"ip","link","set","lo","up"])
    for lan,peer in [("fn-v0","fn-v0p"),("fn-v1","fn-v1p")]:
        R(["ip","link","add",lan,"type","veth","peer","name",peer])
        R(["ip","link","set",lan,"up"]); R(["ethtool","-K",peer,"tx","off"])
    R(["ip","link","set","fn-v0p","netns","fn_c"])
    R(["ip","link","set","fn-v1p","netns","fn_s"])
    R(["ip","netns","exec","fn_c","ip","addr","add","10.250.0.1/24","dev","fn-v0p"])
    R(["ip","netns","exec","fn_c","ip","link","set","fn-v0p","up"])
    R(["ip","netns","exec","fn_s","ip","addr","add","10.250.0.2/24","dev","fn-v1p"])
    R(["ip","netns","exec","fn_s","ip","link","set","fn-v1p","up"])
    R(["ip","link","add","fn-w0","type","veth","peer","name","fn-w1"])
    R(["ip","link","set","fn-w0","up"]); R(["ip","link","set","fn-w1","up"])
    R(["ethtool","-K","fn-w0","tx","off"]); R(["ethtool","-K","fn-w1","tx","off"])
    for i in ("fn-w0","fn-w1"): R([str(WS),"setup",i,str(bw),str(rtt),"0","0"])
    return "fn_c","fn_s","fn-v0","fn-v1","10.250.0.1","10.250.0.2","fn-w0","fn-w1"

def write_cfg(p,lan,wan,bw,rtt,log):
    with open(p,'w') as f:
        f.write(f"lan={lan}\nwan={wan}\nio_mode=rawsock\n")
        f.write(f"wan_bandwidth={bw}\nwan_rtt={rtt}\n")
        f.write(f"log_level=info\nlog_file={log}\nmax_tcp_connections=128\n")

class GW:
    def __init__(s,cfg): s.cfg=cfg; s.p=None
    def start(s):
        s.p=subprocess.Popen([str(IP),"-f",s.cfg],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        return s._w()
    def _w(s,to=60):
        lf=None
        with open(s.cfg) as f:
            for ln in f:
                if ln.startswith("log_file"): lf=ln.split("=")[1].strip()
        if not lf: return True
        dl=time.monotonic()+to
        while time.monotonic()<dl:
            if s.p.poll() is not None: return False
            try:
                if "initialized successfully" in Path(lf).read_text(): return True
            except: pass
            time.sleep(0.2)
        return False
    def stop(s):
        if s.p:
            try: s.p.terminate()
            except: pass
            try: s.p.wait(timeout=3)
            except: s.p.kill();s.p.wait()

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--bw",type=int,default=100)
    ap.add_argument("--rtt",type=int,default=100)
    ap.add_argument("--cycles",type=int,default=30)
    ap.add_argument("--pause",type=float,default=1.0)
    ap.add_argument("--size",type=int,default=256,help="KB per transfer")
    args=ap.parse_args()

    H(f"TCP Restart: RTT={args.rtt}ms BW={args.bw}Mbps Cycles={args.cycles}")
    cleanup(); cn,sn,cl,sl,ci,si,w0,w1=setup(args.bw,args.rtt)
    td=tempfile.mkdtemp(prefix="ncr_")
    c1,c2=os.path.join(td,"g1.conf"),os.path.join(td,"g2.conf")
    l1,l2=os.path.join(td,"g1.log"),os.path.join(td,"g2.log")
    write_cfg(c1,cl,w0,args.bw,args.rtt,l1); write_cfg(c2,sl,w1,args.bw,args.rtt,l2)
    g1,g2=GW(c1),GW(c2)

    I("Starting gateways...")
    ok={}
    def _1(): ok["g1"]=g1.start()
    def _2(): ok["g2"]=g2.start()
    t1=threading.Thread(target=_1);t2=threading.Thread(target=_2)
    t1.start();t2.start();t1.join();t2.join()
    if not ok.get("g1"):E("gw1 fail");g2.stop();return 1
    if not ok.get("g2"):E("gw2 fail");g1.stop();return 1

    I("Waiting for ARP..."); time.sleep(2)
    pr=subprocess.run(["ip","netns","exec",cn,"ping","-c","3","-W","2",si],
                     stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=10)
    I("Ping OK" if pr.returncode==0 else f"Ping rc={pr.returncode}")

    port=2444; tf=f"/tmp/nc_tf_{port}"
    size_kb=args.size; sc=0;fc=0;cs=0

    for cy in range(1,args.cycles+1):
        H(f"Cycle {cy}/{args.cycles}")
        # Generate test file in server ns
        R(["ip","netns","exec",sn,"dd","if=/dev/urandom",f"of={tf}",
           "bs=1024",f"count={size_kb}"],timeout=10)

        # Start nc server (responds to one connection then exits)
        sp=subprocess.Popen(["ip","netns","exec",sn,"nc","-l","-p",str(port)],
                           stdin=open(tf,"rb"),stdout=subprocess.DEVNULL,
                           stderr=subprocess.DEVNULL)
        time.sleep(0.3)

        # Client: receive data
        of=f"/tmp/nc_out_{port}"
        try: os.remove(of)
        except: pass
        cp=subprocess.Popen(["ip","netns","exec",cn,"sh","-c",
                            f"nc -w 20 {si} {port} > {of}"],
                           stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        try: cp.wait(timeout=25)
        except subprocess.TimeoutExpired: cp.kill();cp.wait()

        # Kill server
        try: sp.terminate()
        except: pass
        try: sp.wait(timeout=2)
        except: sp.kill();sp.wait()

        # Check result
        rok=False
        try: rok=os.path.exists(of) and os.path.getsize(of)>=size_kb*1024
        except: pass
        try: os.remove(of)
        except: pass

        if rok: sc+=1;cs=0;I(f"Cycle {cy}: OK ({size_kb}KB)")
        else: fc+=1;cs+=1;W(f"Cycle {cy}: FAIL (c={cs})")
        if g1.p.poll() is not None:E("gw1 died!");break
        if g2.p.poll() is not None:E("gw2 died!");break
        if cs>=5:W("5+ fails");break
        time.sleep(args.pause)

    H(f"Summary: {sc}/{args.cycles} OK, {fc} failed")
    g1.stop();g2.stop();cleanup()
    return 0 if fc==0 else 1

if __name__=="__main__": sys.exit(main())
