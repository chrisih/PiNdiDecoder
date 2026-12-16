#!/usr/bin/env python3
"""Small local-network controller; no third-party Python dependencies."""
import os, json, subprocess, threading, secrets, hmac, signal, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs
from pathlib import Path
import html
import urllib.request, tempfile, hashlib, tarfile, shutil
import base64
import select, struct

ROOT=Path("/var/lib/pindi")
ROOT.mkdir(mode=0o700,parents=True,exist_ok=True)
TOKEN=ROOT/"web-token"
if not TOKEN.exists():
    TOKEN.write_text("christuskirche1966")
    TOKEN.chmod(0o600)
token=TOKEN.read_text().strip()
lock=threading.RLock()
player=None
state={"source":"","profile":"performance"}
profiles={"performance":["--performance"],"quality":["--hwdec","--play"],"software":["--play"]}
ADVANCED_RUNTIME=Path("/opt/pindi-advanced")
# The release build fills these with project-owned output tools only.
ADVANCED_RELEASE_ID=""
ADVANCED_RELEASE_TOOLS={}
SERVICE="pindi-player.service"
UNIT=Path("/etc/systemd/system")/SERVICE
UNIT_TEXT="""[Unit]
Description=PiNdiDecoder HDMI player
After=network-online.target avahi-daemon.service
Wants=network-online.target
StartLimitIntervalSec=0
[Service]
Type=simple
Nice=-10
ExecStart=/usr/bin/python3 /usr/local/bin/pindi-webui --player-service
ExecStopPost=/usr/bin/python3 /usr/local/bin/pindi-webui --player-restore
Restart=always
RestartSec=5
LogRateLimitIntervalSec=30s
LogRateLimitBurst=300
TimeoutStopSec=5
UMask=0077
NoNewPrivileges=true
[Install]
WantedBy=multi-user.target
"""
def ctl(*args,check=True):
    return subprocess.run(["systemctl",*args],check=check,timeout=20,capture_output=True,text=True)
_uart_core_lock=None
def core_clock_locked_by_uart():
    """enable_uart=1 with the mini UART as primary UART (Pi 3 default with Bluetooth) implies core_freq=250 unless force_turbo=1."""
    global _uart_core_lock
    if _uart_core_lock is None:
        _uart_core_lock=False
        try:
            model=Path("/proc/device-tree/model").read_text(errors="replace")
            primary=Path("/proc/device-tree/aliases/serial0").read_bytes().rstrip(b"\0")
            if "Raspberry Pi 3" in model and primary.endswith(b"@7e215040"):
                config=lambda key:subprocess.run(["vcgencmd","get_config",key],capture_output=True,text=True,timeout=2,check=True).stdout.strip()
                _uart_core_lock=config("enable_uart")=="enable_uart=1" and config("force_turbo")!="force_turbo=1"
        except (OSError,subprocess.SubprocessError):
            pass
    return _uart_core_lock
def active():
    return ctl("is-active","--quiet",SERVICE,check=False).returncode==0
