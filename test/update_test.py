"""Builds update_selftest with a throwaway release key and runs it against sites signed with that key (docs/16).

  python test/update_test.py <build dir>

<build dir>: a CMake build folder of the client. Only its update_selftest gets the throwaway key. Exit code 0 = passed.
"""
import functools, hashlib, http.server, os, shutil, subprocess, sys, tempfile, threading, time

build = os.path.abspath(sys.argv[1])
release = os.path.join(build, "Release")


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def make_site(folder, key, serial, core):
    os.makedirs(os.path.join(folder, "files"))
    with open(os.path.join(folder, "files", "opentruck_core.dll"), "wb") as f:
        f.write(core)
    lines = ["opentruck-manifest 1", "build test", "api 1", f"file opentruck_core.dll {hashlib.sha256(core).hexdigest()} "
             f"{len(core)} files/opentruck_core.dll"]
    if serial is not None:
        lines.insert(3, f"serial {serial}")
    manifest = os.path.join(folder, "manifest.txt")
    with open(manifest, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    run(os.path.join(release, "ot_sign.exe"), "sign", key, manifest)


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


root = tempfile.mkdtemp(prefix="ot_update_")
key = os.path.join(root, "throwaway.key")
run("cmake", "--build", build, "--config", "Release", "--target", "ot_sign")
public = run(os.path.join(release, "ot_sign.exe"), "keygen", key).strip()
run("cmake", f"-DOT_UPDATE_TEST_PUBKEY={public}", build)
try:
    run("cmake", "--build", build, "--config", "Release", "--target", "update_selftest")
finally:
    run("cmake", "-DOT_UPDATE_TEST_PUBKEY=", build)
now = int(time.time())
site = os.path.join(root, "site")
for name, serial, core in (("new", now + 60, b"new core"), ("middle", now + 30, b"middle core"),
                           ("before", 1000, b"before core"), ("none", None, b"none core")):
    make_site(os.path.join(site, name), key, serial, core)
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), functools.partial(Quiet, directory=site))
threading.Thread(target=server.serve_forever, daemon=True).start()
url = f"http://127.0.0.1:{server.server_address[1]}/"
test = os.path.join(release, "update_selftest.exe")
jobs = [subprocess.Popen(args, stdout=subprocess.PIPE, text=True) for args in
        ([test, url + "new/", os.path.join(root, "basic")], [test, "--downgrade", url, os.path.join(root, "downgrade")])]
failed = 0
for job in jobs:
    print(job.communicate(timeout=120)[0])
    failed += job.returncode != 0
server.shutdown()
shutil.rmtree(root, ignore_errors=True)
print("FAILED" if failed else "both passed")
sys.exit(failed)
