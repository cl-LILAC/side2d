import subprocess
import sys
from mcp_test_client import Bridge,Native,instance,string,u32,u64

def run(daemon):
    with instance(daemon) as (root,sock,ctl,m,n,script):
        import json
        packet={"jsonrpc":"2.0","id":7,"method":"ping"}
        piped=subprocess.run([ctl,"--socket",sock,"mcp"],input=json.dumps(packet)+"\n",text=True,capture_output=True,timeout=5,check=True)
        assert json.loads(piped.stdout)["id"]==7
        names={t["name"] for t in m.request("tools/list",{})["tools"]}
        assert names=={"side2_read_buffer","side2_propose_edit","side2_workspace_context","side2_navigate","side2_ask_user","side2_annotate","side2_terminal_read","side2_list_terminals","side2_terminal_send","side2_register_session","list_buffers"},names
        path=root/"source.txt"
        path.write_text("zero\nαβfunction\n")
        bid=int(subprocess.check_output([ctl,"--socket",sock,"buf-open",path]))
        n.select(bid,5,9)
        read=m.tool("side2_read_buffer")["structuredContent"]
        assert read["text"]=="αβ" and read["selection"]=={"start_byte":5,"end_byte":9}
        assert m.tool("list_buffers")["structuredContent"]["buffers"][0]["path"]==str(path)
        p=m.tool("side2_propose_edit",buffer_id=bid,base_rev=read["buffer_rev"],label="rename",hunks=[{"start_byte":5,"end_byte":9,"replacement_utf8":"ok"}])["structuredContent"]
        assert p["hunks"]==1
        assert m.tool("side2_workspace_context")["structuredContent"]["path"]==str(path)
        assert m.tool("side2_navigate",path=str(path),line=2,col=3)["structuredContent"]["cursor_byte_offset"]==9
        assert m.tool("side2_annotate",buffer_id=bid,line=2,text="Review")["structuredContent"]["count"]==1
        assert m.tool("side2_terminal_read",session_id=1)["structuredContent"]["error"]=="permission_denied"
        resource=m.request("resources/list",{})["resources"][0]["uri"]
        assert str(path) in m.request("resources/read",{"uri":resource})["contents"][0]["text"]
        old=script.read_text()
        script.write_text(old+'\nside2.mcp.register_tool({name="echo"},function(a) return {echo=a.value} end)\n')
        n.call("DaemonReload")
        assert m.tool("echo",value="yes")["structuredContent"]["echo"]=="yes"
        assert any(p["method"]=="notifications/tools/list_changed" for p in m.notifications)
        script.write_text("return {")
        n.call("DaemonReload",expect="ErrorResponse")
        assert m.tool("echo",value="still live")["structuredContent"]["echo"]=="still live"
        # Finding #14: LuaJIT must not bypass the 2M instruction budget on tight loops.
        script.write_text(old+'\nside2.mcp.register_tool({name="spin"},function() local s=0 for i=1,20000000 do s=s+i end return {s=s} end)\n')
        n.call("DaemonReload")
        spun=m.tool("spin")
        assert spun["isError"] and "budget" in spun["structuredContent"]["message"].lower(),spun
        script.write_text(old+'\nlocal s=0 for i=1,20000000 do s=s+i end\n')
        n.call("DaemonReload",expect="ErrorResponse")
        script.write_text(old+'\nside2.mcp.register_tool({name="echo"},function(a) return {echo=a.value} end)\n')
        n.call("DaemonReload")
        seq=m.ask()
        stamp=n.prompt()
        assert n.answer(stamp,"stale",1,stamp[3]+1)[0]=="already_resolved"
        assert n.answer(stamp,"phone-001",1)==("answered",1)
        assert m.reply(seq)["structuredContent"]["answer"]=="Second"
        assert n.answer(stamp,"phone-001",1)==("answered",1)
        assert n.answer(stamp,"desktop-002",0)[0]=="already_resolved"
        seq=m.ask();stamp=n.prompt()
        assert n.answer(stamp,"escape",-1)[0]=="cancelled" and m.reply(seq)["isError"]
        seq=m.ask();n.prompt()
        m.send("notifications/cancelled",{"requestId":seq},True)
        assert m.reply(seq)["structuredContent"]["status"]=="cancelled"
        other=Bridge(ctl,sock);other.initialize();other.ask();stamp=n.prompt();other.close()
        for _ in range(100):
            if n.call("PromptsRead",expect="PromptListing")==u32(0): break
            import time;time.sleep(.005)
        assert n.call("PromptsRead",expect="PromptListing")==u32(0)
    with instance(daemon,allow=True) as (root,sock,ctl,m,n,script):
        sid=int(subprocess.check_output([ctl,"--socket",sock,"term-new","/bin/sh","-c","printf 'allowed output\\n'; read x"]))
        for _ in range(50):
            r=m.tool("side2_terminal_read",session_id=sid,max_rows=3)["structuredContent"]
            if any("allowed output" in line for line in r["visible_lines"]): break
            import time;time.sleep(.01)
        assert any("allowed output" in line for line in r["visible_lines"]) and len(r["scrollback"])<=3 and "blocks" in r
        reg=m.tool("side2_register_session",session_id=sid,harness="claude",external_session_id="mcp-ext-1",cwd=str(root))["structuredContent"]
        assert reg["session_id"]==sid and reg["harness"]=="claude" and reg["external_session_id"]=="mcp-ext-1",reg
        listed=m.tool("side2_list_terminals")["structuredContent"]
        hits=[t for t in listed["terminals"] if t["session_id"]==sid]
        assert len(hits)==1 and hits[0]["alive"] and hits[0]["agent_status"]["harness"]=="claude",listed
        blocked=m.tool("side2_terminal_send",session_id=sid,text="nope",safe=True)
        assert blocked["isError"] and "refusing safe send" in blocked["structuredContent"]["message"],blocked
        echo_sid=int(subprocess.check_output([ctl,"--socket",sock,"term-new","/bin/sh","-c","read line; printf 'ECHO:%s\\n' \"$line\"; sleep 5"]))
        sent=m.tool("side2_terminal_send",session_id=echo_sid,text="hello_mcp_agent",submit=True)["structuredContent"]
        assert sent["session_id"]==echo_sid and sent["submitted"] and sent["bytes_sent"]==len("hello_mcp_agent")+1,sent
        for _ in range(50):
            r=m.tool("side2_terminal_read",session_id=echo_sid,max_rows=5)["structuredContent"]
            if any("ECHO:hello_mcp_agent" in line for line in r["visible_lines"]): break
            import time;time.sleep(.02)
        assert any("ECHO:hello_mcp_agent" in line for line in r["visible_lines"]),r
        subprocess.run([ctl,"--socket",sock,"report-agent",str(sid),"--state","idle","--source","hook","--harness","claude"],check=True,stdout=subprocess.DEVNULL)
        safe_ok=m.tool("side2_terminal_send",session_id=sid,text="ping",submit=True,safe=True)
        assert not safe_ok["isError"] and safe_ok["structuredContent"]["submitted"],safe_ok
    print("MCP registry, resources, tools, prompt idempotency, cancellation and terminal policy verified")

if __name__=="__main__": run(sys.argv[1])
