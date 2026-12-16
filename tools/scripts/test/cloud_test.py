"""End-to-end test of the cloud saves: the real ProjectVestroia.exe against fake_drive.py, with several "PCs"
(folders) and made-up saves. No Google account and no real save is touched.
  python tools\\scripts\\test\\cloud_test.py <ProjectVestroia.exe> <empty work folder>
"""
import hashlib, io, json, os, shutil, subprocess, sys, time, urllib.parse, urllib.request, zipfile
import fake_drive

EXE, WORK = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
OK, OFFLINE, SIGNED_OUT, QUESTION, RUNNING, NO_GAME, CANCELLED, FAILED = 1, 2, 3, 4, 5, 6, 7, 8
passed = failed = 0


def check(name, ok, detail=""):
    global passed, failed
    passed, failed = passed + bool(ok), failed + (not ok)
    print(("ok      " if ok else "FAILED  ") + name + ("" if ok else "   " + str(detail)), flush=True)


def save(text):
    body = text.encode() * 10 + hashlib.sha256(text.encode()).digest() * 60
    return b"BKN\0\0\5\1\0" + (len(body) + 12).to_bytes(4, "big") + body  # header of the game's saves


class Pc:
    def __init__(self, world, name):
        self.world, self.name = world, name
        self.dir = os.path.join(WORK, world.name, name + " á")  # accent and space on purpose
        os.makedirs(self.dir + "\\game")
        open(self.dir + "\\game\\default.xex", "wb").close()
        self.exe = self.dir + "\\ProjectVestroia.exe"
        shutil.copy(EXE, self.exe)
        self.file = self.dir + "\\userdata\\content\\00000001\\bakugan-title\\savegame.txt"
        self.env = dict(os.environ, VESTROIA_CLOUD_TEST=world.url, VESTROIA_CLOUD_TEST_DIR=self.dir, VESTROIA_CLOUD_TEST_PC=name)

    def play(self, text):
        os.makedirs(os.path.dirname(self.file), exist_ok=True)
        open(self.file, "wb").write(save(text))

    def has(self, text):
        return os.path.exists(self.file) and open(self.file, "rb").read() == save(text)

    def run(self, *args, timeout=120):
        out = self.dir + "\\out.txt"
        if os.path.exists(out):
            os.remove(out)
        subprocess.run([self.exe] + [out if a is None else a for a in args], env=self.env, timeout=timeout)
        r = {"versions": []}
        for line in open(out, encoding="utf-8"):
            key, _, value = line.rstrip("\n").partition("=")
            if key == "version":
                r["versions"].append(value.split(","))
            else:
                r[key] = int(value) if value.isdigit() else value
        return r

    def sync(self, *choice, **k):
        return self.run("--cloud-sync", self.dir, None, *choice, **k)

    def browser(self, wait=20):
        path = self.dir + "\\browser.txt"
        for _ in range(wait * 20):
            if os.path.exists(path) and os.path.getsize(path):
                time.sleep(0.05)
                url = open(path, encoding="utf-8").read()
                os.remove(path)
                return url
            time.sleep(0.05)
        raise Exception("the launcher did not open the browser")

    def login(self, visit=None):
        out = self.dir + "\\login.txt"
        p = subprocess.Popen([self.exe, "--cloud-login", out], env=self.env)
        url = self.browser()
        (visit or (lambda u: urllib.request.urlopen(u).read()))(url)
        p.wait(60)
        return dict(line.rstrip("\n").split("=", 1) for line in open(out, encoding="utf-8"))

    def unlocked(self, values=None):
        path = self.dir + "\\userdata\\achievements\\unlocked.tsv"
        if values is not None:
            os.makedirs(os.path.dirname(path), exist_ok=True)
            open(path, "w", newline="\n").write("".join("%d\t%d\n" % kv for kv in values.items()))
        if not os.path.exists(path):
            return {}
        return {int(a): int(b) for a, b in (l.split("\t") for l in open(path))}

    def backups(self):
        path = self.dir + "\\userdata\\cloud\\backup"
        result = []
        for n in sorted(os.listdir(path)) if os.path.exists(path) else []:
            z = zipfile.ZipFile(path + "\\" + n)
            result.append(z.read("content/00000001/bakugan-title/savegame.txt"))
        return result


