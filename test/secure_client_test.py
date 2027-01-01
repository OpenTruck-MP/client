"""The client's secure login against real servers: which server it believes, and that old servers still work.

  python test/secure_client_test.py <secure_client.exe> <opentruck_server.exe> <server tools folder> [opentruck_server.exe from before the secure login]

Uses ports 43220 to 43244. Prints PASS/FAIL per check, exit code = failures. About 35 s.
"""
import os, re, shutil, socket, struct, subprocess, sys, tempfile, threading, time

client, server, tools = (os.path.abspath(a) for a in sys.argv[1:4])
old_server = os.path.abspath(sys.argv[4]) if len(sys.argv) > 4 else None
folder = tempfile.mkdtemp(prefix="ot_client_")
running, fails, lock = [], [], threading.Lock()


def check(ok, what, more=""):
    with lock:
        print("PASS" if ok else "FAIL", what, "" if ok else more, flush=True)
        if not ok:
            fails.append(what)


def start(port, layouts, exe=server, *args):
    os.makedirs(os.path.join(folder, layouts), exist_ok=True)
    log = open(os.path.join(folder, layouts, "server.log"), "a")
    p = subprocess.Popen([exe, "--config", "off", "--port", str(port), "--http", "off", "--plugins", "off", "--public-map", "off", "--max-per-ip", "0",
                          "--layouts", os.path.join(folder, layouts), "--cmd", os.path.join(folder, layouts, "cmd.txt"), *args], stdout=log, stderr=log)
    running.append(p)
    time.sleep(0.7)
    return p


def stop(p):
    p.kill()
    p.wait()


def join(port, who, seconds=2.0, *more, host="127.0.0.1", records=""):
    out = subprocess.run([client, host, str(port), os.path.join(folder, who + ".key"), os.path.join(folder, who + ".known"), str(seconds), *more],
                         capture_output=True, text=True, timeout=60, env={**os.environ, "SERVER_PASSWORDS": os.path.join(folder, who + ".passwords"), "SRV_RECORDS": os.path.join(folder, records or "none")}).stdout
    found = re.search(r"RESULT id=(\d+) joins=(\d+) server=(\S+) stopped=(\d)", out)
    if not found:
        return 0, 0, "-", False, out
    return int(found[1]), int(found[2]), found[3], found[4] == "1", out