def live_status():
    props=ctl("show",SERVICE,"-p","MainPID","-p","ActiveState","-p","NRestarts").stdout
    values=dict(line.split("=",1) for line in props.splitlines() if "=" in line)
    result={"service":values.get("ActiveState","unknown"),"restarts":values.get("NRestarts","0"),"metrics":{}}
    try:
        pid=int(values.get("MainPID","0"))
        if pid>0:
            logs=subprocess.run(["journalctl","-u",SERVICE,"_PID="+str(pid),"-b","-n","80","-o","json","--no-pager"],capture_output=True,text=True,timeout=4,check=True)
            for line in reversed(logs.stdout.splitlines()):
                entry=json.loads(line)
                msg=entry.get("MESSAGE","")
                if isinstance(msg,str) and msg.startswith("fps="):
                    age=time.time()-int(entry["__REALTIME_TIMESTAMP"])/1e6
                    if 0<=age<=4:
                        result["metrics"]={k:v for k,v in (part.split("=",1) for part in msg.split() if "=" in part)}
                    break
        if pid>0:
            events=subprocess.run(
                ["journalctl","-u",SERVICE,"_PID="+str(pid),"-b",
                 r"--grep=^\[advanced\] (evaluation expiry suspected|falling back to HX Low|DMA-BUF recovery displaying video)",
                 "-n","8","-o","cat","--no-pager"],
                capture_output=True,text=True,timeout=4)
            if events.returncode==0:
                if "evaluation expiry suspected" in events.stdout:
                    result["license_status"]="suspected"
                if "falling back to HX Low" in events.stdout:
                    result["fallback"]="hx_low"
                elif "DMA-BUF recovery displaying video" in events.stdout:
                    result["recovery"]="dmabuf"
        result["temperature"]=round(int(Path("/sys/class/thermal/thermal_zone0/temp").read_text())/1000,1)
    except (OSError,ValueError,KeyError,subprocess.SubprocessError):
        pass
    try:
        p=subprocess.run(["vcgencmd","get_throttled"],capture_output=True,text=True,timeout=2,check=True)
        flags=int(p.stdout.strip().split("=",1)[1],16)
        result["power_flags"]=hex(flags)
        result["undervoltage"]=bool(flags&1)
        result["throttled"]=bool(flags&4)
        names=((0,"Unterspannung"),(1,"Takt gedeckelt"),(2,"gedrosselt"),(3,"Temperatur-Softlimit"))
        result["limits_now"]=[name for bit,name in names if flags&(1<<bit)]
        result["limits_since_boot"]=[name for bit,name in names if flags&(1<<(bit+16))]
    except (OSError,ValueError,IndexError,subprocess.SubprocessError):
        pass
    for block in ("arm","core","h264","isp"):
        try:
            p=subprocess.run(["vcgencmd","measure_clock",block],capture_output=True,text=True,timeout=2,check=True)
            result[block+"_mhz"]=round(int(p.stdout.strip().split("=",1)[1])/1e6)
        except (OSError,ValueError,IndexError,subprocess.SubprocessError):
            pass
    if core_clock_locked_by_uart():
        result["uart_core_lock"]=True
    try:
        result["governor"]=Path("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor").read_text().strip()
    except OSError:
        pass
    return result
def install_unit():
    if not UNIT.exists() or UNIT.read_text()!=UNIT_TEXT:
        tmp=UNIT.with_suffix(".tmp")
        tmp.write_text(UNIT_TEXT)
        tmp.chmod(0o644)
        tmp.replace(UNIT)
        ctl("daemon-reload")
def audio_enabled():
    return not (ROOT/"audio-muted").exists()

def set_audio_enabled(enabled):
    if enabled == audio_enabled():
        return
    muted = ROOT/"audio-muted"
    if enabled:
        muted.unlink()
    else:
        muted.touch()
    ctl("try-restart", SERVICE)

def stop_player():
    ctl("stop",SERVICE)
def start_player(source,profile):
    global state
    if not source or profile not in profiles: raise ValueError("Invalid selection")
    state={"source":source,"profile":profile}
    tmp=ROOT/"selection.tmp"
    tmp.write_text(json.dumps(state))
    tmp.replace(ROOT/"selection.json")
    ctl("restart",SERVICE)
NDI_CONFIG=Path("/etc/pindi/ndi-config.v1.json")
def ndi_env():
    env=os.environ.copy()
    if "NDI_CONFIG_DIR" not in env and NDI_CONFIG.is_file():
        env["NDI_CONFIG_DIR"]=str(NDI_CONFIG.parent)
    return env
def discover_sources():
    result=subprocess.run(["/usr/local/bin/pindi","--list"],capture_output=True,text=True,timeout=8,check=True,env=ndi_env())
    return list(dict.fromkeys(source for source in result.stdout.splitlines() if source))


def adjacent_source(sources,current,step):
    ordered=sorted(set(sources),key=lambda name:(name.casefold(),name))
    if not ordered:
        return None
    if current not in ordered:
        return ordered[0 if step>0 else -1]
    return ordered[(ordered.index(current)+step)%len(ordered)]


def switch_cec_source(step):
    sources=discover_sources()
    with lock:
        source=adjacent_source(sources,state["source"],step)
        if source and source!=state["source"]:
            start_player(source,state["profile"])
            ctl("enable",SERVICE)
            print(f"[CEC] Selected {source}; autostart enabled",flush=True)


# Linux input_event uses native time and alignment on both 32- and 64-bit Pi OS.
CEC_INPUT_EVENT=struct.Struct("@llHHi")
CEC_CHANNEL_STEP={0x192:1,0x193:-1}


