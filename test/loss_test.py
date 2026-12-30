"""Runs loss_selftest.exe against a real server with a bad connection in between (the server repo's tools/netem.py).

  python test/loss_test.py <loss_selftest.exe> <opentruck_server.exe> <server tools folder> [loss %] [first port]

Exit code 0 = passed. About 25 s.
"""
import os, shutil, subprocess, sys, tempfile, time

client, server, tools = (os.path.abspath(a) for a in sys.argv[1:4])
loss = sys.argv[4] if len(sys.argv) > 4 else "30"
port = int(sys.argv[5]) if len(sys.argv) > 5 else 43211
folder = tempfile.mkdtemp(prefix="ot_loss_")
quiet = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
running = [
    subprocess.Popen([server, "--config", "off", "--port", str(port), "--http", "off", "--plugins", "off", "--public-map", "off",
                      "--prop-roles", "all", "--layouts", folder, "--cmd", os.path.join(folder, "cmd.txt")], **quiet),
    subprocess.Popen([sys.executable, os.path.join(tools, "netem.py"), "--listen", f"127.0.0.1:{port + 1}", "--server", f"127.0.0.1:{port}",
                      "--delay", "40", "--jitter", "30", "--loss", loss, "--dup", "10"], **quiet)]
try:
    time.sleep(1)
    result = subprocess.run([client, "127.0.0.1", str(port + 1), os.path.join(folder, "test.key")], timeout=60)
finally:
    for process in running:
        process.kill()
        process.wait()
    shutil.rmtree(folder, ignore_errors=True)
sys.exit(result.returncode)