def text(name):
    try:
        with open(os.path.join(folder, name), errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def test_known():
    a = start(43220, "a")
    first = join(43220, "ann")
    check(first[0] and first[2] != "-" and first[2] in text("a/server.log"), "a new server: secure login, and both show the same server key", first[4])
    check("127.0.0.1:43220 " in text("ann.known"), "it is remembered")
    stop(a)
    a = start(43220, "a")
    check(join(43220, "ann")[2] == first[2], "after a restart it's still the known one")
    stop(a)
    b = start(43220, "b")
    before = text("ann.known")
    other = join(43220, "ann")
    check(not other[0] and other[3] and "joined from" not in text("b/server.log"), "another server at that address: the client stops", other[4])
    check(text("ann.known") == before, "and doesn't take the new key by itself")
    yes = join(43220, "ann", 3, "trust")
    check(yes[0] and yes[2] != first[2], "until the player says so", yes[4])
    check(join(43220, "ann")[0] and not join(43220, "ann")[3], "then it's the known one")
    stop(b)


def test_old_server():
    if not old_server:
        return
    a = start(43221, "o1", old_server)
    got = join(43221, "bob", 4)
    check(not got[0] and got[3] and "this is an old server" in got[4], "a server from before: the client asks the player first", got[4])
    check(not re.search(r"'secure' key [0-9a-f]{16}", text("o1/server.log")), "and doesn't sign anything")
    got = join(43221, "bob", 7, "trust")
    check(got[0] and got[1] == 1 and got[2] == "-" and "key" in text("o1/server.log"), "the player says yes: the old login works", got[4])
    got = join(43221, "bob")
    check(got[0] and not got[3] and "127.0.0.1:43221 old" in text("bob.known"), "and isn't asked again", got[4])
    stop(a)
    a = start(43221, "o2")
    check(join(43221, "bob")[2] != "-", "once it's updated the client uses the new login")
    check("old\n" not in text("bob.known").split("fine.\n")[-1], "and forgets the yes")
    stop(a)
    a = start(43221, "o3", old_server)
    got = join(43221, "bob", 7)
    check(not got[0] and got[3], "from then on the old login isn't taken from it", got[4])
    log = text("o3/server.log")
    check(not re.search(r"'secure' key [0-9a-f]{16}", log), "and it never got a signature for the old one")
    got = join(43221, "bob", 9, "trust")
    check(got[0] and got[2] == "-", "until the player says so", got[4])
    stop(a)


class Between(threading.Thread):
    """Somebody on the way: passes packets on and changes them with `change(packet, up)` -> list of packets to send."""

    def __init__(self, port, to, change):
        super().__init__(daemon=True)
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(("127.0.0.1", port))
        self.up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.up.bind(("127.0.0.1", 0))
        self.to, self.change, self.client, self.inject = ("127.0.0.1", to), change, None, b""
        for s in (self.s, self.up):
            s.settimeout(0.005)
        self.start()

    def run(self):
        while True:
            for s, up in ((self.s, True), (self.up, False)):
                try:
                    data, who = s.recvfrom(2048)
                except OSError:
                    continue
                if up:
                    self.client = who
                for packet in self.change(data, up):
                    (self.up if up else self.s).sendto(packet, self.to if up else self.client)


HEAD = struct.Struct("<HBBIHH")
JOIN, WELCOME, REFUSE, PLAYER_REMOVE = 1, 2, 3, 7


def test_between():
    start(43222, "m")
    seen = {"tail": 0, "joins": 0}

    def strip(packet, up):  # hide that the client can do the secure login
        if up and packet[3] == JOIN:
            seen["joins"] += 1
            flags = 12 + 7 + packet[18] + 1
            return [packet[:flags]]
        return [packet]
    Between(43223, 43222, strip)
    straight = join(43222, "cat")
    known = text("cat.known").replace(":43222", ":43223")
    with open(os.path.join(folder, "cat.known"), "a") as f:
        f.write(known)
    got = join(43223, "cat", 7)
    check(straight[0] and seen["joins"] and not got[0] and got[3], "somebody hides the secure login: the client that knows the server stops", got[4])

    def noisy(packet, up):  # fakes and repeats around a normal session
        out = [packet, packet]
        if not up:
            _, _, _, seq, player, _ = HEAD.unpack_from(packet)
            for body in (bytes([4, 3]) + b"bye", b"\x05"):
                out.append(HEAD.pack(0x544F, 1, PLAYER_REMOVE, seq + 1, player, 0) + body)
            bad = bytearray(packet)
            bad[len(bad) // 2] ^= 1
            out.append(bytes(bad))
            if packet[3] not in (0x43, 0x44):
                out.append(HEAD.pack(0x544F, 1, REFUSE, seq, 0, 0) + b"\x04")
                out.append(HEAD.pack(0x544F, 1, WELCOME, seq, 999, 0) + struct.pack("<HHB", 20, 5000, 32))
        else:
            out.append(HEAD.pack(0x544F, 1, 4, 1, 1, 0))  # LEAVE in their name
            bad = bytearray(packet)
            bad[-1] ^= 1
            if packet[3] != JOIN:
                out.append(bytes(bad))
        return out
    Between(43224, 43222, noisy)
    got = join(43224, "dan", 6)
    check(got[0] and got[0] != 999 and got[1] == 1 and got[2] != "-", "fakes, changed packets and repeats all the time: one join, stays in", got[4])


def test_encrypted():
    start(43240, "x")
    other = []
    t = threading.Thread(target=lambda: other.append(join(43240, "pam", 6)))
    t.start()
    time.sleep(1)
    down = []

    def listen(packet, up):
        if not up:
            down.append(packet)
        return [packet]
    Between(43241, 43240, listen)
    got = join(43241, "ned", 3)
    t.join()
    check(got[0] and "ENCRYPTED 1" in got[4] and "ENCRYPTED 1" in other[0][4], "a new server: the packets are encrypted", got[4])
    kinds = {p[3] for p in down}
    check(0x06 in kinds and len(down) > 20 and not any(b"secure" in p for p in down), "nobody on the way can read the other player's name", str(kinds))

    def no_offer(packet, up):  # the client can't encrypt, says somebody on the way
        if up and packet[3] == JOIN:
            at = 12 + 7 + packet[18] + 1
            return [packet[:at] + bytes([packet[at] & ~4]) + packet[at + 1:]]
        return [packet]

    def no_answer(packet, up):  # or the server can't
        return [packet[:-1] + b"\0"] if not up and packet[3] == 0x44 else [packet]

    def cut_answer(packet, up):
        return [packet[:-1]] if not up and packet[3] == 0x44 else [packet]
    for port, change in ((43242, no_offer), (43243, no_answer), (43244, cut_answer)):
        Between(port, 43240, change)
        got = join(port, "ned%d" % port, 4)
        check(not got[0], "%s: somebody on the way turns the encryption off: no login" % change.__name__, got[4])


def test_lost():
    start(43226, "l")
    left = {"welcome": 3}

    def lose(packet, up):  # everything else the server says arrives
        if not up and packet[3] == WELCOME and left["welcome"]:
            left["welcome"] -= 1
            return []
        return [packet]
    Between(43227, 43226, lose)
    got = join(43227, "fay", 6)
    check(got[0] and not left["welcome"] and text("l/server.log").count("joined from") == 1, "the first WELCOMEs get lost: it asks again and is in", got[4])


def test_restart():
    a = start(43225, "r")
    out = []
    t = threading.Thread(target=lambda: out.append(join(43225, "eve", 12)))
    t.start()
    time.sleep(2)
    stop(a)
    time.sleep(1)
    start(43225, "r")
    t.join()
    check(out[0][0] and out[0][1] == 2, "the server restarts: the client logs in again by itself", out[0][4])


def said(got):
    return re.search(r"PASSWORD \d+ (.*)", got[4])[1].strip()


def test_password():
    word = "open Sesame #7"
    a = start(43228, "p", server, "--password", word)
    got = join(43228, "gus", 3)
    check(not got[0] and said(got) == "This server has a password.", "a password: without one the client is told", got[4])
    for i in range(5):
        got = join(43228, "gus", 1)
    check(said(got) == "This server has a password.", "as often as it asks", got[4])
    got = join(43228, "gus", 4, "password", "open sesame #7")
    check(not got[0] and said(got) == "Wrong password.", "a wrong one", got[4])
    check(" " not in text("gus.passwords").strip() or "127.0.0.1:43228" not in text("gus.passwords"), "which isn't remembered")
    got = join(43228, "gus", 4, "password", word)
    check(got[0] and got[1] == 1 and got[2] != "-" and not said(got), "the right one gets in, with the secure login", got[4])
    kept = text("gus.passwords")
    check("127.0.0.1:43228 " in kept and word not in kept and word.encode().hex() not in kept, "and is remembered, not readable")
    check(join(43228, "gus", 4)[0], "so the next time it isn't asked for")
    stop(a)
    a = start(43228, "p", server, "--password", "another one")
    got = join(43228, "gus", 4)
    check(not got[0] and said(got) == "Wrong password.", "the host changed it: told, and asked again", got[4])
    got = join(43228, "gus", 4, "password", "another one")
    check(got[0] and join(43228, "gus", 4)[0], "the new one takes its place", got[4])
    out = []
    t = threading.Thread(target=lambda: out.append(join(43228, "gus", 12)))
    t.start()
    time.sleep(3)
    stop(a)
    time.sleep(1)
    a = start(43228, "p", server, "--password", "another one")
    t.join()
    check(out[0][0] and out[0][1] == 2, "the server restarts: it gets back in by itself", out[0][4])
    stop(a)
    a = start(43228, "p")
    check(join(43228, "gus")[0], "no password anymore: joins as always")
    stop(a)
    a = start(43228, "p", server, "--password", "another one")
    for i in range(5):
        got = join(43228, "hal", 1.5, "password", "guess %d" % i)
    check("Too many wrong passwords" in said(got), "five wrong ones: it says how long to wait", got[4])
    got = join(43228, "gus", 3)
    check(not got[0] and "Too many wrong passwords" in said(got), "also with the right one", got[4])
    stop(a)


def test_password_old_login():
    sent = []
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 43229))
    s.settimeout(0.05)
    out = []
    with open(os.path.join(folder, "ida.known"), "w") as f:
        f.write("127.0.0.1:43229 old\n")
    t = threading.Thread(target=lambda: out.append(join(43229, "ida", 4, "password", "secret")))
    t.start()
    while t.is_alive():
        try:
            packet, who = s.recvfrom(2048)
        except OSError:
            continue
        sent.append(packet[3])
        if packet[3] == JOIN:
            s.sendto(HEAD.pack(0x544F, 1, WELCOME, 1, 5, 0) + struct.pack("<HHB", 20, 5000, 32), who)
            s.sendto(HEAD.pack(0x544F, 1, 0x40, 2, 0, 0) + os.urandom(48), who)
    s.close()
    check(sent and 0x41 not in sent and "old login" in out[0][4], "a server that wants the password with the old login gets no proof", out[0][4])