def cec_channel_steps(data):
    for _,_,kind,key,value in CEC_INPUT_EVENT.iter_unpack(data):
        if kind==1 and value==1 and key in CEC_CHANNEL_STEP:
            yield CEC_CHANNEL_STEP[key]


def cec_input_devices(controller):
    inputs=[]
    for adapter in sorted(Path("/dev").glob("cec[0-9]*")):
        try:
            dev=adapter.stat().st_rdev
            parent=Path(f"/sys/dev/char/{os.major(dev)}:{os.minor(dev)}").resolve(strict=True).parent
            events=sorted(parent.glob("rc/rc*/input*/event*"))
            if not events:
                continue
            info=subprocess.run([controller,"-d",str(adapter)],capture_output=True,text=True,timeout=5,check=True)
            unconfigured=any(
                label.strip()=="Logical Addresses" and value.strip()=="0"
                for label,_,value in (line.partition(":") for line in info.stdout.splitlines())
            )
            if unconfigured:
                subprocess.run([controller,"-d",str(adapter),"--playback","--osd-name","PiNdiDecoder"],
                               capture_output=True,text=True,timeout=8,check=True)
            inputs.extend(Path("/dev/input")/event.name for event in events)
        except (OSError,subprocess.SubprocessError) as error:
            print(f"[CEC] {adapter}: {error}",flush=True)
    return inputs


def cec_remote(stop):
    controller=shutil.which("cec-ctl")
    if not controller:
        return
    while not stop.is_set():
        handles=[]
        try:
            for device in cec_input_devices(controller):
                handles.append(device.open("rb",buffering=0))
            if handles:
                print("[CEC] Listening for channel up/down",flush=True)
            while handles and not stop.is_set():
                readable,_,_=select.select(handles,[],[],1)
                for handle in readable:
                    data=handle.read(16*CEC_INPUT_EVENT.size)
                    if not data:
                        handles.remove(handle)
                        handle.close()
                        continue
                    for step in cec_channel_steps(data):
                        try:
                            switch_cec_source(step)
                        except (OSError,ValueError,subprocess.SubprocessError) as error:
                            print(f"[CEC] Source switch failed: {error}",flush=True)
        except (OSError,ValueError) as error:
            print(f"[CEC] Input unavailable: {error}",flush=True)
        finally:
            for handle in handles:
                handle.close()
        stop.wait(5)


def release_tools():
    if not ADVANCED_RELEASE_TOOLS:
        return None
    destination=ROOT/("advanced-tools-"+ADVANCED_RELEASE_ID)
    if not destination.is_dir():
        with tempfile.TemporaryDirectory(dir=ROOT) as directory:
            stage=Path(directory)
            for name,data in ADVANCED_RELEASE_TOOLS.items():
                tool=stage/name
                tool.write_bytes(base64.b64decode(data,validate=True))
                tool.chmod(0o700)
            stage.rename(destination)
    return destination

def advanced_service(tools):
    if not all((ADVANCED_RUNTIME/name).is_file()
               for name in ("pindi-advanced-hx-receive","libndi_advanced.so.6")):
        return None
    launcher=(tools or ADVANCED_RUNTIME)/"service.py"
    return launcher if launcher.is_file() else None

TUNING_STATE=Path("/run/pindi-tuning.json")
def read_tuning_state():
    try:
        saved = json.loads(TUNING_STATE.read_text())
    except FileNotFoundError:
        return {}
    if not isinstance(saved, dict) or not all(isinstance(k, str) and k.startswith("/sys/")
                                               and isinstance(v, str) for k, v in saved.items()):
        raise ValueError("Invalid tuning state")
    return saved

def write_tuning_state(saved):
    # /run is cleared at boot. An atomic replacement protects ExecStopPost if
    # the player is killed while journaling the next sysfs change.
    tmp = TUNING_STATE.with_suffix(".tmp")
    tmp.write_text(json.dumps(saved))
    tmp.replace(TUNING_STATE)

def tune_sysfs(saved, path, value):
    try:
        current = path.read_text().strip()
        if current == value:
            return
        name = str(path)
        if name not in saved:
            updated = {**saved, name: current}
            write_tuning_state(updated)
            saved[name] = current
        path.write_text(value + "\n")
        print(f"[tuning] {path}={value}", file=sys.stderr, flush=True)
    except OSError as error:
        print(f"[tuning] could not set {path}: {error}", file=sys.stderr, flush=True)