class World:
    count = 0

    def __init__(self, title, *names, login=True):
        World.count += 1
        print("\n== " + title, flush=True)
        self.name = "w%02d" % World.count
        self.drive = fake_drive.Drive()
        self.server, self.url = fake_drive.start(self.drive)
        self.pcs = [Pc(self, n) for n in names]
        if login:
            for pc in self.pcs:
                r = pc.login()
                assert r["login"] == "2", r

    def fault(self, method, path, action, arg=None, times=1):
        self.drive.faults += [[method, path, action, arg] for _ in range(times)]


def test_login():
    w = World("sign-in", "A", login=False)
    a = w.pcs[0]
    a.play("x")
    check("not signed in: nothing is sent", a.sync()["result"] == SIGNED_OUT and not w.drive.files)
    r = a.login()
    check("sign-in through the browser", r["login"] == "2" and r["account"] == w.drive.email, r)
    stored = open(a.dir + "\\google.dat", "rb").read()
    check("the stored sign-in is encrypted", b"refresh" not in stored and b"example" not in stored)

    def wrong_state(url):
        q = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
        try:
            urllib.request.urlopen(q["redirect_uri"] + "?code=evil&state=wrong").read()
        except urllib.error.HTTPError as e:
            check("an answer with the wrong state is refused", e.code == 404)
        urllib.request.urlopen(url).read()
    check("and the right one still works", a.login(wrong_state)["login"] == "2")

    def refuse(url):
        q = dict(urllib.parse.parse_qsl(urllib.parse.urlsplit(url).query))
        urllib.request.urlopen(q["redirect_uri"] + "?" + urllib.parse.urlencode({"error": "access_denied", "state": q["state"]})).read()
    check("the player refuses on Google's page", a.login(refuse)["login"] == "3")
    w.drive.scope = "openid"
    check("permission box not ticked", a.login()["login"] == "3")
    w.drive.scope = fake_drive.SCOPE
    check("the earlier sign-in is still there", a.sync()["result"] == OK)
    w.drive.refresh.clear(), w.drive.access.clear()
    check("permission taken back", a.sync()["result"] == SIGNED_OUT and a.has("x") and not os.path.exists(a.dir + "\\google.dat"))


def test_table():
    w = World("two PCs", "A", "B")
    a, b = w.pcs
    check("no save anywhere", a.sync()["result"] == OK and not w.drive.saves())
    a.play("1")
    stamp = os.path.getmtime(a.file)
    r = a.sync()
    check("first save is sent", r["result"] == OK and r["uploaded"] and len(w.drive.saves()) == 1, r)
    folders = sorted(f["name"] for f in w.drive.files.values() if "folder" in f["mimeType"])
    check("one folder of each", folders == ["Project Vestroia", "saves"], folders)
    r = a.sync()
    check("again: nothing to do", r["result"] == OK and not r["uploaded"] and not r["downloaded"] and len(w.drive.saves()) == 1, r)
    r = b.sync()
    check("new PC receives it", r["result"] == OK and r["downloaded"] and b.has("1"), r)
    check("with its date", abs(os.path.getmtime(b.file) - stamp) < 2)
    b.play("12")
    check("B plays and sends", b.sync()["uploaded"] == 1)
    check("A receives", a.sync()["downloaded"] == 1 and a.has("12"))
    check("A kept a copy of the old one", a.backups() == [save("1")])
    a.play("12a"), b.play("12b")
    check("A sends first", a.sync()["uploaded"] == 1)
    r = b.sync()
    check("B: both changed, asks", r["result"] == QUESTION and r["why"] == 1 and b.has("12b") and len(r["versions"]) == 2 and r["versions"][0][0] == "local", r)
    check("asks again until answered", b.sync()["result"] == QUESTION and b.has("12b"))
    r = b.sync("local")
    check("B keeps its own", r["result"] == OK and r["uploaded"] and b.has("12b"), r)
    check("and has a copy of A's", save("12a") in b.backups())
    check("A gets B's without a question", a.sync()["downloaded"] == 1 and a.has("12b") and save("12a") in a.backups())
    a.play("x"), b.play("y")
    a.sync()
    r = b.sync("remote")
    check("B takes A's", r["result"] == OK and r["downloaded"] and b.has("x") and save("y") in b.backups(), r)
    check("both settled", a.sync()["result"] == OK and b.sync()["result"] == OK and a.has("x"))
    os.remove(a.file)
    r = a.sync()
    check("save gone from A: asks, nothing lost", r["result"] == QUESTION and r["why"] == 3 and len(r["versions"]) == 1, r)
    check("and brings it back", a.sync("remote")["downloaded"] == 1 and a.has("x"))
    for i in range(14):
        a.play("long %d" % i)
        a.sync()
    check("10 versions kept, the rest in the trash", len(w.drive.saves()) == 10 and len(w.drive.saves(True)) >= 8, (len(w.drive.saves()), len(w.drive.saves(True))))
    check("B, far behind, receives without a question", b.sync()["downloaded"] == 1 and b.has("long 13"))
    for f in w.drive.files.values():
        f["trashed"] = True
    b.play("after")
    check("the player emptied the Drive: sent again", b.sync()["uploaded"] == 1 and b.has("after") and len(w.drive.saves()) == 1)


