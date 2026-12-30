"""Runs loss_selftest.exe against a real server with a bad connection in between (the server repo's tools/netem.py).

  python test/loss_test.py <loss_selftest.exe> <opentruck_server.exe> <server tools folder> [loss %]

Exit code 0 = passed. About 25 s.
"""
import os, shutil, subprocess, sys, tempfile, time

client, server, tools = (os.path.abspath(a) for a in sys.argv[1:4])
loss = sys.argv[4] if len(sys.argv) > 4 else "30"
folder = tempfile.mkdtemp(prefix="ot_loss_")
quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
running = [
    subprocess.Popen([server, "--config", "off", "--port", "43211", "--http", "off", "--plugins", "off", "--public-map", "off",
                      "--prop-roles", "all", "--layouts", folder, "--cmd", os.path.join(folder, "cmd.txt")], **quiet),
    subprocess.Popen([sys.executable, os.path.join(tools, "netem.py"), "--listen", "127.0.0.1:43212", "--server", "127.0.0.1:43211",
                      "--delay", "40", "--jitter", "30", "--loss", loss, "--dup", "10"], **quiet)]
try:
    time.sleep(1)
    result = subprocess.run([client, "127.0.0.1", "43212", os.path.join(folder, "test.key")], timeout=60)
finally:
    for process in running:
        process.kill()
        process.wait()
    shutil.rmtree(folder, ignore_errors=True)
sys.exit(result.returncode)