def apply_player_tuning():
    """Hold the clocks up while playing; ExecStopPost restores the saved values."""
    try:
        saved = read_tuning_state()
    except (OSError, ValueError) as error:
        print(f"[tuning] could not load original settings: {error}", file=sys.stderr, flush=True)
        return
    if os.environ.get("PINDI_CPU_GOVERNOR")!="0":
        for path in sorted(Path("/sys/devices/system/cpu").glob("cpu[0-9]*/cpufreq/scaling_governor")):
            try:
                available=path.with_name("scaling_available_governors")
                if available.is_file() and "performance" not in available.read_text().split():
                    continue
            except OSError:
                continue
            tune_sysfs(saved,path,"performance")
    # Optional Receive Packet Steering, e.g. PINDI_RPS_CPUS=e moves packet processing from CPU0 to CPUs 1-3.
    rps=os.environ.get("PINDI_RPS_CPUS","").strip().lower()
    if rps:
        if len(rps)<=8 and all(c in "0123456789abcdef" for c in rps):
            for path in sorted(Path("/sys/class/net").glob("*/queues/rx-*/rps_cpus")):
                if path.parts[-4]!="lo":
                    tune_sysfs(saved,path,rps)
        else:
            print(f"[tuning] ignoring PINDI_RPS_CPUS={rps!r}; expected a hex CPU mask such as e",file=sys.stderr,flush=True)

def restore_player_tuning():
    saved = read_tuning_state()
    pending = {}
    for name, value in saved.items():
        try:
            Path(name).write_text(value + "\n")
        except FileNotFoundError:
            continue  # The device was unplugged.
        except OSError as error:
            print(f"[tuning] could not restore {name}: {error}", file=sys.stderr, flush=True)
            pending[name] = value
    if pending:
        write_tuning_state(pending)
    else:
        TUNING_STATE.unlink(missing_ok=True)

def service_main():
    saved=json.loads((ROOT/"selection.json").read_text())
    source=saved["source"]
    profile=saved["profile"]
    if not isinstance(source,str) or not source or profile not in profiles:
        raise ValueError("Invalid selection")
    apply_player_tuning()
    env=ndi_env()
    tools=release_tools()
    if tools and audio_enabled() and env.get("PINDI_AUDIO")!="0":
        audio=tools/"pindi-hdmi-audio"
        if audio.is_file():
            try:
                subprocess.Popen([audio,source,str(os.getpid())],env=env)
            except OSError as error:
                print(f"HDMI audio unavailable: {error}",file=sys.stderr,flush=True)
    if tools and (tools/"libpindi-hwdec.so").is_file():
        env["PINDI_HWDEC_LIBRARY"]=str(tools/"libpindi-hwdec.so")
    if profile=="quality":
        advanced=advanced_service(tools)
        if advanced:
            python="/usr/bin/python3"
            # The systemd launcher owns the governor journal for this run.
            env["PINDI_CPU_GOVERNOR"]="0"
            env["PINDI_ADVANCED_RUNTIME"]=str(ADVANCED_RUNTIME)
            os.execve(python,[python,str(advanced),source],env)
    env["PINDI_BANDWIDTH"]="low" if profile=="performance" else "high"
    os.execve("/usr/local/bin/pindi",["/usr/local/bin/pindi","--diag",*profiles[profile],source],env)
import sys
if sys.argv[1:]==["--player-service"]:
    service_main()
if sys.argv[1:]==["--player-restore"]:
    restore_player_tuning()
    sys.exit(0)
def player_version(path="/usr/local/bin/pindi"):
    try:
        result=subprocess.run([str(path),"--version"],capture_output=True,text=True,timeout=3,check=True)
        version=result.stdout.strip()
        if version and len(version)<=128 and "\n" not in version:
            return version
    except (OSError,subprocess.SubprocessError):
        pass
    return "Unbekannt (älterer Build)"
