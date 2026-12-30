"""Updates across game restarts with autoconnect on (docs/16), with the real DLLs but without the game.

  python test/update_restart.py <key file> <Release dir> <old dir> <new dir>

old dir and new dir each hold opentruck.dll and opentruck_core.dll from two clean builds (a -dirty build never updates)
whose update_pubkey.txt is <key file>'s public half. Use a throwaway key: ot_sign keygen. <Release dir>: ot_sign.exe and
plugin_run.exe. Each case has its own data folder, a local update server and a local UDP socket as the game server, so
nothing here touches a real install or server. The cases run side by side. Exit code 0 = passed.
"""
import functools, hashlib, http.server, os, shutil, socket, subprocess, sys, tempfile, threading, time
from concurrent.futures import ThreadPoolExecutor

key, release, old, new = (os.path.abspath(a) for a in sys.argv[1:5])
DLLS = ("opentruck.dll", "opentruck_core.dll")


def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def make_site(folder):
    os.makedirs(os.path.join(folder, "files"))
    lines = ["opentruck-manifest 1", "build test-new", "api 1", f"serial {int(time.time())}"]
    for name in DLLS:
        path = shutil.copy(os.path.join(new, name), os.path.join(folder, "files"))
        lines.append(f"file {name} {sha(path)} {os.path.getsize(path)} files/{name}")
    manifest = os.path.join(folder, "manifest.txt")
    with open(manifest, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    subprocess.run([os.path.join(release, "ot_sign.exe"), "sign", key, manifest], check=True, stdout=subprocess.DEVNULL)
    return http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Quiet, directory=folder))


class Install:
    def __init__(self, root, name, site_port, game_port):
        self.local, self.game = os.path.join(root, name, "local"), os.path.join(root, name, "game")
        self.data = os.path.join(self.local, "opentruck")
        self.core, self.plugin = os.path.join(self.data, "core", DLLS[1]), os.path.join(self.game, DLLS[0])
        self.log_path, self.log_at = os.path.join(self.data, "opentruck.log"), 0
        os.makedirs(os.path.dirname(self.core))
        os.makedirs(self.game)
        shutil.copy(os.path.join(old, DLLS[0]), self.plugin)
        shutil.copy(os.path.join(old, DLLS[1]), self.core)
        with open(os.path.join(self.data, "config.ini"), "w") as f:
            f.write(f"server = 127.0.0.1\nport = {game_port}\nname = test\nautoconnect = 1\noverlay = 0\nupload_logs = 0\n"
                    f"auto_update = 1\nupdate_url = http://127.0.0.1:{site_port}/\n")

    def run(self, seconds, *commands):
        """One game start and quit; returns what it logged."""
        subprocess.run([os.path.join(release, "plugin_run.exe"), self.plugin, str(seconds), *commands], check=True,
                       env={**os.environ, "LOCALAPPDATA": self.local}, timeout=seconds + 60)
        with open(self.log_path, encoding="utf-8", errors="replace") as f:
            f.seek(self.log_at)
            text = f.read()
            self.log_at = f.tell()
        return text


def restart(inst, first_core):
    """Joins at once, downloads after 15 s while on the server, quits, starts again."""
    out = []
    log = inst.run(20)
    out.append(("joined before the download", 0 <= log.find("auto: connecting") < log.find("[update] downloading")))
    out.append(("no reload while on the server", sha(inst.core) == first_core and "core generation 2" not in log))
    out.append(("the new plugin is in place", sha(inst.plugin) == sha(os.path.join(new, DLLS[0]))))
    second = inst.run(3)
    out.append(("the restart ends up on the new core", sha(inst.core) == sha(os.path.join(new, DLLS[1])) and
                second.count("[core] init (build") == 1 and "auto: connecting" in second))
    return out, log + "---- restart\n" + second


def asked(inst, first_core):
    """`update install` while on the server."""
    log = inst.run(8, "3:update install")
    return [("installs at once and stays on the server", sha(inst.core) == sha(os.path.join(new, DLLS[1])) and
             "you asked for an update: installed" in log and "reconnecting to" in log)], log


def main():
    root = tempfile.mkdtemp(prefix="ot_restart_")
    site = make_site(os.path.join(root, "site"))
    threading.Thread(target=site.serve_forever, daemon=True).start()
    game = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)  # never answers: the client keeps trying to join
    game.bind(("127.0.0.1", 0))
    ports = site.server_address[1], game.getsockname()[1]
    first_core, failed = sha(os.path.join(old, DLLS[1])), 0
    cases = [restart] + ([asked] if "--asked" in sys.argv else [])  # an old build before beta-2 fails `asked`
    with ThreadPoolExecutor() as pool:
        jobs = [(case, pool.submit(case, Install(root, case.__name__, *ports), first_core)) for case in cases]
        for case, job in jobs:
            results, log = job.result()
            print(f"== {case.__name__}")
            print("\n".join(line for line in log.splitlines() if any(t in line for t in ("----", "update", "init (", "auto:", "generation"))))
            for what, ok in results:
                print(f"  {'ok' if ok else 'FAILED'}: {what}")
                failed += not ok
    site.shutdown()
    shutil.rmtree(root, ignore_errors=True)
    print("FAILED" if failed else "all passed")
    return bool(failed)


sys.exit(main())