def test_first():
    w = World("first sign-in with different saves", "A", "B")
    a, b = w.pcs
    a.play("1"), b.play("2")
    a.sync()
    r = b.sync()
    check("asks", r["result"] == QUESTION and r["why"] == 2 and b.has("2"), r)
    w.drive.email = "outra@example.com"
    for f in w.drive.files.values():
        f["trashed"] = True
    a.login()
    a.play("3")
    check("another account: starts over", a.sync()["uploaded"] == 1)


def test_achievements():
    w = World("achievements", "A", "B")
    a, b = w.pcs
    a.unlocked({1: 100, 2: 200}), b.unlocked({2: 150, 3: 300})
    a.sync()
    r = b.sync()
    check("B has the union, oldest dates", b.unlocked() == {1: 100, 2: 150, 3: 300} and r["achievements"] == 1, b.unlocked())
    a.sync()
    check("A too", a.unlocked() == {1: 100, 2: 150, 3: 300})
    n = len(w.drive.log)
    a.sync(), b.sync(), a.sync(), b.sync()
    work = [l for l in w.drive.log[n:] if "alt=media" in l or l.startswith(("PATCH", "POST /upload"))]
    check("settled: no more traffic", len(work) <= 1, work)
    a.play("1"), b.play("2")
    a.unlocked({1: 100, 2: 150, 3: 300, 9: 900})
    a.sync()
    r = b.sync()
    check("they travel even when the save asks", r["result"] == QUESTION and 9 in b.unlocked(), r)
    b.sync("remote")
    check("and survive the answer", 9 in b.unlocked() and 3 in b.unlocked())
    a.unlocked({})
    a.sync()
    check("lost here: come back", a.unlocked() == {1: 100, 2: 150, 3: 300, 9: 900}, a.unlocked())
    lists = [f for f in w.drive.files.values() if f["appProperties"].get("kind") == "achievements"]
    check("one list per PC in the Drive", len(lists) == 2, len(lists))