BACKUP=ROOT/"rollback.tar"
TARGET=Path("/usr/local/bin/pindi")
UI=Path("/usr/local/bin/pindi-webui")
def save_backup():
    fd,tmp=tempfile.mkstemp(dir=ROOT)
    try:
        with os.fdopen(fd,"wb") as out:
            with tarfile.open(fileobj=out,mode="w") as tar:
                tar.add(TARGET,arcname="pindi",recursive=False)
                tar.add(UI,arcname="webui.py",recursive=False)
            out.flush()
            os.fsync(out.fileno())
        os.replace(tmp,BACKUP)
        fd_dir=os.open(ROOT,os.O_DIRECTORY)
        try: os.fsync(fd_dir)
        finally: os.close(fd_dir)
    finally:
        if os.path.exists(tmp): os.unlink(tmp)
def restore_backup():
    running=active()
    with tempfile.TemporaryDirectory(dir="/usr/local/bin") as directory:
        d=Path(directory)
        with tarfile.open(BACKUP,"r") as tar:
            for name in ("pindi","webui.py"):
                member=tar.getmember(name)
                if not member.isfile() or member.size>32*1024*1024:
                    raise ValueError("Invalid backup")
                (d/name).write_bytes(tar.extractfile(member).read())
                (d/name).chmod(0o755)
        compile((d/"webui.py").read_bytes(),str(UI),"exec")
        subprocess.run([str(d/"pindi"),"--version"],check=True,timeout=5,capture_output=True)
        stop_player()
        shutil.copy2(TARGET,d/"current-player")
        shutil.copy2(UI,d/"current-ui")
        try:
            os.replace(d/"pindi",TARGET)
            os.replace(d/"webui.py",UI)
            if running: start_player(state["source"],state["profile"])
        except Exception:
            os.replace(d/"current-player",TARGET)
            os.replace(d/"current-ui",UI)
            if running: start_player(state["source"],state["profile"])
            raise
    (ROOT/"installed-sha256").unlink(missing_ok=True)
    return player_version()
