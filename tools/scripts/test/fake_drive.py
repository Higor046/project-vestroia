"""Stand-in for Google (sign-in + the part of Drive API v3 the launcher uses), for cloud_test.py.
Runs on 127.0.0.1 only. Faults are queued in Drive.faults: each entry handles one matching request.
"""
import base64, hashlib, json, re, sys, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SCOPE = "https://www.googleapis.com/auth/drive.file"


class Drive:
    def __init__(self):
        self.lock = threading.Lock()
        self.files = {}          # id -> dict(name, mimeType, parents, appProperties, trashed, createdTime, data)
        self.codes = {}          # code -> (challenge, redirect)
        self.refresh = set()     # valid refresh tokens
        self.access = {}         # token -> expiry
        self.email = "jogador@example.com"
        self.faults = []         # [method, path regex, action, argument]
        self.log = []
        self.counter = 0
        self.scope = SCOPE
        self.clock = time.time()
        self.hide = set()        # ids missing from listings (late listing)

    def new_id(self, prefix):
        self.counter += 1
        return "%s%04d" % (prefix, self.counter)

    def saves(self, trashed=False):
        return {i: f for i, f in self.files.items() if f["appProperties"].get("kind") == "save" and f["trashed"] == trashed}


def make_handler(drive):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *a):
            pass

        def reply(self, status, body=b"", ctype="application/json", headers=()):
            if isinstance(body, (dict, list)):
                body = json.dumps(body).encode()
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            for k, v in headers:
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def error(self, status, reason, message="test"):
            self.reply(status, {"error": {"code": status, "message": message, "errors": [{"reason": reason}]}})

        def fault(self, body):
            """True when the request was dealt with."""
            for f in list(drive.faults):
                method, pattern, action, arg = f
                if method != self.command or not re.search(pattern, self.path):
                    continue
                drive.faults.remove(f)
                if action == "status":
                    self.error(*arg)
                elif action == "drop":       # closes without an answer
                    self.close_connection = True
                    self.connection.close()
                elif action == "late":       # does the work, then closes: the launcher cannot know
                    self.handle_request(body, silent=True)
                    self.close_connection = True
                    self.connection.close()
                elif action == "cut":        # announces more than it sends
                    self.send_response(200)
                    self.send_header("Content-Length", "100000")
                    self.end_headers()
                    self.wfile.write(b"PK" + b"x" * 500)
                    self.close_connection = True
                    self.connection.close()
                elif action == "body":
                    self.reply(200, arg)
                elif action == "sleep":
                    time.sleep(arg)
                    return False
                elif action == "call":
                    arg()
                    return False
                return True
            return False

        def run(self):
            n = int(self.headers.get("Content-Length") or 0)
            body = self.rfile.read(n)
            with drive.lock:
                drive.log.append(self.command + " " + urllib.parse.unquote(self.path))
            try:
                if not self.fault(body):
                    self.handle_request(body)
            except (ConnectionError, ValueError):
                pass

        do_GET = do_POST = do_PATCH = run

        def handle_request(self, body, silent=False):
            if silent:
                self.reply = lambda *a, **k: None
            url = urllib.parse.urlsplit(self.path)
            q = dict(urllib.parse.parse_qsl(url.query))
            if url.path == "/auth":
                return self.auth(q)
            if url.path == "/token":
                return self.token(dict(urllib.parse.parse_qsl(body.decode())))
            token = (self.headers.get("Authorization") or "").replace("Bearer ", "")
            if drive.access.get(token, 0) < time.time():
                return self.error(401, "authError")
            if url.path == "/drive/v3/about":
                return self.reply(200, {"user": {"emailAddress": drive.email}})
            with drive.lock:
                if url.path == "/drive/v3/files" and self.command == "GET":
                    assert "appProperties has" in q["q"] and "trashed = false" in q["q"]
                    rows = [{"id": i, "createdTime": f["createdTime"], "appProperties": f["appProperties"]}
                            for i, f in drive.files.items()
                            if f["appProperties"].get("vestroia") == "1" and not f["trashed"] and i not in drive.hide]
                    start = int(q.get("pageToken") or 0)  # small pages, so paging is exercised
                    answer = {"files": rows[start:start + 5]}
                    if start + 5 < len(rows):
                        answer["nextPageToken"] = str(start + 5)
                    return self.reply(200, answer)
                if url.path == "/drive/v3/files" and self.command == "POST":
                    return self.create(json.loads(body), b"")
                if url.path == "/upload/drive/v3/files" and self.command == "POST":
                    meta, data = self.parts(body)
                    return self.create(meta, data)
                m = re.match(r"/(upload/)?drive/v3/files/([^/]+)$", url.path)
                if m:
                    f = drive.files.get(m[2])
                    if not f:
                        return self.error(404, "notFound")
                    if self.command == "GET":
                        return self.reply(200, f["data"], "application/octet-stream")
                    if m[1]:
                        meta, f["data"] = self.parts(body)
                    else:
                        meta = json.loads(body)
                    self.check(meta)
                    f["appProperties"].update(meta.pop("appProperties", {}))
                    f.update(meta)
                    return self.reply(200, {"id": m[2]})
            self.error(400, "badRequest", self.path)

        def check(self, meta):
            for k, v in meta.get("appProperties", {}).items():
                assert len((k + v).encode()) <= 124, "appProperties too long: " + k
            assert len(meta.get("appProperties", {})) <= 30

        def create(self, meta, data):
            self.check(meta)
            for p in meta.get("parents", []):
                if p not in drive.files or drive.files[p]["trashed"]:
                    return self.error(404, "notFound")
            drive.clock = max(drive.clock + 1, time.time())
            f = {"name": meta["name"], "mimeType": meta.get("mimeType", ""), "parents": meta.get("parents", []),
                 "appProperties": meta.get("appProperties", {}), "trashed": False, "data": data,
                 "createdTime": time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(drive.clock)) + ".%03dZ" % (drive.counter % 1000)}
            i = drive.new_id("file")
            drive.files[i] = f
            self.reply(200, {"id": i})

        def parts(self, body):
            boundary = self.headers["Content-Type"].split("boundary=")[1].encode()
            pieces = body.split(b"--" + boundary)
            assert pieces[0] == b"" and pieces[-1] == b"--\r\n" and len(pieces) == 4
            meta = json.loads(pieces[1].split(b"\r\n\r\n", 1)[1].decode("utf-8"))
            data = pieces[2].split(b"\r\n\r\n", 1)[1]
            assert data.endswith(b"\r\n")
            return meta, data[:-2]

        def auth(self, q):
            assert q["code_challenge_method"] == "S256" and q["response_type"] == "code" and q["access_type"] == "offline"
            assert q["redirect_uri"].startswith("http://127.0.0.1:") and q["scope"] == SCOPE and len(q["state"]) >= 43
            code = drive.new_id("code/")
            drive.codes[code] = (q["code_challenge"], q["redirect_uri"])
            self.reply(302, headers=[("Location", q["redirect_uri"] + "?" + urllib.parse.urlencode({"state": q["state"], "code": code, "scope": SCOPE}))])

        def token(self, q):
            assert q["client_id"] == "test-client" and q["client_secret"] == "test-secret"
            if q["grant_type"] == "authorization_code":
                challenge, redirect = drive.codes.pop(q["code"], (None, None))
                made = base64.urlsafe_b64encode(hashlib.sha256(q["code_verifier"].encode()).digest()).rstrip(b"=").decode()
                if made != challenge or redirect != q["redirect_uri"]:
                    return self.reply(400, {"error": "invalid_grant"})
                refresh = drive.new_id("1//refresh-")
                drive.refresh.add(refresh)
            else:
                refresh = q["refresh_token"]
                if refresh not in drive.refresh:
                    return self.reply(400, {"error": "invalid_grant"})
            access = drive.new_id("access-")
            drive.access[access] = time.time() + 3600
            answer = {"access_token": access, "expires_in": 3599, "scope": drive.scope, "token_type": "Bearer"}
            if q["grant_type"] == "authorization_code":
                answer["refresh_token"] = refresh
            self.reply(200, answer)

    return Handler


class Server(ThreadingHTTPServer):
    def handle_error(self, request, address):
        error = sys.exc_info()[1]
        if not isinstance(error, (ConnectionError, ValueError)):  # the launcher and the faults close connections
            super().handle_error(request, address)


def start(drive):
    server = Server(("127.0.0.1", 0), make_handler(drive))
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server, "http://127.0.0.1:%d" % server.server_port
