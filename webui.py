#!/usr/bin/env python3
"""Small local-network controller; no third-party Python dependencies."""
import os, json, subprocess, threading, secrets, hmac, signal, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs
from pathlib import Path
import html

ROOT=Path("/var/lib/pindi")
ROOT.mkdir(mode=0o700,parents=True,exist_ok=True)
TOKEN=ROOT/"web-token"
if not TOKEN.exists():
    TOKEN.write_text(secrets.token_urlsafe(24))
    TOKEN.chmod(0o600)
token=TOKEN.read_text().strip()
lock=threading.RLock()
player=None
state={"source":"","profile":"performance"}
profiles={"performance":["--performance"],"quality":["--hwdec","--play"],"software":["--play"]}
def stop_player():
    global player
    if player and player.poll() is None:
        player.terminate()
        try: player.wait(timeout=4)
        except subprocess.TimeoutExpired:
            player.kill()
            player.wait()
    player=None
def start_player(source,profile):
    global player,state
    stop_player()
    env=os.environ.copy()
    env["PINDI_BANDWIDTH"]="low" if profile=="performance" else "high"
    player=subprocess.Popen(["/usr/local/bin/pindi",*profiles[profile],source],env=env)
    state={"source":source,"profile":profile}
    tmp=ROOT/"selection.tmp"
    tmp.write_text(json.dumps(state))
    tmp.replace(ROOT/"selection.json")
class Handler(BaseHTTPRequestHandler):
    def authorized(self):
        import base64
        expected="Basic "+base64.b64encode(("admin:"+token).encode()).decode()
        if hmac.compare_digest(self.headers.get("Authorization",""),expected): return True
        self.send_response(401)
        self.send_header("WWW-Authenticate",'Basic realm="PiNdiDecoder"')
        self.end_headers()
        return False
    def reply(self,status,body,kind="text/html; charset=utf-8"):
        data=body.encode()
        self.send_response(status)
        self.send_header("Content-Type",kind)
        self.send_header("Content-Length",str(len(data)))
        self.send_header("Cache-Control","no-store")
        self.send_header("X-Frame-Options","DENY")
        self.end_headers()
        self.wfile.write(data)
    def do_GET(self):
        if not self.authorized(): return
        if self.path=="/sources":
            try:
                result=subprocess.run(["/usr/local/bin/pindi","--list"],capture_output=True,text=True,timeout=8,check=True)
                self.reply(200,json.dumps(result.stdout.splitlines()),"application/json")
            except (subprocess.SubprocessError,OSError):
                self.reply(503,"[]","application/json")
            return
        if self.path!="/": self.reply(404,"Not found"); return
        with lock:
            source=html.escape(state["source"],quote=True)
            options="".join('<option value="'+k+'" '+("selected" if k==state["profile"] else "")+'>'+v+'</option>' for k,v in [("performance","Performance – HX Low"),("quality","Qualität – HX High (experimentell)"),("software","Software – High")])
            status="Aktiv" if player and player.poll() is None else "Gestoppt"
        self.reply(200,'''<!doctype html><html lang="de"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>PiNdiDecoder</title><style>body{font:16px system-ui;background:#10151d;color:#eef2f7;max-width:560px;margin:48px auto;padding:20px}main{background:#1b2430;padding:24px;border-radius:12px}label{display:block;margin:20px 0 8px}input,select,button{box-sizing:border-box;font:inherit;padding:12px;border-radius:6px;border:1px solid #536173;background:#111923;color:inherit;width:100%}button{margin-top:14px;cursor:pointer}button.primary{background:#2463a5}small{color:#aab8c8}</style><main><h1>PiNdiDecoder</h1><p>Player: '''+status+'''</p><form method="post"><input type="hidden" name="csrf" value="'''+csrf+'''"><label>NDI-Quelle</label><input name="source" id="source" list="sources" value="'''+source+'''" required><datalist id="sources"></datalist><button type="button" onclick="scan()">Quellen suchen</button><small id="scan"></small><label>Profil</label><select name="profile">'''+options+'''</select><button class="primary" name="action" value="start">Übernehmen / Starten</button><button name="action" value="stop" formnovalidate>Stoppen</button></form></main><script>async function scan(){let s=document.getElementById("scan");s.textContent="Suche läuft…";try{let r=await fetch("/sources");if(!r.ok)throw Error();let a=await r.json();let d=document.getElementById("sources");d.replaceChildren();for(let x of a){let o=document.createElement("option");o.value=x;d.append(o)}if(a.length===1&&!document.getElementById("source").value)document.getElementById("source").value=a[0];s.textContent=a.length+" Quellen gefunden";}catch(e){s.textContent="Suche fehlgeschlagen"}}scan()</script></html>''')
    def do_POST(self):
        if not self.authorized(): return
        try:
            n=int(self.headers.get("Content-Length","0"))
            if self.path!="/" or not 0<n<=8192: raise ValueError()
            form=parse_qs(self.rfile.read(n).decode())
            if not hmac.compare_digest(form.get("csrf",[""])[0],csrf): raise ValueError()
            action=form.get("action",[""])[0]
            with lock:
                if action=="stop": stop_player()
                elif action=="start":
                    source=form["source"][0].strip()
                    profile=form["profile"][0]
                    if not source or len(source)>512 or profile not in profiles: raise ValueError()
                    start_player(source,profile)
                else: raise ValueError()
        except (ValueError,KeyError,OSError):
            self.reply(400,"Invalid request"); return
        self.send_response(303)
        self.send_header("Location","/")
        self.end_headers()
csrf=secrets.token_urlsafe(32)
try:
    saved=json.loads((ROOT/"selection.json").read_text())
    if saved.get("profile") in profiles and isinstance(saved.get("source"),str): state=saved
except (OSError,ValueError): pass
def shutdown(signum,frame):
    raise KeyboardInterrupt
signal.signal(signal.SIGTERM,shutdown)
server=ThreadingHTTPServer(("0.0.0.0",8080),Handler)
try: server.serve_forever()
except KeyboardInterrupt: pass
finally:
    server.server_close()
    with lock: stop_player()
