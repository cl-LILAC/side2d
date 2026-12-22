"""Clients for the public MCP transport and SIDE2's native, big-endian local IPC."""
import contextlib
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile
import time

def u64(n): return struct.pack(">Q",n)
def u32(n): return struct.pack(">I",n)
def string(s):
    b=s.encode()
    return u32(len(b))+b

class Native:
    def __init__(self,sock,client_name="test"):
        import re
        proto=Path(__file__).resolve().parents[1]/"rust/crates/side2-proto/src/types.rs"
        block=proto.read_text().split("wire_messages! {",1)[1].split("}",1)[0]
        pairs=re.findall(r"(\d+)\s*=>\s*(\w+)",block)
        self.ops=[name for _,name in sorted(((int(i),n) for i,n in pairs))]
        self.sock=socket.socket(socket.AF_UNIX)
        self.sock.settimeout(4)
        self.sock.connect(str(sock))
        self.seq=0
        self.call("Hello",struct.pack(">H",1)+string(client_name),"Welcome")

    def exact(self,n):
        data=b""
        while len(data)<n:
            part=self.sock.recv(n-len(data))
            if not part: raise EOFError("native IPC disconnected")
            data+=part
        return data

    def call(self,op,data=b"",expect="Ack"):
        self.seq+=1
        body=struct.pack(">HQ",self.ops.index(op),self.seq)+data
        self.sock.sendall(u32(len(body))+body)
        while True:
            msg=self.exact(struct.unpack(">I",self.exact(4))[0])
            code,seq=struct.unpack(">HQ",msg[:10])
            if seq:
                assert seq==self.seq and self.ops[code]==expect,(op,self.ops[code],msg[10:100])
                return msg[10:]

    def select(self,bid,start,end,sid=0):
        self.call("EditorContext",u32(1)+string("editor")+u64(bid)+u64(sid)+u64(start)+u64(end))

    def prompt(self):
        for _ in range(200):
            data=self.call("PromptsRead",expect="PromptListing")
            if struct.unpack(">I",data[:4])[0]: return struct.unpack(">QQQQ",data[4:36])
            time.sleep(.005)
        raise AssertionError("missing pending question")

    def answer(self,stamp,req,choice,epoch=None):
        _,_,pid,e=stamp
        data=self.call("PromptAnswer",u64(pid)+u64(e if epoch is None else epoch)+string(req)+struct.pack(">i",choice),"PromptResult")
        n=struct.unpack(">I",data[16:20])[0]
        return data[20:20+n].decode(),struct.unpack(">i",data[20+n:24+n])[0]

class Bridge:
    def __init__(self,ctl,sock):
        env=dict(os.environ)
        env.pop("SIDE2_SESSION_ID",None)
        self.p=subprocess.Popen([ctl,"--socket",sock,"mcp"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,bufsize=0,env=env)
        self.seq=0
        self.buffer=b""
        self.notifications=[]
        self.bytes=0
        self.calls=0

    def send(self,method,params,notify=False):
        j={"jsonrpc":"2.0","method":method,"params":params}
        if not notify:
            self.seq+=1
            j["id"]=self.seq
        b=json.dumps(j,separators=(",",":"),ensure_ascii=False).encode()+b"\n"
        self.bytes+=len(b)
        self.p.stdin.write(b)
        return self.seq

    def packet(self):
        while b"\n" not in self.buffer:
            assert select.select([self.p.stdout],[],[],5)[0],"MCP reply timed out"
            part=os.read(self.p.stdout.fileno(),65536)
            if not part: raise EOFError("MCP bridge exited")
            self.buffer+=part
        line,self.buffer=self.buffer.split(b"\n",1)
        self.bytes+=len(line)+1
        return json.loads(line)

    def reply(self,seq):
        while True:
            p=self.packet()
            if "method" in p: self.notifications.append(p);continue
            assert p["id"]==seq and "error" not in p,p
            return p["result"]

    def request(self,method,params):
        return self.reply(self.send(method,params))

    def initialize(self):
        r=self.request("initialize",{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"fixture","version":"1"}})
        assert r["capabilities"]["tools"]["listChanged"]
        self.send("notifications/initialized",{},True)

    def tool(self,_name,**args):
        self.calls+=1
        return self.request("tools/call",{"name":_name,"arguments":args})

    def ask(self):
        return self.send("tools/call",{"name":"side2_ask_user","arguments":{"question":"Which implementation?","options":["First","Second","Third"]}})

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=5)
        self.p.stdout.close()

@contextlib.contextmanager
def instance(daemon,allow=False,*,home=None):
    daemon=Path(daemon).resolve()
    with tempfile.TemporaryDirectory(dir=".",prefix=".s2-mcp-") as tmp:
        root=Path(tmp).resolve()
        sock=root/"run/s"
        # No holder can reconnect after this temporary state tree is removed.
        cmd=[daemon,"--socket",sock,"--state-dir",root/"state","--no-holders"]
        if allow: cmd+=["--allow-mcp-terminal-read"]
        home=home or root
        env=dict(os.environ, HOME=str(home), XDG_CONFIG_HOME=str(home/".config"),
                 XDG_STATE_HOME=str(root/"xdg-state"), SIDE2_FLEET_FILE="/dev/null")
        proc=subprocess.Popen(cmd,cwd=root,env=env)
        try:
            for _ in range(200):
                if sock.exists(): break
                time.sleep(.005)
            ctl=daemon.with_name("side2ctl")
            m=Bridge(ctl,sock)
            n=Native(sock)
            try:
                m.initialize()
                yield root,sock,ctl,m,n,None
            finally:
                n.sock.close()
                m.close()
        finally:
            proc.terminate()
            proc.wait(timeout=5)