def test_password_cheap():
    # a server may not ask for a key that's quick to guess: change the KB in its SECURE_HELLO, and the client throws it away or says no
    start(43230, "q", server, "--password", "abc")

    def cheap(packet, up):
        if not up and packet[3] == 0x44:
            at = packet.find(struct.pack("<I", 65536))
            return [packet[:at] + struct.pack("<I", 32768) + packet[at + 4:]] if at > 0 else [packet]
        return [packet]
    Between(43231, 43230, cheap)
    got = join(43231, "jan", 4, "password", "abc")
    check(not got[0] and "joined from" not in text("q/server.log"), "somebody makes the key cheaper on the way: no login", got[4])


def test_srv():
    def records(name, *lines):
        with open(os.path.join(folder, name), "w") as f:
            f.write("\n".join(lines))
    a = start(43232, "s", server, "--password", "abc")
    records("one", "0 43232 localhost")
    got = join(0, "kim", 4, "password", "abc", host="Play.example.test", records="one")
    check(got[0] and "Play.example.test is localhost:43232 (SRV)" in got[4], "a domain without a port: joins where its SRV record says", got[4])
    check("\nplay.example.test " in text("kim.known") and "\nplay.example.test " in text("kim.passwords"), "the server is remembered by what was typed", text("kim.known"))
    check(join(0, "kim", 4, host="play.example.test", records="one")[0], "and its password too")
    got = join(43233, "kim", 2, host="play.example.test", records="one")
    check(not got[0] and "SRV" not in got[4], "with a port the record isn't used", got[4])
    records("two", "10 43232 localhost", "0 43233 localhost")
    got = join(0, "kim", 11, host="play.example.test", records="two")
    check(got[0] and got[4].index("43233 (SRV)") < got[4].index("43232 (SRV)"), "the first one is off: the next one is tried", got[4])
    records("moves", "0 43233 localhost")
    out = []
    t = threading.Thread(target=lambda: out.append(join(0, "kim", 14, host="play.example.test", records="moves")))
    t.start()
    time.sleep(3)
    records("moves", "0 43232 localhost")
    t.join()
    check(out[0][0], "the record changes while it tries: it goes to the new place", out[0][4])
    check(out[0][4].count("43233 (SRV)") == 1, "and the log says each place once", out[0][4])
    stop(a)
    got = join(0, "lea", 2, host="localhost")
    check("127.0.0.1:42870" in got[4] and "SRV" not in got[4], "an address in the LAN isn't looked up", got[4])