def test_faults():
    w = World("trouble", "A", "B")
    a, b = w.pcs
    a.play("1"), a.sync(), b.sync()
    w.drive.access.clear()
    a.play("2")
    check("expired token: renewed", a.sync()["uploaded"] == 1)
    for name, fault in {
        "500 once": ("status", (500, "backendError")), "429 once": ("status", (429, "rateLimitExceeded")),
        "403 rate limit once": ("status", (403, "userRateLimitExceeded")), "connection dropped once": ("drop", None),
    }.items():
        w.fault("GET", "/drive/v3/files\\?", *fault)
        check("listing, " + name, a.sync()["result"] == OK)
    w.fault("GET", "/drive/v3/files\\?", "body", b"{\"files\": [ {")
    r = a.sync()
    check("listing cut or malformed: stops", r["result"] == FAILED and a.has("2"), r)
    w.fault("GET", "/drive/v3/files\\?", "status", (403, "insufficientPermissions"))
    check("no permission: stops with the reason", a.sync()["result"] == FAILED and a.has("2"))
    w.fault("GET", "alt=media", "cut", times=4)
    r = b.sync()
    check("download always cut: save untouched", r["result"] == OFFLINE and b.has("1"), r)
    w.fault("GET", "alt=media", "cut")
    check("download cut once: tries again", b.sync()["downloaded"] == 1 and b.has("2"))
    a.play("3")
    w.fault("POST", "/upload/", "drop", times=4)
    check("upload never arrives", a.sync()["result"] == OFFLINE and a.has("3"))
    check("next time it does", a.sync()["uploaded"] == 1)
    a.play("4")
    n = len(w.drive.saves())
    w.fault("POST", "/upload/", "late")
    r = a.sync()
    check("upload arrived but the answer was lost", r["result"] == OK and b.sync()["downloaded"] == 1 and b.has("4"), r)
    check("B is not asked about the double", b.sync()["result"] == OK and a.sync()["result"] == OK, len(w.drive.saves()) - n)
    a.play("5")
    w.fault("POST", "/upload/", "status", (403, "storageQuotaExceeded"))
    r = a.sync()
    check("Drive full: says so", r["result"] == FAILED and ("cheio" in r["error"] or "full" in r["error"]), r)
    a.sync()
    newest = max(w.drive.saves().values(), key=lambda f: f["createdTime"])
    w.drive.hide = {i for i, f in w.drive.files.items() if f is newest}
    r = a.sync()
    check("late listing: A does not go back to the old save", r["result"] == OK and a.has("5") and not r["downloaded"], r)
    w.drive.hide = set()
    b.sync()
    check("and nobody is asked", a.sync()["result"] == OK and b.sync()["result"] == OK and b.has("5"))
    newest = max(w.drive.saves().values(), key=lambda f: f["createdTime"])
    a.play("6"), a.sync()
    newest = max(w.drive.saves().values(), key=lambda f: f["createdTime"])
    good = newest["data"]
    for name, bad in {"half a zip": good[:len(good) // 2], "not a zip": b"hello" * 100, "flipped bytes": good[:60] + b"XXXX" + good[64:]}.items():
        newest["data"] = bad
        r = b.sync()
        check("damaged package (" + name + "): save untouched", r["result"] == FAILED and b.has("5"), r)
    for name, member in {"..": "content/../../evil.txt", "absolute": "C:/evil.txt", "backslash": "content\\..\\evil.txt", "other file": "achievements/game.xdbf"}.items():
        z = io.BytesIO()
        with zipfile.ZipFile(z, "w") as f:
            f.writestr("vestroia.json", json.dumps({"format": 1, "hash": "", "pc": "x", "time": 1}))
            f.writestr("content/00000001/bakugan-title/savegame.txt", save("evil"))
            f.writestr(zipfile.ZipInfo(member), "evil") if member[0] != "C" else f.writestr(member, "evil")
        data = z.getvalue()
        if "\\" in member:
            data = data.replace(b"content/../evil.txt", b"content\\..\\evil.txt")
        newest["data"] = data
        check("package with a strange path (" + name + ")", b.sync()["result"] == FAILED and b.has("5"))
    newest["data"] = good
    check("repaired: arrives", b.sync()["downloaded"] == 1 and b.has("6"))
    newest["appProperties"]["v"] = "2"
    check("made by a newer launcher: stops", a.sync()["result"] == FAILED)
    newest["appProperties"]["v"] = "1"
    w.server.shutdown(), w.server.server_close()
    a.play("7")
    start = time.time()
    r = a.sync()
    check("no internet: save stays", r["result"] == OFFLINE and a.has("7"), r)
    print("        (gave up after %.1f s)" % (time.time() - start))


def test_local():
    w = World("this PC", "A", "B")
    a, b = w.pcs
    a.play("1"), a.sync(), b.sync()
    open(a.file, "wb").close()
    r = a.sync()
    check("empty save file: not sent, asks", r["result"] == QUESTION and len(w.drive.saves()) == 1 and [v[0] for v in r["versions"]] != ["local"], r)
    a.sync("remote")
    check("the good one comes back", a.has("1"))
    open(a.file, "wb").write(b"garbage" * 1000)
    check("garbage in the save: not sent", a.sync()["result"] == QUESTION and len(w.drive.saves()) == 1)
    a.sync("remote")
    b.play("2"), b.sync()
    lock = open(a.file, "rb")  # shared for reading, not for renaming
    r = a.sync()
    check("file in use: nothing half done", r["result"] == FAILED and a.has("1"), r)
    lock.close()
    check("later it works", a.sync()["downloaded"] == 1 and a.has("2"))
    # a replacement interrupted in the middle
    old = a.dir + "\\userdata\\cloud\\old"
    os.makedirs(old)
    os.rename(a.dir + "\\userdata\\content", old + "\\content")
    check("power cut during the swap: recovered", a.sync()["result"] == OK and a.has("2") and not os.path.exists(old))
    open(a.dir + "\\userdata\\profile_settings.bin", "wb").write(b"options")
    a.play("3"), a.sync(), b.sync()
    check("the game's options travel too", open(b.dir + "\\userdata\\profile_settings.bin", "rb").read() == b"options" and b.has("3"))
    check("settled", b.sync()["result"] == OK and not b.sync()["uploaded"])
    os.remove(a.dir + "\\game\\default.xex")
    check("game not installed: waits", a.sync()["result"] == NO_GAME)
    for i in range(13):
        a2, b2 = (a, b)
        open(a2.dir + "\\game\\default.xex", "wb").close()
        a2.play("p%d" % i), a2.sync(), b2.sync()
    check("10 copies kept here", len(b.backups()) == 10 and b.has("p12"), len(b.backups()))
    for i in range(8):
        a.play(("q", "p12")[i % 2]), a.sync(), b.sync()
    copies = b.backups()
    check("the same save again does not fill the copies", len(copies) == 10 and len(set(copies)) == 10 and save("p12") in copies and save("q") in copies)
    # the game (any Bakugan.exe) is open
    game = b.dir + "\\Bakugan.exe"
    shutil.copy(os.environ["SystemRoot"] + "\\System32\\PING.EXE", game)
    a.play("last"), a.sync()
    p = subprocess.Popen([game, "-n", "30", "127.0.0.1"], stdout=subprocess.DEVNULL)
    time.sleep(0.5)
    check("game open: nothing changes", b.sync()["result"] == RUNNING and b.has("p12"))
    p.kill(), p.wait()

    def opens():
        nonlocal p
        p = subprocess.Popen([game, "-n", "30", "127.0.0.1"], stdout=subprocess.DEVNULL)
        time.sleep(0.5)
    w.fault("GET", "alt=media", "call", opens)
    r = b.sync()
    check("game opened during the download: nothing changes", r["result"] == FAILED and b.has("p12"), r)
    h = subprocess.Popen([b.exe, "--cloud-after-game", str(p.pid), b.dir], env=b.env)
    b.play("played")
    time.sleep(1.5)
    check("the helper waits for the game", h.poll() is None)
    p.kill(), p.wait()  # ended by force
    h.wait(60)
    check("then asks nothing, loses nothing", b.has("played"))
    check("(both had changed)", b.sync()["result"] == QUESTION)
    b.sync("local")
    p = subprocess.Popen([game, "-n", "2", "127.0.0.1"], stdout=subprocess.DEVNULL)
    h = subprocess.Popen([b.exe, "--cloud-after-game", str(p.pid), b.dir], env=b.env)
    b.play("played more")
    p.wait(), h.wait(60)
    a.sync()
    check("game closed: sent by the helper, A has it", a.has("played more"))


def test_race():
    w = World("two PCs sending at the same time", "A", "B")
    a, b = w.pcs
    a.play("0"), a.sync(), b.sync()
    a.play("a"), b.play("b")
    # B's whole sync happens between A's listing and A's upload
    w.fault("POST", "/upload/", "call", lambda: b.sync())
    a.sync()
    check("both are in the Drive", len(w.drive.saves()) == 3)
    ra, rb = a.sync(), b.sync()
    check("both ask", ra["result"] == QUESTION and rb["result"] == QUESTION and len(ra["versions"]) == 3, (ra, rb))
    rev = next(i["appProperties"]["rev"] for i in w.drive.saves().values() if i["appProperties"]["pc"] == "B" and not i["trashed"] and i["appProperties"]["time"])
    r = a.sync(rev)
    check("A picks B's", r["result"] == OK and a.has("b"), r)
    check("B is not asked any more", b.sync()["result"] == OK and b.has("b"))


def test_cut_save():
    w = World("a save cut in the middle", "A")
    a = w.pcs[0]
    a.play("x")
    whole = open(a.file, "rb").read()
    for name, bad in {"cut": whole[:-200], "empty": b"", "other signature": b"CKBN" + whole[4:]}.items():
        open(a.file, "wb").write(bad)
        r = a.sync()
        check(name + ": not sent, not touched", not r["uploaded"] and not w.drive.saves() and open(a.file, "rb").read() == bad, r)
    open(a.file, "wb").write(whole)
    check("whole again: sent", a.sync()["uploaded"] == 1 and len(w.drive.saves()) == 1)


os.makedirs(WORK, exist_ok=True)
for name, test in list(globals().items()):
    if name.startswith("test_") and (len(sys.argv) < 4 or sys.argv[3] in name):
        test()
leaks = []
for folder, _, names in os.walk(WORK):
    for n in names:
        if n.endswith((".txt", ".ini", ".log")) and n != "login.txt":
            text = open(os.path.join(folder, n), "rb").read()
            if any(s in text for s in (b"example.com", b"refresh-", b"access-")):
                leaks.append(os.path.join(folder, n))
check("no account or token in any text file", not leaks, leaks)
print("\n%d passed, %d failed" % (passed, failed))
sys.exit(failed != 0)
