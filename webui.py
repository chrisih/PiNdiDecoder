#!/usr/bin/env python3
"""Small local-network controller; no third-party Python dependencies."""
import os, json, subprocess, threading, secrets, hmac, signal, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs
from pathlib import Path
import html
import urllib.request, tempfile, hashlib, tarfile, shutil

ROOT=Path("/var/lib/pindi")
ROOT.mkdir(mode=0o700,parents=True,exist_ok=True)
TOKEN=ROOT/"web-token"
if not TOKEN.exists():
    TOKEN.write_text(secrets.token_urlsafe(24))
    TOKEN.chmod(0o600)
token=TOKEN.read_text().strip()
lock=threading.RLock()
state={"source":"","profile":"performance"}
profiles={"performance":["--performance"],"quality":["--hwdec","--play"],"software":["--play"]}
def service(*args):
    return subprocess.run(["systemctl", *args, "pindi-player.service"], check=True, timeout=20)

def player_running():
    return subprocess.run(["systemctl", "is-active", "--quiet", "pindi-player.service"], timeout=5).returncode == 0

def player_enabled():
    return subprocess.run(["systemctl", "is-enabled", "--quiet", "pindi-player.service"], timeout=5).returncode == 0

def restore_player_state(running, enabled):
    service("enable" if enabled else "disable")
    service("start" if running else "stop")

def stop_player():
    service("disable", "--now")

def start_player(source,profile):
    global state
    if not source or len(source)>512 or "\x00" in source or profile not in profiles:
        raise ValueError("Invalid selection")
    previous=state.copy()
    running, enabled = player_running(), player_enabled()
    selection=ROOT/"selection.json"
    old=selection.read_bytes() if selection.exists() else None
    tmp=ROOT/"selection.tmp"
    tmp.write_text(json.dumps({"source":source,"profile":profile}))
    tmp.replace(selection)
    try:
        service("restart")
        service("enable")
    except (OSError,subprocess.SubprocessError):
        if old is None:
            selection.unlink(missing_ok=True)
        else:
            tmp.write_bytes(old)
            tmp.replace(selection)
        state=previous
        service("stop")
        restore_player_state(running, enabled)
        raise
    state={"source":source,"profile":profile}
def player_version(path="/usr/local/bin/pindi"):
    try:
        result=subprocess.run([str(path),"--version"],capture_output=True,text=True,timeout=3,check=True)
        version=result.stdout.strip()
        if version and len(version)<=128 and "\n" not in version:
            return version
    except (OSError,subprocess.SubprocessError):
        pass
    return "Unbekannt (älterer Build)"
