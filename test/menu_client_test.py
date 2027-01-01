"""Runs menu_client.exe against a real server with a bad connection in between, and looks at what the plugin on the server got.

  python test/menu_client_test.py <menu_client.exe> <opentruck_server.exe> <server tools folder> [loss %] [first port]

Exit code 0 = passed. About 15 s.
"""
import os, re, shutil, subprocess, sys, tempfile, time

client, server, tools = (os.path.abspath(a) for a in sys.argv[1:4])
loss = sys.argv[4] if len(sys.argv) > 4 else "25"
port = int(sys.argv[5]) if len(sys.argv) > 5 else 43350
folder = tempfile.mkdtemp(prefix="ot_menu_")
shutil.copytree(os.path.join(tools, "plugin_tests", "menu"), os.path.join(folder, "plugins", "menu"))
quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
log = open(os.path.join(folder, "log.txt"), "wb")
running = [
    subprocess.Popen([server, "--config", "off", "--port", str(port), "--http", "off", "--plugins", os.path.join(folder, "plugins"),
                      "--public-map", "off", "--layouts", folder, "--cmd", os.path.join(folder, "cmd.txt")], stdout=log, stderr=subprocess.STDOUT),
    subprocess.Popen([sys.executable, os.path.join(tools, "netem.py"), "--listen", f"127.0.0.1:{port + 1}", "--server", f"127.0.0.1:{port}",
                      "--delay", "40", "--jitter", "30", "--loss", loss, "--dup", "10"], **quiet)]
try:
    time.sleep(1)
    failed = subprocess.run([client, "127.0.0.1", str(port + 1), os.path.join(folder, "test.key")], timeout=100).returncode
finally:
    for process in running:
        process.kill()
        process.wait()
    log.close()
    text = open(os.path.join(folder, "log.txt"), encoding="utf-8", errors="replace").read()
    shutil.rmtree(folder, ignore_errors=True)
got = re.findall(r"event \d+ menus (.*)", text)
values = "city=la:string fast=true:boolean note=typed:string pay=%d:number"
want = [f"click send row nil [{values % (250 + i)}]" for i in range(5)] + [f"click drivers row 1 [{values % 254}]", f"change city row nil [{values % 254}]"]
ok = [g.strip() for g in got] == want
print("PASS" if ok else "FAIL", "the plugin got every press once, in order, with the values")
if not ok or failed:
    print("\n".join(got), text[-1500:], sep="\n")
sys.exit(failed + (not ok))
