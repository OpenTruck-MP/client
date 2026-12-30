"""Trucks with the longest possible parts lists: do the others get all of it?

  python test/long_list_test.py <long_list.exe> <opentruck_server.exe> [opentruck_server.exe from before 2026-12-29]

Uses ports 43245 and 43246, about 40 s with an old server. Exit code = failures.
"""
import os, shutil, subprocess, sys, tempfile, threading, time

client = os.path.abspath(sys.argv[1])
folder, fails = tempfile.mkdtemp(prefix="ot_long_"), []


def test(server, port, what, secs):
    data = os.path.join(folder, str(port))
    os.makedirs(data)
    srv = subprocess.Popen([os.path.abspath(server), "--config", "off", "--port", str(port), "--http", "off", "--plugins", "off", "--public-map", "off", "--layouts", data,
                            "--cmd", data + "/cmd.txt"], stdout=subprocess.DEVNULL)
    try:
        time.sleep(0.7)
        recv = subprocess.Popen([client, "recv", str(port), data + "/r.key", str(secs)], stdout=subprocess.PIPE, text=True)
        time.sleep(1)  # so it hears the parts as they come, not from the server's memory
        send = subprocess.Popen([client, "send", str(port), data + "/s.key", str(secs)])
        out = recv.communicate()[0].strip()
        send.kill()
        send.wait()
        print("FAIL" if recv.returncode else "PASS", what, out, flush=True)
        if recv.returncode:
            fails.append(what)
    finally:
        srv.kill()
        srv.wait()


threads = [threading.Thread(target=test, args=(exe, 43245 + i, what, 45)) for i, (exe, what) in enumerate(zip(sys.argv[2:4], ("this server:", "older server:")))]
[t.start() for t in threads]
[t.join() for t in threads]
shutil.rmtree(folder, ignore_errors=True)
sys.exit(len(fails))