def update_player():
    base="https://github.com/chrisih/PiNdiDecoder/releases/latest/download/"
    try:
        model=Path("/proc/device-tree/model").read_text().rstrip("\0")
    except FileNotFoundError:
        model=""
    variant="pi4b" if model.startswith("Raspberry Pi 4 Model B") else "pi3b"
    name=f"pindi-{variant}-arm64-bookworm.tar.gz"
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
            member=next(m for m in tar.getmembers() if m.name in ("./pindi","pindi") and m.isfile())
            if member.size>32*1024*1024: raise ValueError("Binary too large")
            binary=tar.extractfile(member).read()
            member=next(m for m in tar.getmembers() if m.name in ("./webui.py","webui.py") and m.isfile())
            if member.size>1024*1024: raise ValueError("Web UI too large")
            ui_data=tar.extractfile(member).read()
            compile(ui_data,str(ui),"exec")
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
        if candidate.read_bytes()==target.read_bytes() and ui_data==ui.read_bytes():
            return player_version(target),active()
        subprocess.run([str(candidate),"--version"],check=True,timeout=5,capture_output=True)
        save_backup()
        shutil.copy2(ui,d/"ui-backup")
        running=active()
        shutil.copy2(target,d/"backup")
        stop_player()
        try:
            os.replace(candidate,target)
            os.replace(ui_candidate,ui)
            if running:
                start_player(state["source"],state["profile"])
                pid=ctl("show",SERVICE,"-p","MainPID","--value").stdout.strip()
                if not pid or pid=="0": raise ValueError("New player did not start")
                for _ in range(6):
                    time.sleep(2)
                    if not active() or ctl("show",SERVICE,"-p","MainPID","--value").stdout.strip()!=pid:
                        raise ValueError("New player exited or restarted")
        except Exception:
            stop_player()
            os.replace(d/"backup",target)
            os.replace(d/"ui-backup",ui)
            if running: start_player(state["source"],state["profile"])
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
        if self.path in ("/status", "/api/v1/status"):
            try:
                status = live_status()
                with lock:
                    status["selection"] = state.copy()
                self.reply(200,json.dumps(status),"application/json")
            except (OSError,subprocess.SubprocessError): self.reply(503,"{}","application/json")
            return
        if self.path in ("/sources", "/api/v1/sources"):
            try:
                self.reply(200,json.dumps(discover_sources()),"application/json")
            except (subprocess.SubprocessError,OSError):
                self.reply(503,"[]","application/json")
            return
        if self.path=="/password":
            self.reply(200,'''<!doctype html><html lang="de"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Passwort ändern</title><style>body{font:16px system-ui;background:#10151d;color:#eef2f7;max-width:480px;margin:40px auto;padding:20px}label,input,button{display:block;width:100%;box-sizing:border-box;margin:12px 0;padding:10px}a{color:#8abfff}</style><h1>Passwort ändern</h1><form method="post" action="/password"><input type="hidden" name="csrf" value="'''+csrf+'''"><label>Aktuelles Passwort<input type="password" name="current" autocomplete="current-password" required></label><label>Neues Passwort<input type="password" name="new" autocomplete="new-password" minlength="12" maxlength="128" required></label><label>Neues Passwort wiederholen<input type="password" name="repeat" autocomplete="new-password" required></label><button>Passwort speichern</button></form><a href="/">Zurück</a></html>''')
            return
        if self.path!="/": self.reply(404,"Not found"); return
        with lock:
            source=html.escape(state["source"],quote=True)
            options="".join('<option value="'+k+'" '+("selected" if k==state["profile"] else "")+'>'+v+'</option>' for k,v in [("performance","Performance – HX Low"),("quality","Qualität – HX High"),("software","Software – High")])
            status="Aktiv" if active() else "Gestoppt"
            audio_checked="checked" if audio_enabled() else ""
            autostart="checked" if ctl("is-enabled","--quiet",SERVICE,check=False).returncode==0 else ""
            version=html.escape(player_version())
        self.reply(200,'''<!doctype html><html lang="de"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>PiNdiDecoder</title><style>
*{box-sizing:border-box}body{margin:0;background:#10181d;color:#eef6f5;font:16px/1.5 system-ui,sans-serif}
main{max-width:880px;margin:auto;padding:clamp(16px,4vw,40px)}h1{font-size:clamp(2rem,6vw,3rem);letter-spacing:-.05em;margin:0}
form,details,figure{background:#1a282e;border:1px solid #354950;border-radius:12px;padding:18px;margin:12px 0}
.charts{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:10px}figure{margin:0}
output{display:block;font-size:1.55rem;font-weight:650}canvas{display:block;width:100%;height:48px}
label,summary{display:block;font-weight:600;margin:8px 0}summary{cursor:pointer}input,select,button{font:inherit;color:inherit;background:#101c21;border:1px solid #557078;border-radius:7px;padding:9px}
input:not([type=checkbox]),select{width:100%}button{cursor:pointer;margin:8px 4px 2px 0}button.primary{background:#95e3cb;color:#10271f;font-weight:700}
small{color:#bbcccd}a{color:#a7e6d3}.switch{appearance:none;vertical-align:middle;width:3rem;height:1.65rem;border-radius:1rem;background:#394a51;cursor:pointer;padding:2px}.switch:before{content:"";display:block;width:1.2rem;height:1.2rem;border-radius:100%;background:white}.switch:checked{background:#19765f}.switch:checked:before{transform:translateX(1.25rem)}
</style><main><h1>PiNdiDecoder</h1><small>Installierte Player-Version: '''+version+'''</small><p>Player: '''+status+'''</p><section class="charts" aria-label="Messwerte seit Seitenaufruf"><figure><figcaption>Temperatur</figcaption><output id="temperature-value">—</output><canvas aria-hidden="true" id="temperature" width="360" height="80"></canvas></figure><figure><figcaption>CPU (Player)</figcaption><output id="cpu-value">—</output><canvas aria-hidden="true" id="cpu" width="360" height="80"></canvas></figure><figure><figcaption>HDMI-Bildrate</figcaption><output id="fps-value">—</output><canvas aria-hidden="true" id="fps" width="360" height="80"></canvas></figure></section><small>Verlauf der letzten 5 Minuten seit Seitenaufruf</small><details><summary>Live-Diagnose</summary><pre id="live" style="white-space:pre-wrap">Live-Diagnose lädt…</pre></details><form method="post"><input type="hidden" name="csrf" value="'''+csrf+'''"><label><a href="https://ndi.video/" style="color:#8abfff">NDI®</a>-Quelle</label><input name="source" id="source" value="'''+source+'''" required><label for="sources">Gefundene Quellen</label><select id="sources" onchange="document.getElementById('source').value=this.value"><option value="">Quelle auswählen</option></select><button type="button" onclick="scan()">Quellen suchen</button><small id="scan"></small><label>Profil</label><select name="profile">'''+options+'''</select><label><input style="width:auto" type="checkbox" name="autostart" value="1" '''+autostart+'''> Wiedergabe beim Booten starten</label><button class="primary" name="action" value="start">Übernehmen / Starten</button><button name="action" value="stop" formnovalidate>Stoppen</button><button name="action" value="update" formnovalidate>GitHub-Update installieren</button><button name="action" value="rollback" formnovalidate>Vorherige Version wiederherstellen</button></form><form method="post"><input type="hidden" name="csrf" value="'''+csrf+'''"><label><input class="switch" role="switch" onchange="this.form.requestSubmit()" type="checkbox" name="audio" value="1" '''+audio_checked+'''> HDMI-Ton für alle Quellen aktivieren</label><input type="hidden" name="action" value="audio"><noscript><button>Toneinstellung speichern</button></noscript></form><p><a style="color:#8abfff" href="/password">Passwort ändern</a></p><small>NDI® is a registered trademark of Vizrt NDI AB.</small></main><script>const historyMs=300000, series={};
function plot(id,raw,unit,minScale){
 const now=Date.now(), value=raw==null||raw===""?NaN:Number(raw);
 const points=series[id]=(series[id]||[]).filter(p=>now-p.t<historyMs);
 points.push({t:now,v:value});
 document.getElementById(id+"-value").textContent=Number.isFinite(value)?value.toLocaleString("de-DE")+" "+unit:"—";
 const canvas=document.getElementById(id), ctx=canvas.getContext("2d");
 const scale=Math.max(minScale,...points.filter(p=>Number.isFinite(p.v)).map(p=>p.v));
 ctx.clearRect(0,0,canvas.width,canvas.height);ctx.strokeStyle="#88dec4";ctx.lineWidth=3;ctx.beginPath();
 let previous=0;
 for(const p of points){
   if(!Number.isFinite(p.v)){previous=0;continue}
   const x=canvas.width*(1-(now-p.t)/historyMs), y=canvas.height-2-(canvas.height-4)*p.v/scale;
   if(previous && p.t-previous<15000)ctx.lineTo(x,y);else ctx.moveTo(x,y);
   previous=p.t;
 }
 ctx.stroke();
}
function charts(a,m){plot("temperature",a.temperature,"°C",85);plot("cpu",m.cpu_pct,"%",100);plot("fps",m.display_fps,"fps",30)}
async function live(){let e=document.getElementById("live");try{let r=await fetch("/status");if(!r.ok)throw Error();let a=await r.json(),m=a.metrics||{};charts(a,m);e.textContent=["Dienst: "+a.service,"Lizenz: "+(a.license_status==="suspected"?"Ablauf vermutet (nicht bestätigt)":"Kein Ablaufverdacht"),"Wiedergabe: "+(a.fallback==="hx_low"?"HX Low":a.recovery==="dmabuf"?"DMA-BUF wiederhergestellt":m.output??"—"),"Empfang: "+(m.fps??"—")+" FPS","HDMI: "+(m.display_fps??"—")+" FPS","Latenz lokal p50/p95: "+(m.age_p50_ms??"—")+" / "+(m.age_p95_ms??"—")+" ms"+(m.age_kind==="estimate"?" (geschätzt)":""),...(m.decode_p50_ms?["Decoder p50/p95: "+m.decode_p50_ms+" / "+m.decode_p95_ms+" ms"]:[]),"CPU (Prozess): "+(m.cpu_pct??"—")+" %",...(m.irq_cpu_max_pct?["IRQ-Last max.: "+(+m.irq_cpu_max_pct).toFixed(1)+" % (CPU "+m.irq_cpu+")"]:[]),"CPU-Takt: "+(a.arm_mhz??"—")+" MHz ("+(a.governor??"—")+")",...(a.core_mhz!==undefined?["GPU-Takt Core/H.264/ISP: "+a.core_mhz+" / "+(a.h264_mhz??"—")+" / "+(a.isp_mhz??"—")+" MHz (0 = Block ruht)"]:[]),...(a.uart_core_lock?["Hinweis: enable_uart=1 hält den GPU-Core auf 250 MHz (siehe README)"]:[]),"Temperatur: "+(a.temperature??"—")+" °C","SDK-Verluste: "+(m.sdk_video_drops??"—"),"Warteschlange: "+(m.queue_video??"—"),"Neustarts: "+a.restarts,"Leistungsgrenzen jetzt: "+(a.limits_now===undefined?"—":a.limits_now.join(", ")||"keine"),"Leistungsgrenzen seit Boot: "+(a.limits_since_boot===undefined?"—":a.limits_since_boot.join(", ")||"keine"),"Hardware-Flags: "+(a.power_flags??"—")].join("\\n")}catch(x){charts({},{});e.textContent="Diagnose nicht verfügbar"}finally{setTimeout(live,3000)}}live();async function scan(){let s=document.getElementById("scan");s.textContent="Suche läuft…";try{let r=await fetch("/sources");if(!r.ok)throw Error();let a=await r.json();let d=document.getElementById("sources");let input=document.getElementById("source");
d.replaceChildren(new Option("Quelle auswählen",""));
for(const name of a)d.add(new Option(name,name));
if(a.length===1 && !input.value)input.value=a[0];
d.value=a.includes(input.value)?input.value:"";
s.textContent=a.length+" Quellen gefunden";}catch(e){s.textContent="Suche fehlgeschlagen"}}scan()</script></html>''')
    def api_command(self):
        def respond(code, payload):
            self.reply(code, json.dumps(payload), "application/json")
        if self.path not in ("/api/v1/source", "/api/v1/reboot"):
            respond(404, {"error": "Unknown endpoint"})
            return
        if self.headers.get("Origin") is not None:
            respond(403, {"error": "Browser-origin commands are disabled"})
            return
        if self.headers.get_content_type() != "application/json":
            respond(415, {"error": "Expected application/json"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 8192:
                raise ValueError("Expected a JSON body of up to 8192 bytes")
            body = json.loads(self.rfile.read(length).decode("utf-8"))
            if self.path == "/api/v1/reboot":
                if body != {}:
                    raise ValueError("Expected an empty JSON object")
                ctl("--no-block", "reboot")
                respond(202, {"reboot": "requested"})
                return
            if not isinstance(body, dict) or set(body) != {"source"}:
                raise ValueError("Expected a source name")
            source = body["source"]
            if not isinstance(source, str) or not source.strip() or len(source) > 512 or any(ord(c)<32 for c in source):
                raise ValueError("Invalid source name")
            with lock:
                start_player(source, state["profile"])
                selected = state.copy()
            respond(200, selected)
        except (ValueError, RecursionError) as error:
            respond(400, {"error": str(error)})
        except (OSError, subprocess.SubprocessError):
            respond(503, {"error": "Player control unavailable"})

    def do_POST(self):
        global token,csrf
        if not self.authorized(): return
        if self.path.startswith("/api/"):
            self.api_command()
            return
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
                if action=="stop":
                    ctl("disable",SERVICE)
                    stop_player()
                elif action=="rollback":
                    after=restore_backup()
                    self.reply(200,html.escape("Wiederhergestellt: "+after)+' <a href="/">Neu laden</a>')
                    self.wfile.flush()
                    ctl("--no-block","restart","pindi-webui.service")
                    return
                elif action=="update":
                    before=player_version()
                    after,running=update_player()
                    message="Update installiert" if before!=after else "Version unverändert (erneut installiert)"
                    self.reply(200,html.escape(message+": "+before+" → "+after)+'<p>Webinterface startet neu. <a href="/">Neu laden</a></p>')
                    self.wfile.flush()
                    subprocess.run(["systemctl","--no-block","restart","pindi-webui.service"],check=True,timeout=5)
                    return
                elif action=="audio":
                    set_audio_enabled(form.get("audio")==["1"])
                elif action=="start":
                    source=form["source"][0].strip()
                    profile=form["profile"][0]
                    if not source or len(source)>512 or profile not in profiles: raise ValueError()
                    start_player(source,profile)
                    ctl("enable" if form.get("autostart")==["1"] else "disable",SERVICE)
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
install_unit()
server=ThreadingHTTPServer(("0.0.0.0",8080),Handler)
cec_stop=threading.Event()
try:
    resume=ROOT/"resume-after-update"
    if resume.exists():
        resume.unlink()
        if state["source"]: start_player(state["source"],state["profile"])
    if os.environ.get("PINDI_CEC")!="0":
        threading.Thread(target=cec_remote,args=(cec_stop,),daemon=True).start()
    server.serve_forever()
except KeyboardInterrupt: pass
finally:
    cec_stop.set()
    server.server_close()

