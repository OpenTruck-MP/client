"""The recovery code in the client, against a real server: made while playing, used on a new PC and after a theft.

  python test/recovery_client_test.py <recovery_client.exe> <opentruck_server.exe>

Uses ports 43235 to 43237. Prints PASS/FAIL per check, exit code = failures. About 25 s.
"""
import os, re, shutil, subprocess, sys, tempfile, threading, time

client, server = (os.path.abspath(a) for a in sys.argv[1:3])
folder = tempfile.mkdtemp(prefix="ot_recovery_")
running, fails = [], []


def check(ok, what, more=""):
    print("PASS" if ok else "FAIL", what, "" if ok else more, flush=True)
    if not ok:
        fails.append(what)


def start(port, *args):
    layouts = os.path.join(folder, "srv%d" % port)
    os.makedirs(layouts, exist_ok=True)
    log = open(layouts + "/server.log", "a")
    running.append(subprocess.Popen([server, "--config", "off", "--port", str(port), "--http", "off", "--plugins", "off", "--public-map", "off", "--max-per-ip", "0",
                                     "--layouts", layouts, "--cmd", layouts + "/cmd.txt", *args], stdout=log, stderr=log))
    time.sleep(0.7)
    return layouts


def play(pc, port, *more, seconds=2.5):
    data = os.path.join(folder, pc)
    os.makedirs(data, exist_ok=True)
    out = subprocess.run([client, data + "\\", str(port), str(seconds), *more], capture_output=True, text=True, timeout=60).stdout
    found = re.search(r"RESULT id=(\d+) joins=(\d+) said=(\d+) key=(\S*) have=(\d) failed=(\d) shown=(\d)", out)
    got = dict(zip(("id", "joins", "said"), map(int, found.groups()[:3])), key=found[4], have=found[5] == "1", failed=found[6] == "1", shown=found[7] == "1") if found else {}
    return {"id": 0, "joins": 0, "said": 0, "key": "", **got, "out": out}


def text(path):
    with open(path, errors="replace") as f:
        return f.read()


def test_story():
    srv = start(43235, "--recovery-wait", "0")
    first = play("pc", 43235, "make")
    code = re.search(r"CODE (\S+)", first["out"])[1]
    check(re.fullmatch(r"([0-9A-Z]{4}-){8}[0-9A-Z]{4}", code) and first["said"] == 1 and first["joins"] == 1, "a code made while playing, the server knows it", first["out"])
    check(first["have"] and not first["shown"], "it's gone from memory once it's written down")
    kept = "".join(text(os.path.join(folder, "pc", f)) for f in os.listdir(os.path.join(folder, "pc")))
    check(code not in kept and code.replace("-", "") not in kept and first["out"].count(code) == 1, "and not in a file or in the log")
    shutil.copytree(os.path.join(folder, "pc"), os.path.join(folder, "thief"))
    wrong = play("pc", 43235, "use", code[:-1] + ("A" if code[-1] != "A" else "B"))
    check(wrong["failed"] and wrong["key"] == first["key"] and wrong["said"] == 1, "a typo changes nothing", wrong["out"])
    back = play("pc", 43235, "use", code.lower().replace("-", " "), seconds=4)
    check(back["key"] not in ("", first["key"]) and back["id"] and back["said"] == 1, "the code makes a new key and the server gives it the account", back["out"])
    check("%s (now %s)" % (first["key"], back["key"]) in text(srv + "/server.log"), "it is the same account", text(srv + "/server.log")[-600:])
    check(os.path.exists(os.path.join(folder, "pc", "identity-%s.key" % first["key"])), "the old key file is still there")
    check(not play("thief", 43235)["id"], "the thief is out")
    again = play("pc", 43235)
    check(re.search(r"PING ([1-9]|[1-9]\d)\n", again["out"]), "it measures its ping", again["out"])
    check(again["id"] and again["joins"] == 1 and again["key"] == back["key"], "the owner joins as always", again["out"])
    new = play("newpc", 43235, "use", code, seconds=4)
    check(new["id"] and new["said"] == 1 and "%s (now %s)" % (first["key"], new["key"]) in text(srv + "/server.log"), "on a new PC the code gives that PC's key the account", new["out"])


def test_young():
    start(43236)
    first = play("a", 43236, "make")
    other = play("b", 43236, "use", re.search(r"CODE (\S+)", first["out"])[1], seconds=4)
    check(other["id"] and other["said"] == 4, "a code that's new on a server: the host is asked, the player stays in", other["out"])


try:
    tests = [threading.Thread(target=t) for t in (test_story, test_young)]
    [t.start() for t in tests]
    [t.join() for t in tests]
finally:
    for p in running:
        p.kill()
        p.wait()
    shutil.rmtree(folder, ignore_errors=True)
print(len(fails), "failed")
sys.exit(len(fails))