def test_moved():
    def record(*ports):
        with open(os.path.join(folder, "home"), "w") as f:
            f.write("\n".join("%d %d localhost" % (i * 10, port) for i, port in enumerate(ports)))
    def go(seconds=2.0, *more):
        return join(0, "max", seconds, *more, host="play.example.test", records="home")
    a, b = start(43234, "d1"), start(43239, "d2")
    record(43234)
    first = go()
    before = text("max.known")
    check(first[0] and first[2] != "-", "a domain's server is known after joining it", first[4])
    record(43239)
    got = go()
    check(not got[0] and got[3] and "43239 (SRV)" in got[4] and "another key" in got[4], "the domain leads to another server: the client stops", got[4])
    check("joined from" not in text("d2/server.log") and text("max.known") == before, "it didn't log in there or take the new key")
    record(43234)
    got = go()
    check(got[0] and got[2] == first[2], "back at the old server it just joins", got[4])
    stop(a)
    record(43234, 43239)
    got = go(9)
    check(not got[0] and got[3] and "joined from" not in text("d2/server.log"), "a backup in the record with another key is stopped too", got[4])
    record(43239)
    got = go(3, "trust")
    check(got[0] and got[2] != first[2], "until the player says so", got[4])
    check(text("max.known").count("play.example.test ") == 1, "the new key takes the place of the old one", text("max.known"))
    stop(b)


try:
    tests = [threading.Thread(target=t) for t in (test_known, test_old_server, test_between, test_encrypted, test_lost, test_restart, test_password, test_password_old_login,
                                              test_password_cheap, test_srv, test_moved)]
    [t.start() for t in tests]
    [t.join() for t in tests]
finally:
    for p in running:
        p.kill()
        p.wait()
    shutil.rmtree(folder, ignore_errors=True)
print(len(fails), "failed")
sys.exit(len(fails))