def update_player():
    base="https://github.com/chrisih/PiNdiDecoder/releases/latest/download/"
    name="pindi-pi3b-arm64-bookworm.tar.gz"
    target=Path("/usr/local/bin/pindi")
    ui=Path("/usr/local/bin/pindi-webui")
    with tempfile.TemporaryDirectory(dir="/usr/local/bin") as directory:
        d=Path(directory)
        def download(filename,limit):
            with urllib.request.urlopen(base+filename,timeout=30) as response:
                data=response.read(limit+1)
            if len(data)>limit: raise ValueError("Download too large")
            return data
        archive=download(name,32*1024*1024)
        checksum=download(name+".sha256",4096).decode().split()[0]
        if hashlib.sha256(archive).hexdigest()!=checksum:
            raise ValueError("Checksum mismatch")
        (d/"archive").write_bytes(archive)
        with tarfile.open(d/"archive","r:gz") as tar:
            def read_member(name, limit):
                matches=[m for m in tar.getmembers() if m.name in (name, "./"+name)]
                if len(matches)!=1 or not matches[0].isfile() or matches[0].size>limit:
                    raise ValueError("Invalid bundle member: "+name)
                return tar.extractfile(matches[0]).read()
            binary=read_member("pindi",32*1024*1024)
            ui_data=read_member("webui.py",1024*1024)
            launcher_data=read_member("systemd/player-launch.py",1024*1024)
            unit_data=read_member("systemd/pindi-player.service",64*1024)
            compile(ui_data,str(ui),"exec")
            compile(launcher_data,"player-launch.py","exec")
            if b"[Service]" not in unit_data or b"ExecStart=" not in unit_data:
                raise ValueError("Invalid player service unit")
        if binary[:6]!=bytes([127,69,76,70,2,1]) or binary[18:20]!=bytes([183,0]):
            raise ValueError("Not an ARM64 ELF binary")
        candidate=d/"pindi"
        candidate.write_bytes(binary)
        candidate.chmod(0o755)
        deps=subprocess.run(["ldd",str(candidate)],capture_output=True,text=True,timeout=10)
        if deps.returncode or "not found" in deps.stdout: raise ValueError("Missing dependencies")
        ui_candidate=d/"webui"
        ui_candidate.write_bytes(ui_data)
        ui_candidate.chmod(0o755)
        launcher=Path("/usr/local/lib/pindi/player-launch.py")
        unit=Path("/etc/systemd/system/pindi-player.service")
        components=[(target,binary,0o755),(ui,ui_data,0o755),
                    (launcher,launcher_data,0o644),(unit,unit_data,0o644)]
        backups=[(path,path.read_bytes(),path.stat().st_mode & 0o777)
                 for path,_,_ in components]
        def replace_file(path,data,mode):
            fd,tmp=tempfile.mkstemp(dir=path.parent)
            try:
                with os.fdopen(fd,"wb") as out:
                    out.write(data)
                    os.fchmod(out.fileno(),mode)
                    out.flush()
                    os.fsync(out.fileno())
                os.replace(tmp,path)
            finally:
                if os.path.exists(tmp): os.unlink(tmp)
        running, enabled = player_running(), player_enabled()
        service("stop")
        try:
            for path,data,mode in components:
                replace_file(path,data,mode)
            subprocess.run(["systemctl","daemon-reload"],check=True,timeout=20)
            if running:
                service("start")
                time.sleep(2)
                if not player_running(): raise ValueError("New player exited")
        except Exception as update_error:
            recovery_errors=[]
            def recover(action, *args, **kwargs):
                try:
                    action(*args, **kwargs)
                except Exception as exc:
                    recovery_errors.append(str(exc))
            # A failed stop must not prevent restoring the on-disk bundle.
            recover(service,"stop")
            for path,data,mode in backups:
                recover(replace_file,path,data,mode)
            recover(subprocess.run,["systemctl","daemon-reload"],check=True,timeout=20)
            recover(service,"enable" if enabled else "disable")
            # Restart rather than start: a failed stop may have left the
            # candidate process alive. Do not start a partially restored bundle.
            if not recovery_errors:
                recover(service,"restart" if running else "stop")
            elif running:
                recover(service,"stop")
            if recovery_errors:
                raise RuntimeError("Update failed; rollback incomplete: "+"; ".join(recovery_errors)) from update_error
            raise
        (ROOT/"installed-sha256").write_text(checksum)
        return player_version(target), running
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
        if self.path=="/password":
            self.reply(200,'''<!doctype html><html lang="de"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Passwort ändern</title><style>body{font:16px system-ui;background:#10151d;color:#eef2f7;max-width:480px;margin:40px auto;padding:20px}label,input,button{display:block;width:100%;box-sizing:border-box;margin:12px 0;padding:10px}a{color:#8abfff}</style><h1>Passwort ändern</h1><form method="post" action="/password"><input type="hidden" name="csrf" value="'''+csrf+'''"><label>Aktuelles Passwort<input type="password" name="current" autocomplete="current-password" required></label><label>Neues Passwort<input type="password" name="new" autocomplete="new-password" minlength="12" maxlength="128" required></label><label>Neues Passwort wiederholen<input type="password" name="repeat" autocomplete="new-password" required></label><button>Passwort speichern</button></form><a href="/">Zurück</a></html>''')
            return
        if self.path!="/": self.reply(404,"Not found"); return
        with lock:
            source=html.escape(state["source"],quote=True)
            options="".join('<option value="'+k+'" '+("selected" if k==state["profile"] else "")+'>'+v+'</option>' for k,v in [("performance","Performance – HX Low"),("quality","Qualität – HX High (experimentell)"),("software","Software – High")])
            status="Aktiv" if player_running() else "Gestoppt"
            version=html.escape(player_version())
        self.reply(200,'''<!doctype html><html lang="de"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>PiNdiDecoder</title><style>body{font:16px system-ui;background:#10151d;color:#eef2f7;max-width:560px;margin:48px auto;padding:20px}main{background:#1b2430;padding:24px;border-radius:12px}label{display:block;margin:20px 0 8px}input,select,button{box-sizing:border-box;font:inherit;padding:12px;border-radius:6px;border:1px solid #536173;background:#111923;color:inherit;width:100%}button{margin-top:14px;cursor:pointer}button.primary{background:#2463a5}small{color:#aab8c8}</style><main><h1>PiNdiDecoder</h1><small>Installierte Player-Version: '''+version+'''</small><p>Player: '''+status+'''</p><form method="post"><input type="hidden" name="csrf" value="'''+csrf+'''"><label>NDI-Quelle</label><input name="source" id="source" list="sources" value="'''+source+'''" required><datalist id="sources"></datalist><button type="button" onclick="scan()">Quellen suchen</button><small id="scan"></small><label>Profil</label><select name="profile">'''+options+'''</select><button class="primary" name="action" value="start">Übernehmen / Starten</button><button name="action" value="stop" formnovalidate>Stoppen</button><button name="action" value="update" formnovalidate>GitHub-Update installieren</button></form><p><a style="color:#8abfff" href="/password">Passwort ändern</a></p></main><script>async function scan(){let s=document.getElementById("scan");s.textContent="Suche läuft…";try{let r=await fetch("/sources");if(!r.ok)throw Error();let a=await r.json();let d=document.getElementById("sources");d.replaceChildren();for(let x of a){let o=document.createElement("option");o.value=x;d.append(o)}if(a.length===1&&!document.getElementById("source").value)document.getElementById("source").value=a[0];s.textContent=a.length+" Quellen gefunden";}catch(e){s.textContent="Suche fehlgeschlagen"}}scan()</script></html>''')
    def do_POST(self):
        global token,csrf
        if not self.authorized(): return
        try:
            n=int(self.headers.get("Content-Length","0"))
            if self.path not in ("/","/password") or not 0<n<=8192: raise ValueError()
            form=parse_qs(self.rfile.read(n).decode())
            if not hmac.compare_digest(form.get("csrf",[""])[0],csrf): raise ValueError()
            if self.path=="/password":
                with lock:
                    if not hmac.compare_digest(form.get("csrf",[""])[0],csrf): raise ValueError()
                    current=form.get("current",[""])[0]
                    new=form.get("new",[""])[0]
                    repeat=form.get("repeat",[""])[0]
                    if not hmac.compare_digest(current.encode(),token.encode()) or new!=repeat or not 12<=len(new)<=128 or not new.isascii() or any(ord(c)<33 or ord(c)>126 for c in new):
                        self.reply(400,'Passwort ungültig. Aktuelles Passwort prüfen; neues Passwort: 12–128 sichtbare ASCII-Zeichen, beide Eingaben identisch. <a href="/password">Zurück</a>'); return
                    fd,tmp=tempfile.mkstemp(dir=ROOT)
                    try:
                        with os.fdopen(fd,"w") as out: out.write(new)
                        os.replace(tmp,TOKEN)
                    finally:
                        if os.path.exists(tmp): os.unlink(tmp)
                    token=new
                    csrf=secrets.token_urlsafe(32)
                self.reply(200,'Passwort geändert. Bitte mit dem neuen Passwort anmelden. <a href="/">Zurück zur Anmeldung</a>'); return
            action=form.get("action",[""])[0]
            with lock:
                if action=="stop": stop_player()
                elif action=="update":
                    before=player_version()
                    after,running=update_player()
                    message="Update installiert" if before!=after else "Version unverändert (erneut installiert)"
                    self.reply(200,html.escape(message+": "+before+" → "+after)+'<p>Webinterface startet neu. <a href="/">Neu laden</a></p>')
                    self.wfile.flush()
                    subprocess.run(["systemctl","--no-block","restart","pindi-webui.service"],check=True,timeout=5)
                    return
                elif action=="start":
                    source=form["source"][0].strip()
                    profile=form["profile"][0]
                    if not source or len(source)>512 or profile not in profiles: raise ValueError()
                    start_player(source,profile)
                else: raise ValueError()
        except (ValueError,KeyError,OSError,subprocess.SubprocessError,tarfile.TarError,StopIteration,IndexError,SyntaxError) as e:
            self.reply(400,html.escape("Fehler: "+str(e))+' <a href="/">Zurück</a>'); return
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
try:
    # systemd owns playback; restarting the web UI must not restart it.
    (ROOT/"resume-after-update").unlink(missing_ok=True)
    server.serve_forever()
except KeyboardInterrupt: pass
finally:
    server.server_close()

