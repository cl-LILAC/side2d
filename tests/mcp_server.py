from pathlib import Path
import subprocess
import sys
from mcp_test_client import Bridge,Native,instance,string,u32,u64

def git_context_progress(daemon):
    """A slow status can complete only after an independent request."""
    import os
    import tempfile
    import time
    from unittest.mock import patch
    with tempfile.TemporaryDirectory() as tmp:
        git = Path(tmp) / "git"
        git.write_text("""#!/bin/sh
echo running > "$HOME/started"
while [ ! -e "$HOME/finish" ]; do sleep .01; done
echo ' M marker'
""")
        git.chmod(0o700)
        with patch.dict(os.environ, PATH=tmp + os.pathsep + os.environ["PATH"]):
            with instance(daemon) as (root, sock, ctl, m, n, _):
                seq = m.send("tools/call", {"name": "side2_workspace_context"})
                until = time.monotonic() + 3
                while not (root / "started").exists():
                    assert time.monotonic() < until
                    time.sleep(.005)
                n.call("BufferList", expect="BufferListing")
                (root / "finish").touch()
                result = m.reply(seq)
                assert result["structuredContent"]["git_status"].strip() == "M marker", result


def run(daemon):
    git_context_progress(daemon)
    with instance(daemon) as (root,sock,ctl,m,n,script):
        import json
        packet={"jsonrpc":"2.0","id":7,"method":"ping"}
        piped=subprocess.run([ctl,"--socket",sock,"mcp"],input=json.dumps(packet)+"\n",text=True,capture_output=True,timeout=5,check=True)
        assert json.loads(piped.stdout)["id"]==7
        names={t["name"] for t in m.request("tools/list",{})["tools"]}
        assert names=={
            "side2_read_buffer","side2_propose_edit","side2_workspace_context",
            "side2_navigate","side2_ask_user","side2_annotate",
            "side2_terminal_read","side2_list_terminals","side2_terminal_send",
            "side2_register_session","side2_list_spaces","side2_create_space",
            "side2_create_tab","side2_add_shell","side2_split_pane","side2_close_tab",
            "side2_close_pane","side2_rename_terminal","side2_fleet_status","list_buffers"
        },names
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
        assert resource=="side2://workspace/buffers",resource
        assert str(path) in m.request("resources/read",{"uri":resource})["contents"][0]["text"]
        n.call("DaemonReload")
        m.request("ping",{})
        assert any(p["method"]=="notifications/tools/list_changed" for p in m.notifications)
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

        # A CLI send arriving between an MCP body and its deferred CR cannot
        # concatenate the two lines, even when a third submit is already ready.
        mix=int(subprocess.check_output([ctl,"--socket",sock,"term-new","/bin/sh","-c",
            "read a; read b; read c; printf 'ORDER:%s/%s/%s\\n' \x22$a\x22 \x22$b\x22 \x22$c\x22; sleep 2"]))
        assert not m.tool("side2_terminal_send",session_id=mix,text="first",submit=True)["isError"]
        subprocess.run([ctl,"--socket",sock,"send",str(mix),"second\r"],check=True,timeout=5)
        assert not m.tool("side2_terminal_send",session_id=mix,text="third",submit=True)["isError"]
        for _ in range(80):
            r=m.tool("side2_terminal_read",session_id=mix,max_rows=6)["structuredContent"]
            if any("ORDER:first/second/third" in line for line in r["visible_lines"]): break
            import time;time.sleep(.02)
        assert any("ORDER:first/second/third" in line for line in r["visible_lines"]),r

        # Workspace / space / tab / split / close MCP tools (local)
        import os, time
        sp1=m.tool("side2_create_space",name="alpha",cwd=str(root))["structuredContent"]
        assert sp1["space_id"]>0 and sp1["tab_id"]>0 and sp1["session_id"]>0 and not sp1["focused"],sp1
        sp2=m.tool("side2_create_space",name="beta",cwd=str(root),template="none")["structuredContent"]
        assert sp2["space_id"]!=sp1["space_id"] and "tab_id" not in sp2,sp2
        ws_after=m.tool("side2_list_spaces")["structuredContent"]
        assert ws_after["active_space_id"]==sp1["space_id"],ws_after
        assert len(ws_after["spaces"])==2,ws_after

        # Background tab creation must NOT steal active_tab_id or active_space_id
        tab_bg=m.tool("side2_create_tab",space_name="alpha",title="BgRunner",command="printf 'TAB_CMD_OK\\n'; sleep 5")["structuredContent"]
        assert tab_bg["space_id"]==sp1["space_id"] and tab_bg["tab_id"]!=sp1["tab_id"] and not tab_bg["focused"],tab_bg
        ws_bg=m.tool("side2_list_spaces")["structuredContent"]
        alpha_sp=[s for s in ws_bg["spaces"] if s["space_id"]==sp1["space_id"]][0]
        assert ws_bg["active_space_id"]==sp1["space_id"] and alpha_sp["active_tab_id"]==sp1["tab_id"],alpha_sp
        for _ in range(60):
            r=m.tool("side2_terminal_read",session_id=tab_bg["session_id"],max_rows=5)["structuredContent"]
            if any("TAB_CMD_OK" in line for line in r["visible_lines"]): break
            time.sleep(.02)
        assert any("TAB_CMD_OK" in line for line in r["visible_lines"]),r

        # Editor tab + focus=true switches active space/tab
        doc=root/"notes.md"
        doc.write_text("# hello\n")
        tab_ed=m.tool("side2_create_tab",space_id=sp2["space_id"],kind="editor",path=str(doc),focus=True)["structuredContent"]
        assert tab_ed["kind"]=="editor" and tab_ed["buffer_id"]>0 and tab_ed["focused"],tab_ed
        ws_ed=m.tool("side2_list_spaces")["structuredContent"]
        assert ws_ed["active_space_id"]==sp2["space_id"],ws_ed

        # Validation errors
        assert m.tool("side2_create_tab",cwd=str(root/"no-such-dir"))["isError"]
        assert m.tool("side2_create_tab",argv=["/bin/sh"],command="echo hi")["isError"]
        assert m.tool("side2_create_tab",template="bogus")["isError"]
        assert m.tool("side2_close_pane")["isError"]

        # SIDE2_SESSION_ID caller default targets caller's own space
        env_bridge=dict(os.environ,SIDE2_SESSION_ID=str(tab_bg["session_id"]))
        caller_b=Bridge(ctl,sock)
        caller_b.close()
        caller_p=subprocess.Popen([ctl,"--socket",sock,"mcp"],stdin=subprocess.PIPE,stdout=subprocess.PIPE,bufsize=0,env=env_bridge)
        try:
            def c_call(req):
                caller_p.stdin.write((json.dumps(req)+"\n").encode())
                caller_p.stdin.flush()
                return json.loads(caller_p.stdout.readline())
            c_call({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"c","version":"1"}}})
            caller_p.stdin.write((json.dumps({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})+"\n").encode())
            caller_p.stdin.flush()
            sib=c_call({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"side2_create_tab","arguments":{"title":"Sibling","argv":["/bin/sh","-c","sleep 5"]}}})["result"]["structuredContent"]
            assert sib["space_id"]==sp1["space_id"] and sib["title"]=="Sibling",sib
        finally:
            caller_p.stdin.close(); caller_p.wait(timeout=5); caller_p.stdout.close()

        # First-class flat shell addition via side2_add_shell
        sh_added=m.tool("side2_add_shell",tab_id=tab_bg["tab_id"],name="WorkerShell",cwd=str(root),command="printf 'ADD_SHELL_OK\\n'; sleep 5")["structuredContent"]
        assert sh_added["tab_id"]==tab_bg["tab_id"] and sh_added["pane_name"]=="WorkerShell" and sh_added["leaf_index"]==1 and sh_added["active_leaf"]==1,sh_added
        for _ in range(60):
            r=m.tool("side2_terminal_read",session_id=sh_added["session_id"],max_rows=5)["structuredContent"]
            if any("ADD_SHELL_OK" in line for line in r["visible_lines"]): break
            time.sleep(.02)
        assert any("ADD_SHELL_OK" in line for line in r["visible_lines"]),r
        ws_sh=m.tool("side2_list_spaces")["structuredContent"]
        bg_tab_sh=[t for s in ws_sh["spaces"] for t in s["tabs"] if t["tab_id"]==tab_bg["tab_id"]][0]
        assert len(bg_tab_sh["shells"])==2 and bg_tab_sh["shells"][1]["pane_name"]=="WorkerShell",bg_tab_sh
        # Close WorkerShell so subsequent split_pane alias checks start from 1-shell tab
        cp_sh=m.tool("side2_close_pane",session_id=sh_added["session_id"])["structuredContent"]
        assert not cp_sh["closed_tab"] and cp_sh["remaining_leaves"]==1,cp_sh

        # Split pane alias (background keeps original active leaf, focus=true moves active leaf)
        sp_right=m.tool("side2_split_pane",session_id=tab_bg["session_id"],direction="right",ratio=0.4,command="printf 'SPLIT_RIGHT\\n'; sleep 5")["structuredContent"]
        assert sp_right["tab_id"]==tab_bg["tab_id"] and sp_right["direction"]=="right" and not sp_right["focused"],sp_right
        ws_sp=m.tool("side2_list_spaces")["structuredContent"]
        bg_tab=[t for s in ws_sp["spaces"] for t in s["tabs"] if t["tab_id"]==tab_bg["tab_id"]][0]
        assert len(bg_tab["panes"])==2 and bg_tab["active_leaf"]!=sp_right["leaf_index"] and bg_tab["active_leaf"] in {p["leaf_index"] for p in bg_tab["panes"]},bg_tab

        sp_down=m.tool("side2_split_pane",session_id=sp_right["session_id"],direction="down",focus=True,command="printf 'SPLIT_DOWN\\n'; sleep 5")["structuredContent"]
        assert sp_down["tab_id"]==tab_bg["tab_id"] and sp_down["direction"]=="down" and sp_down["focused"],sp_down
        ws_sp2=m.tool("side2_list_spaces")["structuredContent"]
        bg_tab2=[t for s in ws_sp2["spaces"] for t in s["tabs"] if t["tab_id"]==tab_bg["tab_id"]][0]
        assert len(bg_tab2["panes"])==3 and bg_tab2["active_leaf"]==sp_down["leaf_index"],bg_tab2

        # Close middle pane -> compacts tree to 2 leaves and terminates its PTY
        cp=m.tool("side2_close_pane",session_id=sp_right["session_id"])["structuredContent"]
        assert not cp["closed_tab"] and cp["remaining_leaves"]==2 and cp["closed_session_id"]==sp_right["session_id"],cp
        ws_cp=m.tool("side2_list_spaces")["structuredContent"]
        bg_tab3=[t for s in ws_cp["spaces"] for t in s["tabs"] if t["tab_id"]==tab_bg["tab_id"]][0]
        assert len(bg_tab3["panes"])==2 and bg_tab3["active_leaf"] in {p["leaf_index"] for p in bg_tab3["panes"]},bg_tab3

        # Close entire multi-pane tab
        ct=m.tool("side2_close_tab",tab_id=tab_bg["tab_id"])["structuredContent"]
        assert ct["tab_id"]==tab_bg["tab_id"] and set(ct["closed_sessions"])=={tab_bg["session_id"],sp_down["session_id"]},ct
        ws_ct=m.tool("side2_list_spaces")["structuredContent"]
        assert all(t["tab_id"]!=tab_bg["tab_id"] for s in ws_ct["spaces"] for t in s["tabs"]),ws_ct

        # Close last leaf of a 1-pane tab -> closes tab
        cp_last=m.tool("side2_close_pane",tab_id=tab_ed["tab_id"],leaf_index=0)["structuredContent"]
        assert cp_last["closed_tab"] and cp_last["remaining_leaves"]==0,cp_last

        # Multi-host Fleet MCP routing (primary -> peer1 over FleetMesh)
        with instance(daemon,allow=True) as (peer_root,peer_sock,peer_ctl,peer_m,peer_n,_):
            peer_cmd=[str(Path(daemon).resolve()),"ctl","--socket",str(peer_sock),"connect"]
            spec_bytes=string("peer1")+string("Peer One")+string("")+u32(0)+u32(len(peer_cmd))+b"".join(string(c) for c in peer_cmd)+b"\x01"
            n.call("FleetPeerUpsert",spec_bytes)
            connected=False
            for _ in range(100):
                ls=m.tool("side2_list_spaces")["structuredContent"]
                if any(h["id"]=="peer1" and h["state"]=="connected" for h in ls["fleet_hosts"]):
                    connected=True; break
                time.sleep(.02)
            assert connected,ls

            rsp=m.tool("side2_create_space",host="peer1",name="remote-proj",cwd=str(peer_root))["structuredContent"]
            assert rsp["host"]=="peer1" and rsp["name"]=="remote-proj" and rsp["tab_id"]>0,rsp
            rtab=m.tool("side2_create_tab",host="Peer One",space_name="remote-proj",title="RemoteJob",command="printf 'FLEET_MCP_OK\\n'; sleep 5")["structuredContent"]
            assert rtab["host"]=="peer1" and rtab["title"]=="RemoteJob" and rtab["session_id"]>0,rtab

            # Verify remote terminal output via host-routed side2_terminal_read
            for _ in range(60):
                rr=m.tool("side2_terminal_read",host="peer1",session_id=rtab["session_id"],max_rows=5)["structuredContent"]
                if any("FLEET_MCP_OK" in line for line in rr["visible_lines"]): break
                time.sleep(.02)
            assert rr["host"]=="peer1" and any("FLEET_MCP_OK" in line for line in rr["visible_lines"]),rr

            # Add shell + split alias, rename, list, close pane, close tab remotely
            rsh=m.tool("side2_add_shell",host="peer1",tab_id=rtab["tab_id"],name="RemoteWorker",command="printf 'RADD\\n'; sleep 5")["structuredContent"]
            assert rsh["host"]=="peer1" and rsh["tab_id"]==rtab["tab_id"] and rsh["pane_name"]=="RemoteWorker",rsh
            rcp_sh=m.tool("side2_close_pane",host="peer1",session_id=rsh["session_id"])["structuredContent"]
            assert rcp_sh["host"]=="peer1" and not rcp_sh["closed_tab"] and rcp_sh["remaining_leaves"]==1,rcp_sh
            rsplit=m.tool("side2_split_pane",host="peer1",session_id=rtab["session_id"],direction="down",command="printf 'RSPLIT\\n'; sleep 5")["structuredContent"]
            assert rsplit["host"]=="peer1" and rsplit["tab_id"]==rtab["tab_id"],rsplit
            rren=m.tool("side2_rename_terminal",host="peer1",session_id=rsplit["session_id"],name="Logs Pane")["structuredContent"]
            assert rren["host"]=="peer1" and rren["session_id"]==rsplit["session_id"] and rren["name"]=="Logs Pane",rren
            rlist=m.tool("side2_list_spaces",host="peer1")["structuredContent"]
            assert rlist["host"]=="peer1" and any(s["name"]=="remote-proj" for s in rlist["spaces"]),rlist
            rpanes=[p for s in rlist["spaces"] for t in s["tabs"] for p in t["panes"] if p.get("session_id")==rsplit["session_id"]]
            assert rpanes and rpanes[0].get("pane_name")=="Logs Pane",rpanes
            rclr=m.tool("side2_rename_terminal",host="peer1",session_id=rsplit["session_id"],name="")["structuredContent"]
            assert rclr["name"]=="",rclr
            # Confirm primary did NOT receive remote-proj
            assert all(s["name"]!="remote-proj" for s in m.tool("side2_list_spaces")["structuredContent"]["spaces"])
            rcp=m.tool("side2_close_pane",host="peer1",session_id=rsplit["session_id"])["structuredContent"]
            assert rcp["host"]=="peer1" and not rcp["closed_tab"] and rcp["remaining_leaves"]==1,rcp
            rct=m.tool("side2_close_tab",host="peer1",tab_id=rtab["tab_id"])["structuredContent"]
            assert rct["host"]=="peer1" and rct["tab_id"]==rtab["tab_id"],rct

            # Unknown fleet host returns clean MCP tool error
            bad_host=m.tool("side2_list_spaces",host="no-such-host")
            assert bad_host["isError"] and "unknown fleet host" in bad_host["structuredContent"]["message"],bad_host

    # Reconnect & reinitialization across side2d restart:
    # 1) in-flight request fails explicitly with JSON-RPC error (no silent hang / no write replay)
    # 2) write attempted while disconnected fails explicitly and is NOT queued/replayed
    # 3) bridge stays open, reconnects + reinitializes, and subsequent calls succeed
    import tempfile, time
    daemon_path=Path(daemon).resolve()
    ctl_path=daemon_path.with_name("side2ctl")
    with tempfile.TemporaryDirectory(dir=".",prefix=".s2-mcp-restart-") as tmp:
        rroot=Path(tmp).resolve()
        rsock=rroot/"run/s"
        def spawn_daemon():
            p=subprocess.Popen([daemon_path,"--socket",rsock,"--state-dir",rroot/"state","--allow-mcp-terminal-read"],cwd=rroot)
            for _ in range(200):
                if rsock.exists(): return p
                time.sleep(.01)
            raise AssertionError("daemon did not bind socket")
        dproc=spawn_daemon()
        bridge=Bridge(ctl_path,rsock)
        try:
            bridge.initialize()
            sp0=bridge.tool("side2_create_space",name="before-restart",cwd=str(rroot),template="none")["structuredContent"]
            assert sp0["name"]=="before-restart",sp0

            # Start an in-flight blocking ask_user, then kill side2d mid-call!
            in_flight_seq=bridge.ask()
            # Ensure daemon has received the prompt before killing it
            native=Native(rsock)
            native.prompt()
            native.sock.close()
            dproc.terminate()
            dproc.wait(timeout=5)
            dproc=None

            # In-flight call MUST fail explicitly on the live stdio transport
            err_pkt=None
            while True:
                pkt=bridge.packet()
                if "method" in pkt:
                    bridge.notifications.append(pkt)
                    continue
                err_pkt=pkt
                break
            assert err_pkt["id"]==in_flight_seq and "error" in err_pkt and err_pkt["error"]["code"]==-32001,err_pkt
            assert bridge.p.poll() is None,"MCP bridge exited on side2d disconnect"

            # A write attempted while side2d is down MUST fail explicitly and MUST NOT be replayed after restart
            write_seq=bridge.send("tools/call",{"name":"side2_create_space","arguments":{"name":"must-not-replay","cwd":str(rroot),"template":"none"}})
            while True:
                pkt=bridge.packet()
                if "method" in pkt:
                    bridge.notifications.append(pkt)
                    continue
                assert pkt["id"]==write_seq and "error" in pkt and pkt["error"]["code"]==-32001,pkt
                break

            # Restart side2d on the same socket & state dir; bridge reconnects & reinitializes automatically
            dproc=spawn_daemon()
            recovered=None
            for _ in range(60):
                probe_seq=bridge.send("tools/call",{"name":"side2_list_spaces","arguments":{}})
                while True:
                    pkt=bridge.packet()
                    if "method" in pkt:
                        bridge.notifications.append(pkt)
                        continue
                    assert pkt["id"]==probe_seq,pkt
                    if "result" in pkt:
                        recovered=pkt["result"]["structuredContent"]
                    break
                if recovered is not None:
                    break
                time.sleep(.05)
            assert recovered is not None,"MCP bridge did not recover after side2d restart"
            space_names=[s["name"] for s in recovered["spaces"]]
            assert "before-restart" in space_names,space_names
            assert "must-not-replay" not in space_names,space_names
            # Verify post-reconnect writes also work cleanly
            sp1=bridge.tool("side2_create_space",name="after-restart",cwd=str(rroot),template="none")["structuredContent"]
            assert sp1["name"]=="after-restart",sp1
        finally:
            bridge.close()
            if dproc is not None:
                dproc.terminate()
                dproc.wait(timeout=5)

    print("MCP registry, resources, tools, workspace/tab/pane lifecycle, fleet routing, restart reconnect, and terminal policy verified")

if __name__=="__main__": run(sys.argv[1])
