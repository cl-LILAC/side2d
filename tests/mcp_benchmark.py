"""Historical editor benchmark for archive/cpp-daemon.

For the headless Rust daemon use terminal_benchmark.py.
"""
import struct
import subprocess
import sys
import time
from mcp_test_client import instance,string,u32,u64

def measure(daemon,disk):
    with instance(daemon) as (root,sock,ctl,m,n,script):
        path=root/"functions.txt"
        text="".join(f"fn value_{i:03d}() {{ return {i}; }}\n" for i in range(200))
        path.write_text(text)
        bid=int(subprocess.check_output([ctl,"--socket",sock,"buf-open",path]))
        # Both trials have the same pre-existing unsaved change OUTSIDE the target.
        n.call("BufferEdit",u64(bid)+u64(1)+u64(0)+u64(0)+string("// local\n")+u64(9),"BufferEditResult")
        target="return 100";replacement="return 101"
        start=text.index(target)+9
        n.select(bid,start,start+len(target))
        if disk:
            raw=path.read_bytes();updated=raw.replace(target.encode(),replacement.encode())
            path.write_bytes(updated);calls=2;size=len(raw)+len(updated)
        else:
            before=m.bytes
            read=m.tool("side2_read_buffer")["structuredContent"]
            assert read["text"]==target
            p=m.tool("side2_propose_edit",buffer_id=bid,base_rev=read["buffer_rev"],label="change function",hunks=[
                {"start_byte":start,"end_byte":start+len(target),"replacement_utf8":replacement}])
            assert not p["isError"];size=m.bytes-before;calls=2
        for _ in range(200):
            data=n.call("BufferListProposals",u64(bid),"ProposalListing")
            if struct.unpack(">I",data[8:12])[0]: break
            time.sleep(.005)
        assert struct.unpack(">I",data[8:12])[0]==1
        pid=struct.unpack(">Q",data[12:20])[0]
        label_len=struct.unpack(">I",data[20:24])[0]
        total=struct.unpack(">I",data[24+label_len:28+label_len])[0]
        assert total==(2 if disk else 1)
        # The disk reconciliation has an extra hunk removing the unsaved line.
        for i in range(total):
            n.call("BufferResolveHunk",u64(bid)+u64(pid)+u32(i)+bytes([i==total-1]))
        final=m.tool("side2_read_buffer",buffer_id=bid,start_byte=0,end_byte=len(text)+9)["structuredContent"]["text"]
        assert final=="// local\n"+text.replace(target,replacement)
        return calls,size,total

if __name__=="__main__":
    for mode in ("selection MCP","whole-file disk"):
        print(mode,*measure(sys.argv[1],mode=="whole-file disk"),sep=" | ")
